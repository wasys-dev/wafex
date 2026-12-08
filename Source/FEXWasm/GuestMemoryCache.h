// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <utility>
#include <vector>

namespace FEXCore::CPU {

inline constexpr uint64_t WasmMemoryPageShift = 12;
inline constexpr uint64_t WasmMemoryPageSize = uint64_t {1} << WasmMemoryPageShift;
inline constexpr uint64_t WasmMemoryPageMask = WasmMemoryPageSize - 1;
inline constexpr size_t WasmMemoryPageCacheSize = 16384;
static_assert((WasmMemoryPageCacheSize & (WasmMemoryPageCacheSize - 1)) == 0,
              "WasmMemoryPageCacheSize must be a power of two");

inline std::atomic<uint64_t> GlobalGuestMemoryEpoch {1};
inline std::atomic<uint64_t> GlobalGuestMemorySeq {2};
inline std::atomic<uint32_t> GlobalWasmActiveThreadCount {0};
inline std::atomic<uint32_t> ActiveTrackedDirtyRangeCount {0};
inline std::atomic<std::atomic<uint64_t>*> GlobalActiveFlatWritePages {nullptr};

inline void ClearActiveFlatWritePagesRange(uint64_t GuestStart, uint64_t GuestEnd) noexcept {
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;
  if (GuestStart >= Flat32Limit || GuestEnd <= GuestStart) {
    return;
  }
  auto* WP = GlobalActiveFlatWritePages.load(std::memory_order_acquire);
  if (WP == nullptr) {
    return;
  }
  const uint64_t First = GuestStart >> WasmMemoryPageShift;
  const uint64_t Last = std::min<uint64_t>(GuestEnd, Flat32Limit) >> WasmMemoryPageShift;
  for (uint64_t p = First; p < Last; ++p) {
    WP[p].store(0, std::memory_order_release);
  }
}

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
  explicit WasmGuestMemoryReadGuard(bool MultiThreaded) noexcept
    : Stripe(MultiThreaded ? GlobalGuestMemoryRWLock.LockRead() : 0), Locked(MultiThreaded) {}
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
  GlobalGuestMemorySeq.fetch_add(2, std::memory_order_acq_rel);
}

class WasmGuestMemorySeqWriteScope final {
public:
  WasmGuestMemorySeqWriteScope() noexcept {
    GlobalGuestMemorySeq.fetch_add(1, std::memory_order_acq_rel);
  }
  ~WasmGuestMemorySeqWriteScope() {
    GlobalGuestMemorySeq.fetch_add(1, std::memory_order_release);
  }
  WasmGuestMemorySeqWriteScope(const WasmGuestMemorySeqWriteScope&) = delete;
  WasmGuestMemorySeqWriteScope& operator=(const WasmGuestMemorySeqWriteScope&) = delete;
};

inline void FEXWasmTrackActiveThread() noexcept {
  GlobalWasmActiveThreadCount.fetch_add(1, std::memory_order_acq_rel);
}

inline void FEXWasmUntrackActiveThread() noexcept {
  GlobalWasmActiveThreadCount.fetch_sub(1, std::memory_order_acq_rel);
}

inline void FEXWasmResetActiveThreadCountAfterFork() noexcept {
  GlobalWasmActiveThreadCount.store(1, std::memory_order_release);
}

inline constexpr size_t MaxTrackedDirtyRanges = 64;

struct TrackedDirtyRangeSlot {
  uint64_t GuestStart {};
  uint64_t GuestEnd {};
  uint64_t NumPages {};
  std::atomic<uint8_t>* DirtyPages {};
};

struct TrackedDirtyRangeLock {
  std::atomic_flag Flag = ATOMIC_FLAG_INIT;

  void Lock() noexcept {
    while (Flag.test_and_set(std::memory_order_acquire)) {
    }
  }

  void Unlock() noexcept {
    Flag.clear(std::memory_order_release);
  }
};

struct TrackedDirtyRangeGuard {
  TrackedDirtyRangeLock& LockRef;

  explicit TrackedDirtyRangeGuard(TrackedDirtyRangeLock& L) noexcept : LockRef(L) {
    LockRef.Lock();
  }

  ~TrackedDirtyRangeGuard() {
    LockRef.Unlock();
  }

  TrackedDirtyRangeGuard(const TrackedDirtyRangeGuard&) = delete;
  TrackedDirtyRangeGuard& operator=(const TrackedDirtyRangeGuard&) = delete;
};

