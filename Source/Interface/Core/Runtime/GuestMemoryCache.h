// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/MemorySignalDeferral.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <utility>
#include <vector>

#if defined(ARCHITECTURE_wasm64) && __has_include(<FEXCore/Utils/SpinWaitLock.h>)
#  include <FEXCore/Utils/SpinWaitLock.h>
#  define WAFEX_GUEST_MEMORY_SPIN_WAIT_MODE 2
#elif defined(ARCHITECTURE_wasm64) || defined(__wasm64__) || defined(__wasm__)
#  include <thread>
#  define WAFEX_GUEST_MEMORY_SPIN_WAIT_MODE 1
#endif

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
inline std::atomic<uint64_t> GlobalTrackedDirtyRangeEpoch {0};
inline std::atomic<uint32_t> ActiveTrackedDirtyRangeCount {0};

inline void ClearFlatWritePagesRange(std::atomic<uint64_t>* WritePages, uint64_t GuestStart, uint64_t GuestEnd) noexcept {
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;
  if (WritePages == nullptr || GuestStart >= Flat32Limit || GuestEnd <= GuestStart) {
    return;
  }
  const uint64_t First = GuestStart >> WasmMemoryPageShift;
  const uint64_t Last = std::min<uint64_t>(GuestEnd, Flat32Limit) >> WasmMemoryPageShift;
  for (uint64_t p = First; p < Last; ++p) {
    WritePages[p].store(0, std::memory_order_release);
  }
}

