// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace FEXCore::CPU {

inline constexpr uint64_t WasmMemoryPageShift = 12;
inline constexpr uint64_t WasmMemoryPageSize = uint64_t {1} << WasmMemoryPageShift;
inline constexpr uint64_t WasmMemoryPageMask = WasmMemoryPageSize - 1;
inline constexpr size_t WasmMemoryPageCacheSize = 4096;
static_assert((WasmMemoryPageCacheSize & (WasmMemoryPageCacheSize - 1)) == 0,
              "WasmMemoryPageCacheSize must be a power of two");

inline std::atomic<uint64_t> GlobalGuestMemoryEpoch {1};
inline std::atomic<uint32_t> GlobalWasmActiveThreadCount {0};

struct WasmGuestMemoryRWSpinLock {
  static constexpr uint32_t WriterActiveBit = 1u << 31;
  static constexpr uint32_t WriterWaitingBit = 1u << 30;
  static constexpr size_t NumReaderStripes = 16;
  static_assert((NumReaderStripes & (NumReaderStripes - 1)) == 0,
                "NumReaderStripes must be a power of two");

  struct alignas(64) ReaderStripe {
    std::atomic<uint32_t> Readers {0};
  };

  alignas(64) std::atomic<uint32_t> WriterState {0};
  std::array<ReaderStripe, NumReaderStripes> ReaderStripes {};

  static size_t ThreadStripeIndex() noexcept {
    thread_local uint8_t Anchor = 0;
    const uintptr_t Addr = reinterpret_cast<uintptr_t>(&Anchor);
    return static_cast<size_t>((Addr >> 6) ^ (Addr >> 13)) & (NumReaderStripes - 1);
  }

  size_t LockRead() noexcept {
    const size_t Stripe = ThreadStripeIndex();
    LockRead(Stripe);
    return Stripe;
  }

  void LockRead(size_t Stripe) noexcept {
    for (;;) {
      while ((WriterState.load(std::memory_order_acquire) & (WriterActiveBit | WriterWaitingBit)) != 0) {
      }
      ReaderStripes[Stripe].Readers.fetch_add(1, std::memory_order_seq_cst);
      if ((WriterState.load(std::memory_order_seq_cst) & (WriterActiveBit | WriterWaitingBit)) == 0) {
        return;
      }
      ReaderStripes[Stripe].Readers.fetch_sub(1, std::memory_order_release);
    }
  }

  void UnlockRead() noexcept {
    UnlockRead(ThreadStripeIndex());
  }

  void UnlockRead(size_t Stripe) noexcept {
    ReaderStripes[Stripe].Readers.fetch_sub(1, std::memory_order_release);
  }

  void LockWrite() noexcept {
    for (;;) {
      uint32_t Expected = WriterState.load(std::memory_order_relaxed);
      if ((Expected & WriterActiveBit) == 0) {
        if (WriterState.compare_exchange_weak(Expected, WriterActiveBit | WriterWaitingBit,
                                              std::memory_order_seq_cst, std::memory_order_relaxed)) {
          break;
        }
      }
    }
    for (size_t i = 0; i < NumReaderStripes; ++i) {
      while (ReaderStripes[i].Readers.load(std::memory_order_acquire) != 0) {
      }
    }
  }

  void UnlockWrite() noexcept {
    WriterState.store(0, std::memory_order_release);
  }

  bool IsIdle() const noexcept {
    if (WriterState.load(std::memory_order_acquire) != 0) {
      return false;
    }
    for (size_t i = 0; i < NumReaderStripes; ++i) {
      if (ReaderStripes[i].Readers.load(std::memory_order_acquire) != 0) {
        return false;
      }
    }
    return true;
  }
};

inline WasmGuestMemoryRWSpinLock GlobalGuestMemoryRWLock {};

class WasmGuestMemoryReadGuard final {
public:
  WasmGuestMemoryReadGuard() noexcept
    : Stripe(GlobalGuestMemoryRWLock.LockRead()), Locked(true) {}
  explicit WasmGuestMemoryReadGuard(bool MultiThreaded) noexcept : Locked(MultiThreaded) {
    if (Locked) {
      Stripe = GlobalGuestMemoryRWLock.LockRead();
    }
  }
  ~WasmGuestMemoryReadGuard() {
    if (Locked) {
      GlobalGuestMemoryRWLock.UnlockRead(Stripe);
    }
  }
  WasmGuestMemoryReadGuard(const WasmGuestMemoryReadGuard&) = delete;
  WasmGuestMemoryReadGuard& operator=(const WasmGuestMemoryReadGuard&) = delete;

private:
  size_t Stripe {0};
  bool Locked;
};

inline void FEXWasmBumpGuestMemoryEpoch() noexcept {
  GlobalGuestMemoryEpoch.fetch_add(1, std::memory_order_acq_rel);
}

inline void FEXWasmTrackActiveThread() noexcept {
  GlobalWasmActiveThreadCount.fetch_add(1, std::memory_order_acq_rel);
}

inline void FEXWasmUntrackActiveThread() noexcept {
  GlobalWasmActiveThreadCount.fetch_sub(1, std::memory_order_acq_rel);
}