inline TrackedDirtyRangeLock GlobalTrackedDirtyRangeLock {};
inline std::array<TrackedDirtyRangeSlot, MaxTrackedDirtyRanges> GlobalTrackedDirtyRanges {};

struct WasmMemoryPageCache;
inline constexpr size_t MaxRegisteredPageCaches = 128;
inline std::array<WasmMemoryPageCache*, MaxRegisteredPageCaches> GlobalRegisteredPageCaches {};

inline void RegisterPageCacheLocked(WasmMemoryPageCache* Cache) noexcept {
  for (auto*& Slot : GlobalRegisteredPageCaches) {
    if (Slot == Cache) {
      return;
    }
  }
  for (auto*& Slot : GlobalRegisteredPageCaches) {
    if (Slot == nullptr) {
      Slot = Cache;
      return;
    }
  }
}

inline void UnregisterPageCacheLocked(WasmMemoryPageCache* Cache) noexcept {
  for (auto*& Slot : GlobalRegisteredPageCaches) {
    if (Slot == Cache) {
      Slot = nullptr;
      return;
    }
  }
}

inline bool IsGuestPageTrackedLocked(uint64_t GuestPage, bool* OutIsClean = nullptr) noexcept {
  for (const auto& Slot : GlobalTrackedDirtyRanges) {
    if (Slot.DirtyPages != nullptr && GuestPage >= Slot.GuestStart && GuestPage < Slot.GuestEnd) {
      if (OutIsClean != nullptr) {
        const uint64_t PageIdx = (GuestPage - Slot.GuestStart) >> WasmMemoryPageShift;
        *OutIsClean = (Slot.DirtyPages[PageIdx].load(std::memory_order_relaxed) == 0);
      }
      return true;
    }
  }
  if (OutIsClean != nullptr) {
    *OutIsClean = false;
  }
  return false;
}

inline void RevokeWriteForPageAllCachesLocked(uint64_t GuestPage) noexcept;

inline void TrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept {
  if (Size == 0 || Size > std::numeric_limits<uint64_t>::max() - GuestBase) {
    return;
  }
  const uint64_t GuestStart = GuestBase & ~WasmMemoryPageMask;
  const uint64_t RawEnd = GuestBase + Size;
  const uint64_t GuestEnd = (RawEnd <= std::numeric_limits<uint64_t>::max() - WasmMemoryPageMask)
                              ? ((RawEnd + WasmMemoryPageMask) & ~WasmMemoryPageMask)
                              : (RawEnd & ~WasmMemoryPageMask);
  if (GuestEnd <= GuestStart) {
    return;
  }
  const uint64_t NumPages = (GuestEnd - GuestStart) >> WasmMemoryPageShift;
  auto* Pages = new (std::nothrow) std::atomic<uint8_t>[static_cast<size_t>(NumPages)];
  if (Pages == nullptr) {
    return;
  }
  for (uint64_t i = 0; i < NumPages; ++i) {
    Pages[i].store(1, std::memory_order_relaxed);
  }

  bool Inserted = false;
  {
    TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
    for (auto& Slot : GlobalTrackedDirtyRanges) {
      if (Slot.DirtyPages != nullptr && Slot.GuestStart == GuestStart && Slot.GuestEnd == GuestEnd) {
        for (uint64_t i = 0; i < Slot.NumPages; ++i) {
          Slot.DirtyPages[i].store(1, std::memory_order_relaxed);
        }
        delete[] Pages;
        Inserted = true;
        break;
      }
    }
    if (!Inserted) {
      for (auto& Slot : GlobalTrackedDirtyRanges) {
        if (Slot.DirtyPages == nullptr) {
          Slot = {GuestStart, GuestEnd, NumPages, Pages};
          ActiveTrackedDirtyRangeCount.fetch_add(1, std::memory_order_release);
          Inserted = true;
          break;
        }
      }
      if (!Inserted) {
        delete[] Pages;
        return;
      }
    }
    ClearActiveFlatWritePagesRange(GuestStart, GuestEnd);
    if (NumPages <= WasmMemoryPageCacheSize) {
      for (uint64_t p = 0; p < NumPages; ++p) {
        RevokeWriteForPageAllCachesLocked(GuestStart + (p << WasmMemoryPageShift));
      }
      return;
    }
  }
  FEXWasmBumpGuestMemoryEpoch();
}