inline void GuestMemoryYieldAfterPolls([[maybe_unused]] uint32_t& Polls) noexcept {
#if defined(WAFEX_GUEST_MEMORY_SPIN_WAIT_MODE)
#  if WAFEX_GUEST_MEMORY_SPIN_WAIT_MODE == 2
  FEXCore::Utils::SpinWaitLock::YieldAfterPolls(Polls);
#  else
  if (++Polls == 64) {
    Polls = 0;
    std::this_thread::yield();
  }
#  endif
#endif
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
    GuestMemorySignalDeferralDetail::Begin();
    uint32_t Polls {};
    for (;;) {
      while ((WriterState.load(std::memory_order_acquire) & (WriterActiveBit | WriterWaitingBit)) != 0) {
        GuestMemoryYieldAfterPolls(Polls);
      }
      ReaderStripes[Stripe].Readers.fetch_add(1, std::memory_order_seq_cst);
      if ((WriterState.load(std::memory_order_seq_cst) & (WriterActiveBit | WriterWaitingBit)) == 0) {
        return;
      }
      ReaderStripes[Stripe].Readers.fetch_sub(1, std::memory_order_release);
      GuestMemoryYieldAfterPolls(Polls);
    }
  }

  void UnlockRead() noexcept {
    UnlockRead(ThreadStripeIndex());
  }

  void UnlockRead(size_t Stripe) noexcept {
    ReaderStripes[Stripe].Readers.fetch_sub(1, std::memory_order_release);
    GuestMemorySignalDeferralDetail::End();
  }

  void LockWrite() noexcept {
    GuestMemorySignalDeferralDetail::Begin();
    uint32_t Polls {};
    for (;;) {
      uint32_t Expected = WriterState.load(std::memory_order_relaxed);
      if ((Expected & WriterActiveBit) == 0) {
        if (WriterState.compare_exchange_weak(Expected, WriterActiveBit | WriterWaitingBit,
                                              std::memory_order_seq_cst, std::memory_order_relaxed)) {
          break;
        }
      }
      GuestMemoryYieldAfterPolls(Polls);
    }
    for (size_t i = 0; i < NumReaderStripes; ++i) {
      while (ReaderStripes[i].Readers.load(std::memory_order_seq_cst) != 0) {
        GuestMemoryYieldAfterPolls(Polls);
      }
    }
  }

  void UnlockWrite() noexcept {
    WriterState.store(0, std::memory_order_release);
    GuestMemorySignalDeferralDetail::End();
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

struct WasmMemoryPageCache;

struct WasmJitReaderLockState {
  uint32_t Depth {0};
  size_t Stripe {0};
  WasmMemoryPageCache* ActivePageCache {nullptr};
  uint64_t* FrameSeqReadTagSlot {nullptr};
};

inline constinit thread_local WasmJitReaderLockState ThreadJitReaderLockState {};

class WasmGuestMemoryJitReadScope final {
public:
  WasmGuestMemoryJitReadScope() noexcept {
    if (ThreadJitReaderLockState.Depth == 0) {
      Acquired = true;
      Stripe = GlobalGuestMemoryRWLock.LockRead();
      ThreadJitReaderLockState.Stripe = Stripe;
      ThreadJitReaderLockState.Depth = 1;
    }
  }
  ~WasmGuestMemoryJitReadScope() {
    if (Acquired && ThreadJitReaderLockState.Depth != 0) {
      ThreadJitReaderLockState.Depth = 0;
      GlobalGuestMemoryRWLock.UnlockRead(Stripe);
    }
  }
  WasmGuestMemoryJitReadScope(const WasmGuestMemoryJitReadScope&) = delete;
  WasmGuestMemoryJitReadScope& operator=(const WasmGuestMemoryJitReadScope&) = delete;

private:
  size_t Stripe {0};
  bool Acquired {false};
};

class WasmGuestMemorySuspendJitReadScope final {
public:
  WasmGuestMemorySuspendJitReadScope() noexcept {
    if (__builtin_expect(ThreadJitReaderLockState.Depth != 0, 0)) {
      Suspended = true;
      Stripe = ThreadJitReaderLockState.Stripe;
      SeqBeforeSuspend = GlobalGuestMemorySeq.load(std::memory_order_relaxed);
      ThreadJitReaderLockState.Depth = 0;
      GlobalGuestMemoryRWLock.UnlockRead(Stripe);
    }
  }
  inline ~WasmGuestMemorySuspendJitReadScope();
  WasmGuestMemorySuspendJitReadScope(const WasmGuestMemorySuspendJitReadScope&) = delete;
  WasmGuestMemorySuspendJitReadScope& operator=(const WasmGuestMemorySuspendJitReadScope&) = delete;

private:
  size_t Stripe {0};
  uint64_t SeqBeforeSuspend {0};
  bool Suspended {false};
};

class WasmGuestMemoryWriterGuard final {
public:
  WasmGuestMemoryWriterGuard() noexcept {
    GlobalGuestMemoryRWLock.LockWrite();
  }
  ~WasmGuestMemoryWriterGuard() {
    GlobalGuestMemoryRWLock.UnlockWrite();
  }
  WasmGuestMemoryWriterGuard(const WasmGuestMemoryWriterGuard&) = delete;
  WasmGuestMemoryWriterGuard& operator=(const WasmGuestMemoryWriterGuard&) = delete;

private:
  // Suspend any active JIT reader stripe before acquiring LockWrite(), and
  // restore it after UnlockWrite() in destructor reverse order.
  WasmGuestMemorySuspendJitReadScope SuspendJitRead {};
};

class WasmGuestMemoryReadGuard final {
public:
  WasmGuestMemoryReadGuard() noexcept
    : Stripe(ThreadJitReaderLockState.Depth != 0 ? 0 : GlobalGuestMemoryRWLock.LockRead())
    , Locked(ThreadJitReaderLockState.Depth == 0) {}
  explicit WasmGuestMemoryReadGuard(bool MultiThreaded) noexcept
    : Stripe((MultiThreaded && ThreadJitReaderLockState.Depth == 0) ? GlobalGuestMemoryRWLock.LockRead() : 0)
    , Locked(MultiThreaded && ThreadJitReaderLockState.Depth == 0) {}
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

inline void WafexBumpGuestMemoryEpoch() noexcept {
  GlobalGuestMemoryEpoch.fetch_add(1, std::memory_order_acq_rel);
  GlobalGuestMemorySeq.fetch_add(2, std::memory_order_acq_rel);
}

inline void WafexBumpGuestMemoryCacheEpoch() noexcept {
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

inline void WafexTrackActiveThread() noexcept {
  GlobalWasmActiveThreadCount.fetch_add(1, std::memory_order_acq_rel);
}

inline void WafexUntrackActiveThread() noexcept {
  GlobalWasmActiveThreadCount.fetch_sub(1, std::memory_order_acq_rel);
}

inline void WafexResetActiveThreadCountAfterFork() noexcept {
  GlobalWasmActiveThreadCount.store(1, std::memory_order_release);
}

inline constexpr size_t MaxTrackedDirtyRanges = 64;

struct TrackedDirtyRangeSlot {
  uint64_t AddressSpaceIdentity {};
  uint64_t GuestByteStart {};
  uint64_t GuestByteEnd {};
  uint64_t GuestStart {};
  uint64_t GuestEnd {};
  uint64_t NumPages {};
  std::atomic<uint8_t>* DirtyPages {};
  uint32_t ObserverCount {1};
};

inline bool NormalizeTrackedDirtyRange(uint64_t GuestBase, uint64_t Size, uint64_t& GuestByteEnd,
                                       uint64_t& GuestStart, uint64_t& GuestEnd) noexcept {
  if (Size == 0 || Size > std::numeric_limits<uint64_t>::max() - GuestBase) {
    return false;
  }
  GuestByteEnd = GuestBase + Size;
  // A page-aligned exclusive end for the final uint64_t page is not
  // representable. Leave such ranges to the caller's full-byte path.
  if (GuestByteEnd > std::numeric_limits<uint64_t>::max() - WasmMemoryPageMask) {
    return false;
  }
  GuestStart = GuestBase & ~WasmMemoryPageMask;
  GuestEnd = (GuestByteEnd + WasmMemoryPageMask) & ~WasmMemoryPageMask;
  return GuestEnd > GuestStart;
}

struct TrackedDirtyRangeLock {
  std::atomic_flag Flag = ATOMIC_FLAG_INIT;

  void Lock() noexcept {
    GuestMemorySignalDeferralDetail::Begin();
    uint32_t Polls {};
    while (Flag.test_and_set(std::memory_order_acquire)) {
      GuestMemoryYieldAfterPolls(Polls);
    }
  }

  void Unlock() noexcept {
    Flag.clear(std::memory_order_release);
    GuestMemorySignalDeferralDetail::End();
  }
};

#undef WAFEX_GUEST_MEMORY_SPIN_WAIT_MODE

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
inline bool IsGuestPageTrackedLocked(uint64_t AddressSpaceIdentity, uint64_t GuestPage,
                                    bool* OutAnyClean = nullptr, bool* OutAllClean = nullptr) noexcept {
  bool Found = false;
  bool AllClean = true;
  bool AnyClean = false;
  for (const auto& Slot : GlobalTrackedDirtyRanges) {
    const bool IdentityMatches = AddressSpaceIdentity == 0 || Slot.AddressSpaceIdentity == 0 ||
                                 Slot.AddressSpaceIdentity == AddressSpaceIdentity;
    if (Slot.DirtyPages != nullptr && IdentityMatches && GuestPage >= Slot.GuestStart && GuestPage < Slot.GuestEnd) {
      Found = true;
      const uint64_t PageIdx = (GuestPage - Slot.GuestStart) >> WasmMemoryPageShift;
      if (Slot.DirtyPages[PageIdx].load(std::memory_order_acquire) != 0) {
        AllClean = false;
      } else {
        AnyClean = true;
      }
    }
  }
  if (OutAnyClean != nullptr) {
    *OutAnyClean = Found && AnyClean;
  }
  if (OutAllClean != nullptr) {
    *OutAllClean = Found && AllClean;
  }
  return Found;
}

// Legacy wildcard query used by code that does not have a frame/address-space
// identity. Cache population should pass its identity explicitly.
inline bool IsGuestPageTrackedLocked(uint64_t GuestPage, bool* OutAnyClean = nullptr) noexcept {
  return IsGuestPageTrackedLocked(0, GuestPage, OutAnyClean);
}

// Low bit of a FlatWritePages entry marks a 32-bit Vulkan-tracked dirty page
// whose dirty state is recorded inline into FlatDirtyFlags[PageIdx] without
// trapping out to C++ WafexMemoryStore.
inline constexpr uint64_t FlatWritePageTrackedBit = 1ULL;

inline void ClearFlatDirtyFlagsRange(std::atomic<uint8_t>* DirtyFlags, uint64_t GuestStart, uint64_t GuestEnd) noexcept {
  if (DirtyFlags == nullptr || GuestEnd <= GuestStart) {
    return;
  }
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;
  if (GuestStart >= Flat32Limit) {
    return;
  }
  const uint64_t ClampedEnd = std::min(GuestEnd, Flat32Limit);
  const size_t First = static_cast<size_t>(GuestStart >> WasmMemoryPageShift);
  const size_t Last = static_cast<size_t>(std::min<uint64_t>((ClampedEnd + WasmMemoryPageMask) >> WasmMemoryPageShift, Flat32Limit >> WasmMemoryPageShift));
  for (size_t p = First; p < Last; ++p) {
    DirtyFlags[p].store(0, std::memory_order_relaxed);
  }
}

inline void FlushFlatDirtyFlagsRangeLocked(std::atomic<uint8_t>* DirtyFlags, uint64_t AddressSpaceIdentity,
                                           uint64_t GuestStart, uint64_t GuestEnd) noexcept {
  if (DirtyFlags == nullptr || GuestEnd <= GuestStart) {
    return;
  }
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;
  if (GuestStart >= Flat32Limit) {
    return;
  }
  const uint64_t ClampedEnd = std::min(GuestEnd, Flat32Limit);
  const size_t First = static_cast<size_t>(GuestStart >> WasmMemoryPageShift);
  const size_t Last = static_cast<size_t>(std::min<uint64_t>((ClampedEnd + WasmMemoryPageMask) >> WasmMemoryPageShift, Flat32Limit >> WasmMemoryPageShift));
  for (size_t p = First; p < Last; ++p) {
    if (DirtyFlags[p].load(std::memory_order_acquire) == 0) {
      continue;
    }
    DirtyFlags[p].store(0, std::memory_order_release);
    const uint64_t GuestPage = static_cast<uint64_t>(p) << WasmMemoryPageShift;
    for (auto& Slot : GlobalTrackedDirtyRanges) {
      const bool IdentityMatches = AddressSpaceIdentity == 0 || Slot.AddressSpaceIdentity == 0 ||
                                   Slot.AddressSpaceIdentity == AddressSpaceIdentity;
      if (Slot.DirtyPages != nullptr && IdentityMatches && GuestPage >= Slot.GuestStart && GuestPage < Slot.GuestEnd) {
        Slot.DirtyPages[(GuestPage - Slot.GuestStart) >> WasmMemoryPageShift].store(1, std::memory_order_release);
      }
    }
  }
}

// Returns true when GuestPage is covered by exactly one single-observer tracked
// range covering the full page (so Bit-0 FlatWritePages + FlatDirtyFlags can
// safely track writes inline without C++ fallback).
inline bool CanUseFlatDirtyFlagLocked(uint64_t AddressSpaceIdentity, uint64_t GuestPage) noexcept {
  if (GuestPage >= (uint64_t {1} << 32)) {
    return false;
  }
  uint32_t MatchingSlots = 0;
  bool Eligible = false;
  for (const auto& Slot : GlobalTrackedDirtyRanges) {
    const bool IdentityMatches = AddressSpaceIdentity == 0 || Slot.AddressSpaceIdentity == 0 ||
                                 Slot.AddressSpaceIdentity == AddressSpaceIdentity;
    if (Slot.DirtyPages != nullptr && IdentityMatches && GuestPage >= Slot.GuestStart && GuestPage < Slot.GuestEnd) {
      ++MatchingSlots;
      if (MatchingSlots == 1 && Slot.ObserverCount == 1 &&
          GuestPage >= Slot.GuestByteStart && (GuestPage + WasmMemoryPageSize) <= Slot.GuestByteEnd) {
        Eligible = true;
      } else {
        return false;
      }
    }
  }
  return MatchingSlots == 1 && Eligible;
}

template<typename GetFlatWritePages, typename GetFlatDirtyFlags>
inline void TrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size, uint64_t AddressSpaceIdentity,
                                 GetFlatWritePages&& GetWritePages, GetFlatDirtyFlags&& GetDirtyFlags) noexcept {
  uint64_t GuestByteEnd {};
  uint64_t GuestStart {};
  uint64_t GuestEnd {};
  if (!NormalizeTrackedDirtyRange(GuestBase, Size, GuestByteEnd, GuestStart, GuestEnd)) {
    return;
  }
  const uint64_t NumPages = (GuestEnd - GuestStart) >> WasmMemoryPageShift;
  if (NumPages > std::numeric_limits<size_t>::max()) {
    return;
  }
  auto* Pages = new (std::nothrow) std::atomic<uint8_t>[static_cast<size_t>(NumPages)];
  if (Pages != nullptr) {
    for (uint64_t i = 0; i < NumPages; ++i) {
      Pages[i].store(1, std::memory_order_relaxed);
    }
  }

  bool Inserted = false;
  bool NewRegistration = false;
  {
    // Stop all generated/C++ stores before publishing this observer. Stores
    // that entered before tracking began may not yet have marked the bitset.
    WasmGuestMemoryWriterGuard WriterGuard;
    TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
    FlushFlatDirtyFlagsRangeLocked(GetDirtyFlags(), AddressSpaceIdentity, GuestStart, GuestEnd);
    for (auto& Slot : GlobalTrackedDirtyRanges) {
      if (Slot.DirtyPages != nullptr && Slot.AddressSpaceIdentity == AddressSpaceIdentity &&
          Slot.GuestByteStart == GuestBase && Slot.GuestByteEnd == GuestByteEnd) {
        for (uint64_t i = 0; i < Slot.NumPages; ++i) {
          Slot.DirtyPages[i].store(1, std::memory_order_relaxed);
        }
        if (Slot.ObserverCount != std::numeric_limits<uint32_t>::max()) {
          ++Slot.ObserverCount;
        }
        Inserted = true;
        break;
      }
    }
    if (!Inserted) {
      for (auto& Slot : GlobalTrackedDirtyRanges) {
        if (Slot.DirtyPages == nullptr && Pages != nullptr) {
          Slot = {AddressSpaceIdentity, GuestBase, GuestByteEnd, GuestStart, GuestEnd, NumPages, Pages, 1};
          Pages = nullptr;
          ActiveTrackedDirtyRangeCount.fetch_add(1, std::memory_order_release);
          NewRegistration = true;
          Inserted = true;
          break;
        }
      }
    }
    if (Inserted) {
      ClearFlatWritePagesRange(GetWritePages(), GuestStart, GuestEnd);
      if (NewRegistration) {
        WafexBumpGuestMemoryCacheEpoch();
      }
    }
  }
  delete[] Pages;
}

template<typename GetFlatWritePages>
inline void TrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size, uint64_t AddressSpaceIdentity,
                                 GetFlatWritePages&& GetWritePages) noexcept {
  TrackGuestDirtyRange(GuestBase, Size, AddressSpaceIdentity, std::forward<GetFlatWritePages>(GetWritePages),
                       []() noexcept -> std::atomic<uint8_t>* { return nullptr; });
}

inline void TrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept {
  TrackGuestDirtyRange(GuestBase, Size, 0, []() noexcept -> std::atomic<uint64_t>* { return nullptr; },
                       []() noexcept -> std::atomic<uint8_t>* { return nullptr; });
}

inline void TrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size, uint64_t AddressSpaceIdentity) noexcept {
  TrackGuestDirtyRange(GuestBase, Size, AddressSpaceIdentity,
                       []() noexcept -> std::atomic<uint64_t>* { return nullptr; },
                       []() noexcept -> std::atomic<uint8_t>* { return nullptr; });
}