inline void FEXWasmResetActiveThreadCountAfterFork() noexcept {
  GlobalWasmActiveThreadCount.store(1, std::memory_order_release);
}

struct WasmMemoryPageCacheEntry {
  uint64_t GuestPage {};
  uint64_t HostPage {};
  uint32_t Perms {};
  uint32_t EntryEpoch {};
};
static_assert(sizeof(WasmMemoryPageCacheEntry) == 24,
              "WasmMemoryPageCacheEntry must remain 24 bytes");

struct WasmMemoryPageCache {
  uint64_t LocalEpoch {};
  uint64_t BoundIdentity {};
  uint64_t MicroTlbHits {};
  WasmMemoryPageCacheEntry LastEntry0 {};
  WasmMemoryPageCacheEntry LastEntry1 {};
  WasmMemoryPageCacheEntry LastEntry2 {};
  std::array<WasmMemoryPageCacheEntry, WasmMemoryPageCacheSize> Entries {};

  static constexpr size_t Index(uint64_t GuestPage) noexcept {
    return static_cast<size_t>((GuestPage >> WasmMemoryPageShift) & (WasmMemoryPageCacheSize - 1));
  }

  void Clear() noexcept {
    Entries.fill({});
    LastEntry0 = {};
    LastEntry1 = {};
    LastEntry2 = {};
    LocalEpoch = 0;
    BoundIdentity = 0;
    MicroTlbHits = 0;
  }

  void Sync(uint64_t Epoch, uint64_t Identity) noexcept {
    if (BoundIdentity != Identity || (Epoch >> 32) != (LocalEpoch >> 32) ||
        static_cast<uint32_t>(Epoch) == 0 || Epoch < LocalEpoch) {
      Entries.fill({});
      LastEntry0 = {};
      LastEntry1 = {};
      LastEntry2 = {};
      LocalEpoch = Epoch;
      BoundIdentity = Identity;
      return;
    }
    if (LocalEpoch != Epoch) {
      LastEntry0 = {};
      LastEntry1 = {};
      LastEntry2 = {};
      LocalEpoch = Epoch;
    }
  }

  uint64_t Lookup(uint64_t Address, uint32_t Width, uint32_t RequiredPerm,
                  uint64_t AddressSpaceIdentity, uint64_t CurrentEpoch,
                  uint32_t ActiveThreads = 1) noexcept {
    (void)ActiveThreads;
    const uint64_t PageOffset = Address & WasmMemoryPageMask;
    if (AddressSpaceIdentity == 0 || Address < WasmMemoryPageSize || Width == 0 ||
        (PageOffset + Width) > WasmMemoryPageSize) {
      return 0;
    }
    Sync(CurrentEpoch, AddressSpaceIdentity);
    const uint64_t GuestPage = Address - PageOffset;
    if (__builtin_expect(LastEntry0.GuestPage == GuestPage &&
                         (LastEntry0.Perms & RequiredPerm) == RequiredPerm, 1)) {
      ++MicroTlbHits;
      return LastEntry0.HostPage + PageOffset;
    }
    if (LastEntry1.GuestPage == GuestPage &&
        (LastEntry1.Perms & RequiredPerm) == RequiredPerm) {
      ++MicroTlbHits;
      std::swap(LastEntry0, LastEntry1);
      return LastEntry0.HostPage + PageOffset;
    }
    if (LastEntry2.GuestPage == GuestPage &&
        (LastEntry2.Perms & RequiredPerm) == RequiredPerm) {
      ++MicroTlbHits;
      const auto Hit = LastEntry2;
      LastEntry2 = LastEntry1;
      LastEntry1 = LastEntry0;
      LastEntry0 = Hit;
      return LastEntry0.HostPage + PageOffset;
    }
    const auto& Entry = Entries[Index(GuestPage)];
    if (Entry.EntryEpoch == static_cast<uint32_t>(LocalEpoch) &&
        Entry.GuestPage == GuestPage && (Entry.Perms & RequiredPerm) == RequiredPerm) {
      LastEntry2 = LastEntry1;
      LastEntry1 = LastEntry0;
      LastEntry0 = Entry;
      return Entry.HostPage + PageOffset;
    }
    return 0;
  }

  void Insert(uint64_t GuestPage, uint64_t HostPage, uint32_t Perms,
              uint64_t AddressSpaceIdentity, uint64_t Epoch) noexcept {
    if (GuestPage == 0 || (GuestPage & WasmMemoryPageMask) != 0 || HostPage == 0 || Perms == 0 || AddressSpaceIdentity == 0) {
      return;
    }
    Sync(Epoch, AddressSpaceIdentity);
    const WasmMemoryPageCacheEntry Entry {GuestPage, HostPage, Perms, static_cast<uint32_t>(Epoch)};
    Entries[Index(GuestPage)] = Entry;
    if (LastEntry0.GuestPage != GuestPage) {
      if (LastEntry1.GuestPage == GuestPage) {
        LastEntry1 = LastEntry0;
      } else {
        LastEntry2 = LastEntry1;
        LastEntry1 = LastEntry0;
      }
    }
    LastEntry0 = Entry;
  }
};

} // namespace FEXCore::CPU