inline void UntrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept {
  if (Size == 0 || ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0 ||
      Size > std::numeric_limits<uint64_t>::max() - GuestBase) {
    return;
  }
  const uint64_t GuestStart = GuestBase & ~WasmMemoryPageMask;
  const uint64_t RawEnd = GuestBase + Size;
  const uint64_t GuestEnd = (RawEnd <= std::numeric_limits<uint64_t>::max() - WasmMemoryPageMask)
                              ? ((RawEnd + WasmMemoryPageMask) & ~WasmMemoryPageMask)
                              : (RawEnd & ~WasmMemoryPageMask);
  if (GuestEnd <= GuestStart) {
    return;
  }

  std::atomic<uint8_t>* ToFree = nullptr;
  {
    TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
    for (auto& Slot : GlobalTrackedDirtyRanges) {
      if (Slot.DirtyPages != nullptr && Slot.GuestStart == GuestStart && Slot.GuestEnd == GuestEnd) {
        ToFree = Slot.DirtyPages;
        Slot = {};
        ActiveTrackedDirtyRangeCount.fetch_sub(1, std::memory_order_release);
        break;
      }
    }
  }
  delete[] ToFree;
}

inline void MarkGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept {
  if (Size == 0 || __builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0, 1)) {
    return;
  }
  const uint64_t RangeStart = GuestBase;
  const uint64_t RangeEnd = (Size > std::numeric_limits<uint64_t>::max() - GuestBase)
                              ? std::numeric_limits<uint64_t>::max()
                              : (GuestBase + Size);
  TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
  for (const auto& Slot : GlobalTrackedDirtyRanges) {
    if (Slot.DirtyPages == nullptr || RangeStart >= Slot.GuestEnd || RangeEnd <= Slot.GuestStart) {
      continue;
    }
    const uint64_t OverlapStart = std::max(RangeStart, Slot.GuestStart) & ~WasmMemoryPageMask;
    const uint64_t ClampedEnd = std::min(RangeEnd, Slot.GuestEnd);
    const uint64_t OverlapEnd = (ClampedEnd <= std::numeric_limits<uint64_t>::max() - WasmMemoryPageMask)
                                  ? std::min(Slot.GuestEnd, (ClampedEnd + WasmMemoryPageMask) & ~WasmMemoryPageMask)
                                  : Slot.GuestEnd;
    const uint64_t FirstPage = (OverlapStart - Slot.GuestStart) >> WasmMemoryPageShift;
    const uint64_t LastPage = (OverlapEnd - Slot.GuestStart) >> WasmMemoryPageShift;
    for (uint64_t p = FirstPage; p < LastPage; ++p) {
      Slot.DirtyPages[p].store(1, std::memory_order_relaxed);
    }
  }
}

inline bool IsTrackedGuestPageClean(uint64_t GuestPage) noexcept {
  if (__builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0, 1)) {
    return false;
  }
  TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
  for (const auto& Slot : GlobalTrackedDirtyRanges) {
    if (Slot.DirtyPages != nullptr && GuestPage >= Slot.GuestStart && GuestPage < Slot.GuestEnd) {
      const uint64_t PageIdx = (GuestPage - Slot.GuestStart) >> WasmMemoryPageShift;
      return Slot.DirtyPages[PageIdx].load(std::memory_order_relaxed) == 0;
    }
  }
  return false;
}