template<typename GetFlatWritePages, typename GetFlatDirtyFlags>
inline void UntrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size, uint64_t AddressSpaceIdentity,
                                   GetFlatWritePages&& GetWritePages, GetFlatDirtyFlags&& GetDirtyFlags) noexcept {
  if (Size == 0 || Size > std::numeric_limits<uint64_t>::max() - GuestBase) {
    return;
  }
  const uint64_t GuestByteEnd = GuestBase + Size;

  std::atomic<uint8_t>* ToFree = nullptr;
  {
    WasmGuestMemoryWriterGuard WriterGuard;
    TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
    for (auto& Slot : GlobalTrackedDirtyRanges) {
      if (Slot.DirtyPages != nullptr && Slot.AddressSpaceIdentity == AddressSpaceIdentity &&
          Slot.GuestByteStart == GuestBase && Slot.GuestByteEnd == GuestByteEnd) {
        const uint64_t ClearStart = Slot.GuestStart;
        const uint64_t ClearEnd = Slot.GuestEnd;
        FlushFlatDirtyFlagsRangeLocked(GetDirtyFlags(), AddressSpaceIdentity, ClearStart, ClearEnd);
        ClearFlatWritePagesRange(GetWritePages(), ClearStart, ClearEnd);
        if (Slot.ObserverCount > 1) {
          --Slot.ObserverCount;
        } else {
          ToFree = Slot.DirtyPages;
          Slot = {};
          ActiveTrackedDirtyRangeCount.fetch_sub(1, std::memory_order_release);
          GlobalTrackedDirtyRangeEpoch.fetch_add(1, std::memory_order_release);
        }
        break;
      }
    }
  }
  delete[] ToFree;
}

inline void UntrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size, uint64_t AddressSpaceIdentity = 0) noexcept {
  UntrackGuestDirtyRange(GuestBase, Size, AddressSpaceIdentity,
                         []() noexcept -> std::atomic<uint64_t>* { return nullptr; },
                         []() noexcept -> std::atomic<uint8_t>* { return nullptr; });
}

inline std::atomic<uint8_t>* MarkGuestDirtyRangeUnderReadLock(
  uint64_t GuestBase, uint64_t Size, uint64_t AddressSpaceIdentity, bool& OutWasTracked) noexcept {
  OutWasTracked = false;
  if (Size == 0 || __builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0, 1)) {
    return nullptr;
  }
  const uint64_t RangeStart = GuestBase;
  const uint64_t RangeEnd = (Size > std::numeric_limits<uint64_t>::max() - GuestBase)
                              ? std::numeric_limits<uint64_t>::max()
                              : (GuestBase + Size);
  const bool SinglePage = (RangeStart >> WasmMemoryPageShift) == ((RangeEnd - 1) >> WasmMemoryPageShift);
  std::atomic<uint8_t>* SingleDirtyByte = nullptr;
  uint32_t MatchingSlots = 0;
  // GlobalTrackedDirtyRanges slot array is only mutated under WasmGuestMemoryWriterGuard,
  // so scanning while holding WasmGuestMemoryReadGuard / JitReadScope is lock-free.
  for (const auto& Slot : GlobalTrackedDirtyRanges) {
    const bool IdentityMatches = AddressSpaceIdentity == 0 || Slot.AddressSpaceIdentity == 0 ||
                                 Slot.AddressSpaceIdentity == AddressSpaceIdentity;
    if (Slot.DirtyPages == nullptr || !IdentityMatches || RangeStart >= Slot.GuestByteEnd || RangeEnd <= Slot.GuestByteStart) {
      continue;
    }
    OutWasTracked = true;
    ++MatchingSlots;
    const uint64_t OverlapStart = std::max(RangeStart, Slot.GuestByteStart);
    const uint64_t OverlapEnd = std::min(RangeEnd, Slot.GuestByteEnd);
    const uint64_t FirstPage = (OverlapStart - Slot.GuestStart) >> WasmMemoryPageShift;
    const uint64_t LastPage = ((OverlapEnd - 1 - Slot.GuestStart) >> WasmMemoryPageShift) + 1;
    for (uint64_t p = FirstPage; p < LastPage; ++p) {
      if (Slot.DirtyPages[p].load(std::memory_order_relaxed) == 0) {
        Slot.DirtyPages[p].store(1, std::memory_order_release);
      }
    }
    if (SinglePage && MatchingSlots == 1 &&
        (RangeStart & ~WasmMemoryPageMask) >= Slot.GuestByteStart &&
        ((RangeStart & ~WasmMemoryPageMask) + WasmMemoryPageSize) <= Slot.GuestByteEnd) {
      SingleDirtyByte = &Slot.DirtyPages[FirstPage];
    } else {
      SingleDirtyByte = nullptr;
    }
  }
  if (OutWasTracked) {
    // Publish dirty marks before the caller performs the guest memory write.
    std::atomic_thread_fence(std::memory_order_release);
  }
  return MatchingSlots == 1 ? SingleDirtyByte : nullptr;
}