inline bool SnapshotAndClearTrackedDirtyRange(uint64_t GuestAddress, uint64_t Size, std::vector<uint8_t>& OutDirty,
                                              bool& OutAnyDirty) noexcept {
  OutAnyDirty = false;
  if (Size == 0 || __builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0, 1) ||
      Size > std::numeric_limits<uint64_t>::max() - GuestAddress) {
    return false;
  }
  const uint64_t RangeStart = GuestAddress;
  const uint64_t RangeEnd = GuestAddress + Size;
  TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
  for (const auto& Slot : GlobalTrackedDirtyRanges) {
    if (Slot.DirtyPages != nullptr && Slot.GuestStart <= RangeStart && RangeEnd <= Slot.GuestEnd) {
      const uint64_t FirstPage = (RangeStart - Slot.GuestStart) >> WasmMemoryPageShift;
      const uint64_t LastPage = ((RangeEnd - 1 - Slot.GuestStart) >> WasmMemoryPageShift) + 1;
      const uint64_t PageCount = LastPage - FirstPage;
      OutDirty.resize(static_cast<size_t>(PageCount));
      for (uint64_t i = 0; i < PageCount; ++i) {
        const uint8_t Dirty = Slot.DirtyPages[FirstPage + i].load(std::memory_order_acquire);
        OutDirty[static_cast<size_t>(i)] = Dirty;
        if (Dirty != 0) {
          RevokeWriteForPageAllCachesLocked(Slot.GuestStart + ((FirstPage + i) << WasmMemoryPageShift));
          Slot.DirtyPages[FirstPage + i].store(0, std::memory_order_release);
          OutAnyDirty = true;
        }
      }
      return true;
    }
  }
  return false;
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
  bool Registered {};
  WasmMemoryPageCacheEntry LastEntry0 {};
  WasmMemoryPageCacheEntry LastEntry1 {};
  WasmMemoryPageCacheEntry LastEntry2 {};
  std::array<WasmMemoryPageCacheEntry, WasmMemoryPageCacheSize> Entries {};

  constexpr WasmMemoryPageCache() noexcept = default;

  ~WasmMemoryPageCache() {
    if (Registered) {
      TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
      UnregisterPageCacheLocked(this);
      Registered = false;
    }
  }

  void EnsureRegistered() noexcept {
    if (__builtin_expect(!Registered, 0)) {
      TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
      if (!Registered) {
        RegisterPageCacheLocked(this);
        Registered = true;
      }
    }
  }

  WasmMemoryPageCache(const WasmMemoryPageCache&) = delete;
  WasmMemoryPageCache& operator=(const WasmMemoryPageCache&) = delete;
  WasmMemoryPageCache(WasmMemoryPageCache&&) = delete;
  WasmMemoryPageCache& operator=(WasmMemoryPageCache&&) = delete;

  void RevokeWriteForPage(uint64_t GuestPage) noexcept {
    auto& Entry = Entries[Index(GuestPage)];
    if (__atomic_load_n(&Entry.GuestPage, __ATOMIC_RELAXED) == GuestPage) {
      __atomic_fetch_and(&Entry.Perms, ~uint32_t {2}, __ATOMIC_RELEASE);
    }
    if (LastEntry0.GuestPage == GuestPage) {
      __atomic_fetch_and(&LastEntry0.Perms, ~uint32_t {2}, __ATOMIC_RELEASE);
    }
    if (LastEntry1.GuestPage == GuestPage) {
      __atomic_fetch_and(&LastEntry1.Perms, ~uint32_t {2}, __ATOMIC_RELEASE);
    }
    if (LastEntry2.GuestPage == GuestPage) {
      __atomic_fetch_and(&LastEntry2.Perms, ~uint32_t {2}, __ATOMIC_RELEASE);
    }
  }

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
              uint64_t AddressSpaceIdentity, uint64_t Epoch,
              uint32_t RequiredPerm = 1) noexcept {
    if (GuestPage == 0 || (GuestPage & WasmMemoryPageMask) != 0 || HostPage == 0 || Perms == 0 || AddressSpaceIdentity == 0) {
      return;
    }
    EnsureRegistered();
    auto CommitEntry = [&](uint32_t FinalPerms) noexcept {
      Sync(Epoch, AddressSpaceIdentity);
      const WasmMemoryPageCacheEntry Entry {GuestPage, HostPage, FinalPerms, static_cast<uint32_t>(Epoch)};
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
    };
    if (__builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) != 0, 0)) {
      TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
      bool IsClean = false;
      if (IsGuestPageTrackedLocked(GuestPage, &IsClean)) {
        if (RequiredPerm == 1 || IsClean) {
          Perms &= ~uint32_t {2};
          if (Perms == 0) {
            return;
          }
        }
        CommitEntry(Perms);
        return;
      }
    }
    CommitEntry(Perms);
  }
};

inline void RevokeWriteForPageAllCachesLocked(uint64_t GuestPage) noexcept {
  if (GuestPage < (uint64_t {1} << 32)) {
    if (auto* WP = GlobalActiveFlatWritePages.load(std::memory_order_acquire)) {
      WP[GuestPage >> WasmMemoryPageShift].store(0, std::memory_order_release);
    }
  }
  for (auto* Cache : GlobalRegisteredPageCaches) {
    if (Cache != nullptr) {
      Cache->RevokeWriteForPage(GuestPage);
    }
  }
}

} // namespace FEXCore::CPU