inline void MarkGuestDirtyRange(uint64_t GuestBase, uint64_t Size, uint64_t AddressSpaceIdentity = 0) noexcept {
  if (Size == 0 || __builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0, 1)) {
    return;
  }
  const uint64_t RangeStart = GuestBase;
  const uint64_t RangeEnd = (Size > std::numeric_limits<uint64_t>::max() - GuestBase)
                              ? std::numeric_limits<uint64_t>::max()
                              : (GuestBase + Size);
  bool MatchedAny = false;
  TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
  for (auto& Slot : GlobalTrackedDirtyRanges) {
    const bool IdentityMatches = AddressSpaceIdentity == 0 || Slot.AddressSpaceIdentity == 0 ||
                                 Slot.AddressSpaceIdentity == AddressSpaceIdentity;
    if (Slot.DirtyPages == nullptr || !IdentityMatches || RangeStart >= Slot.GuestByteEnd || RangeEnd <= Slot.GuestByteStart) {
      continue;
    }
    MatchedAny = true;
    const uint64_t OverlapStart = std::max(RangeStart, Slot.GuestByteStart);
    const uint64_t OverlapEnd = std::min(RangeEnd, Slot.GuestByteEnd);
    const uint64_t FirstPage = (OverlapStart - Slot.GuestStart) >> WasmMemoryPageShift;
    const uint64_t LastPage = ((OverlapEnd - 1 - Slot.GuestStart) >> WasmMemoryPageShift) + 1;
    for (uint64_t p = FirstPage; p < LastPage; ++p) {
      Slot.DirtyPages[p].store(1, std::memory_order_release);
    }
  }
  if (MatchedAny) {
    // Publish dirty marks before any subsequent guest memory write.
    std::atomic_thread_fence(std::memory_order_release);
  }
}

inline bool IsTrackedGuestPageClean(uint64_t GuestPage, uint64_t AddressSpaceIdentity = 0) noexcept {
  if (__builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0, 1)) {
    return false;
  }
  TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
  bool AllClean = false;
  return IsGuestPageTrackedLocked(AddressSpaceIdentity, GuestPage, nullptr, &AllClean) && AllClean;
}

template<typename GetFlatWritePages, typename GetFlatDirtyFlags>
inline bool SnapshotAndClearTrackedDirtyRange(uint64_t GuestAddress, uint64_t Size, uint64_t AddressSpaceIdentity,
                                              std::vector<uint8_t>& OutDirty, bool& OutAnyDirty,
                                              GetFlatWritePages&& GetWritePages,
                                              GetFlatDirtyFlags&& GetDirtyFlags) noexcept {
  OutAnyDirty = false;
  if (Size == 0 || __builtin_expect(ActiveTrackedDirtyRangeCount.load(std::memory_order_relaxed) == 0, 1) ||
      Size > std::numeric_limits<uint64_t>::max() - GuestAddress) {
    return false;
  }
  const uint64_t RangeStart = GuestAddress;
  const uint64_t RangeEnd = GuestAddress + Size;
  WasmGuestMemoryWriterGuard WriterGuard;
  TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
  TrackedDirtyRangeSlot* Match = nullptr;
  for (auto& Slot : GlobalTrackedDirtyRanges) {
    const bool IdentityMatches = AddressSpaceIdentity == 0 || Slot.AddressSpaceIdentity == 0 ||
                                 Slot.AddressSpaceIdentity == AddressSpaceIdentity;
    if (Slot.DirtyPages != nullptr && IdentityMatches && Slot.GuestByteStart == RangeStart &&
        Slot.GuestByteEnd == RangeEnd) {
      if (Match != nullptr) {
        // A wildcard query or duplicate observer cannot identify which host
        // copy is being refreshed. Leave dirty state for a full byte compare.
        return false;
      }
      Match = &Slot;
    }
  }
  if (Match == nullptr || Match->ObserverCount != 1) {
    return false;
  }
  for (const auto& Slot : GlobalTrackedDirtyRanges) {
    const bool IdentityMatches = AddressSpaceIdentity == 0 || Slot.AddressSpaceIdentity == 0 ||
                                 Slot.AddressSpaceIdentity == AddressSpaceIdentity;
    if (Slot.DirtyPages != nullptr && &Slot != Match && IdentityMatches &&
        RangeStart < Slot.GuestByteEnd && Slot.GuestByteStart < RangeEnd) {
      // Another observer shares bytes in this query. Without an observer token,
      // leave all bits intact and let the caller compare the requested bytes.
      return false;
    }
  }

  const uint64_t FirstPage = (RangeStart - Match->GuestStart) >> WasmMemoryPageShift;
  const uint64_t LastPage = ((RangeEnd - 1 - Match->GuestStart) >> WasmMemoryPageShift) + 1;
  const uint64_t PageCount = LastPage - FirstPage;
  auto* WritePages = GetWritePages();
  auto* DirtyFlags = GetDirtyFlags();
  constexpr uint64_t Flat32Limit = uint64_t {1} << 32;
  OutDirty.resize(static_cast<size_t>(PageCount));
  for (uint64_t i = 0; i < PageCount; ++i) {
    uint8_t Dirty = Match->DirtyPages[FirstPage + i].load(std::memory_order_acquire);
    const uint64_t GuestPage = Match->GuestStart + ((FirstPage + i) << WasmMemoryPageShift);
    if (DirtyFlags != nullptr && GuestPage < Flat32Limit) {
      const size_t PageIdx = static_cast<size_t>(GuestPage >> WasmMemoryPageShift);
      if (DirtyFlags[PageIdx].load(std::memory_order_acquire) != 0) {
        Dirty = 1;
        DirtyFlags[PageIdx].store(0, std::memory_order_release);
      }
    }
    OutDirty[static_cast<size_t>(i)] = Dirty;
    if (Dirty != 0) {
      Match->DirtyPages[FirstPage + i].store(0, std::memory_order_release);
      // Pages using Bit-0 FlatWritePages record future writes inline into
      // FlatDirtyFlags[PageIdx], so keep them populated across frames. Clear
      // any untagged legacy entry if DirtyFlags is unavailable.
      if (WritePages != nullptr && DirtyFlags == nullptr && GuestPage < Flat32Limit) {
        WritePages[GuestPage >> WasmMemoryPageShift].store(0, std::memory_order_release);
      }
      OutAnyDirty = true;
    }
  }
  return true;
}

template<typename GetFlatWritePages>
inline bool SnapshotAndClearTrackedDirtyRange(uint64_t GuestAddress, uint64_t Size, uint64_t AddressSpaceIdentity,
                                              std::vector<uint8_t>& OutDirty, bool& OutAnyDirty,
                                              GetFlatWritePages&& GetWritePages) noexcept {
  return SnapshotAndClearTrackedDirtyRange(GuestAddress, Size, AddressSpaceIdentity, OutDirty, OutAnyDirty,
                                           std::forward<GetFlatWritePages>(GetWritePages),
                                           []() noexcept -> std::atomic<uint8_t>* { return nullptr; });
}

inline bool SnapshotAndClearTrackedDirtyRange(uint64_t GuestAddress, uint64_t Size, uint64_t AddressSpaceIdentity,
                                              std::vector<uint8_t>& OutDirty, bool& OutAnyDirty) noexcept {
  return SnapshotAndClearTrackedDirtyRange(GuestAddress, Size, AddressSpaceIdentity, OutDirty, OutAnyDirty,
                                           []() noexcept -> std::atomic<uint64_t>* { return nullptr; });
}

inline bool SnapshotAndClearTrackedDirtyRange(uint64_t GuestAddress, uint64_t Size, std::vector<uint8_t>& OutDirty,
                                              bool& OutAnyDirty) noexcept {
  return SnapshotAndClearTrackedDirtyRange(GuestAddress, Size, 0, OutDirty, OutAnyDirty);
}

inline void RestoreTrackedDirtyRange(uint64_t GuestAddress, uint64_t Size, uint64_t AddressSpaceIdentity,
                                     const std::vector<uint8_t>& DirtyPages) noexcept {
  if (Size == 0 || Size > std::numeric_limits<uint64_t>::max() - GuestAddress) {
    return;
  }
  const uint64_t RangeEnd = GuestAddress + Size;
  WasmGuestMemoryWriterGuard WriterGuard;
  TrackedDirtyRangeGuard Guard(GlobalTrackedDirtyRangeLock);
  for (auto& Slot : GlobalTrackedDirtyRanges) {
    if (Slot.DirtyPages == nullptr || Slot.AddressSpaceIdentity != AddressSpaceIdentity ||
        Slot.GuestByteStart != GuestAddress || Slot.GuestByteEnd != RangeEnd || Slot.ObserverCount != 1) {
      continue;
    }
    const uint64_t FirstPage = (GuestAddress - Slot.GuestStart) >> WasmMemoryPageShift;
    const uint64_t LastPage = ((RangeEnd - 1 - Slot.GuestStart) >> WasmMemoryPageShift) + 1;
    const uint64_t PageCount = LastPage - FirstPage;
    for (uint64_t i = 0; i < PageCount && i < DirtyPages.size(); ++i) {
      if (DirtyPages[static_cast<size_t>(i)] != 0) {
        Slot.DirtyPages[FirstPage + i].store(1, std::memory_order_release);
      }
    }
    return;
  }
}

struct WasmMemoryPageCacheEntry {
  uint64_t GuestPage {};
  uint64_t HostPage {};
  uint32_t Perms {};
  uint32_t EntryEpoch {};
  uint64_t HostDelta {};
};
static_assert(sizeof(WasmMemoryPageCacheEntry) == 32,
              "WasmMemoryPageCacheEntry must remain 32 bytes");

struct alignas(64) WasmMemoryPageCache {
  uint64_t LocalEpoch {};
  uint64_t BoundIdentity {};
  uint64_t MicroTlbHits {};
  WasmMemoryPageCacheEntry LastEntry0 {};
  WasmMemoryPageCacheEntry LastEntry1 {};
  WasmMemoryPageCacheEntry LastEntry2 {};
  alignas(64) std::array<WasmMemoryPageCacheEntry, WasmMemoryPageCacheSize> Entries {};

  constexpr WasmMemoryPageCache() noexcept = default;

  WasmMemoryPageCache(const WasmMemoryPageCache&) = delete;
  WasmMemoryPageCache& operator=(const WasmMemoryPageCache&) = delete;
  WasmMemoryPageCache(WasmMemoryPageCache&&) = delete;
  WasmMemoryPageCache& operator=(WasmMemoryPageCache&&) = delete;

  static constexpr unsigned MixShift = 14;
  static constexpr size_t Index(uint64_t GuestPage) noexcept {
    const uint64_t PageNum = GuestPage >> WasmMemoryPageShift;
    return static_cast<size_t>((PageNum ^ (PageNum >> MixShift)) & (WasmMemoryPageCacheSize - 1));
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
    auto PromoteToMainTable = [&](const WasmMemoryPageCacheEntry& Hit) noexcept {
      auto& Slot = Entries[Index(GuestPage)];
      if (Slot.GuestPage != GuestPage || Slot.EntryEpoch != static_cast<uint32_t>(LocalEpoch)) {
        Slot = Hit;
      }
    };
    if (__builtin_expect(LastEntry0.GuestPage == GuestPage &&
                         (LastEntry0.Perms & RequiredPerm) == RequiredPerm, 1)) {
      ++MicroTlbHits;
      PromoteToMainTable(LastEntry0);
      return LastEntry0.HostPage + PageOffset;
    }
    if (LastEntry1.GuestPage == GuestPage &&
        (LastEntry1.Perms & RequiredPerm) == RequiredPerm) {
      ++MicroTlbHits;
      std::swap(LastEntry0, LastEntry1);
      PromoteToMainTable(LastEntry0);
      return LastEntry0.HostPage + PageOffset;
    }
    if (LastEntry2.GuestPage == GuestPage &&
        (LastEntry2.Perms & RequiredPerm) == RequiredPerm) {
      ++MicroTlbHits;
      const auto Hit = LastEntry2;
      LastEntry2 = LastEntry1;
      LastEntry1 = LastEntry0;
      LastEntry0 = Hit;
      PromoteToMainTable(LastEntry0);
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
    (void)RequiredPerm;
    auto CommitEntry = [&](uint32_t FinalPerms) noexcept {
      Sync(Epoch, AddressSpaceIdentity);
      const WasmMemoryPageCacheEntry Entry {
        GuestPage, HostPage, FinalPerms, static_cast<uint32_t>(Epoch), HostPage - GuestPage};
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
      if (IsGuestPageTrackedLocked(AddressSpaceIdentity, GuestPage)) {
        // Keep 64-bit WasmMemoryPageCache Write masked on tracked dirty pages so
        // SnapshotAndClearTrackedDirtyRange never needs to bump GlobalGuestMemorySeq
        // (32-bit FlatWritePages caches dirty writes and revokes selectively per page).
        Perms &= ~uint32_t {2};
        if (Perms == 0) {
          return;
        }
        CommitEntry(Perms);
        return;
      }
    }
    CommitEntry(Perms);
  }
};
static_assert(offsetof(WasmMemoryPageCache, Entries) % 64 == 0,
              "WasmMemoryPageCache::Entries must be 64-byte aligned");

inline WasmGuestMemorySuspendJitReadScope::~WasmGuestMemorySuspendJitReadScope() {
  if (__builtin_expect(Suspended, 0)) {
    GlobalGuestMemoryRWLock.LockRead(Stripe);
    ThreadJitReaderLockState.Stripe = Stripe;
    ThreadJitReaderLockState.Depth = 1;
    const uint64_t SeqAfterResume = GlobalGuestMemorySeq.load(std::memory_order_relaxed);
    if (__builtin_expect(SeqAfterResume != SeqBeforeSuspend, 0)) {
      if (ThreadJitReaderLockState.ActivePageCache != nullptr) {
        ThreadJitReaderLockState.ActivePageCache->Clear();
      }
      if (ThreadJitReaderLockState.FrameSeqReadTagSlot != nullptr) {
        *ThreadJitReaderLockState.FrameSeqReadTagSlot = (SeqAfterResume << 32) | 1ULL;
      }
    }
  }
}

} // namespace FEXCore::CPU
