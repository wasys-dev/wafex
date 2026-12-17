// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestRobustList.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestFutex.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
struct RobustListHead64ABI {
  std::uint64_t ListNext;
  std::int64_t FutexOffset;
  std::uint64_t ListOpPending;
};
static_assert(sizeof(RobustListHead64ABI) == 24);

struct RobustListHead32ABI {
  std::uint32_t ListNext;
  std::int32_t FutexOffset;
  std::uint32_t ListOpPending;
};
static_assert(sizeof(RobustListHead32ABI) == 12);

constexpr std::uint64_t RobustListHeadSize = sizeof(RobustListHead64ABI);
constexpr std::uint64_t RobustListLimit = 2048;
constexpr std::uint32_t WasmPageShift = 16;
constexpr std::size_t MaximumNoFaultCopySize = RobustListHeadSize;

struct GuestSpan {
  std::uint64_t HostAddress {};
  std::size_t Length {};
};

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

int ProbeNativeRobustList(std::int32_t Pid) noexcept {
  // Use owned outputs only as a kernel permission/liveness probe. The native
  // robust-list address belongs to the FEX host thread and must never be
  // returned as a guest address.
  void* NativeHead {};
  std::size_t NativeLength {};
  errno = 0;
  if (::syscall(static_cast<long>(SYS_get_robust_list), static_cast<long>(Pid), static_cast<long>(reinterpret_cast<std::uintptr_t>(&NativeHead)),
                static_cast<long>(reinterpret_cast<std::uintptr_t>(&NativeLength)), 0L, 0L, 0L) < 0) {
    const int Error = errno;
    return Error != 0 ? Error : EIO;
  }
  return EOPNOTSUPP;
}

bool IsValidLinearRange(std::uint64_t Address, std::size_t Length) noexcept {
  if (Address == 0 || Length == 0 || Length > std::numeric_limits<std::uint64_t>::max() - Address ||
      Address > std::numeric_limits<std::uintptr_t>::max() ||
      Length > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(Address)) {
    return false;
  }

#if defined(ARCHITECTURE_wasm64)
  const std::uint64_t PageCount = static_cast<std::uint64_t>(__builtin_wasm_memory_size(0));
  if (PageCount <= (std::numeric_limits<std::uint64_t>::max() >> WasmPageShift)) {
    const std::uint64_t LinearMemoryBytes = PageCount << WasmPageShift;
    if (Address > LinearMemoryBytes || Length > LinearMemoryBytes - Address) {
      return false;
    }
  }
#endif
  return true;
}

// Robust-list exit handling must not turn a malformed guest pointer into a
// deferred guest page fault. These bounded helpers inspect one small object at
// a time and return false when the guest mapping cannot be accessed.
bool CopyGuestNoFault(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, void* Buffer, std::size_t Length, bool WriteGuest) noexcept {
  if (Frame == nullptr || Buffer == nullptr || Length == 0 || Length > MaximumNoFaultCopySize || GuestAddress == 0 ||
      Length > std::numeric_limits<std::uint64_t>::max() - GuestAddress) {
    return false;
  }

  FEXCore::CPU::WasmGuestMemoryGuard Guard;
#if defined(ARCHITECTURE_wasm64)
  if (auto* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
    const std::uint32_t RequiredProtection = WriteGuest ? FEXCore::CPU::WasmGuestAddressSpace::Write : FEXCore::CPU::WasmGuestAddressSpace::Read;
    const auto Check = AddressSpace->CheckLocked(GuestAddress, Length, RequiredProtection, Guard);
    if (Check.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None) {
      return false;
    }

    std::array<GuestSpan, MaximumNoFaultCopySize> Spans {};
    std::size_t SpanCount {};
    std::size_t TotalTranslated {};
    std::uint64_t GuestCursor = GuestAddress;
    while (TotalTranslated < Length) {
      const std::size_t Remaining = Length - TotalTranslated;
      const auto Translation = AddressSpace->TranslateLocked(GuestCursor, Remaining, RequiredProtection, Guard);
      if (Translation.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Translation.Length == 0 || Translation.Length > Remaining ||
          SpanCount == Spans.size() || !IsValidLinearRange(Translation.HostAddress, static_cast<std::size_t>(Translation.Length))) {
        return false;
      }
      Spans[SpanCount++] = {Translation.HostAddress, static_cast<std::size_t>(Translation.Length)};
      TotalTranslated += static_cast<std::size_t>(Translation.Length);
      GuestCursor += Translation.Length;
    }

    auto* Bytes = static_cast<std::uint8_t*>(Buffer);
    std::size_t Offset {};
    if (WriteGuest) {
      AddressSpace->MarkPrivateFileCowLocked(GuestAddress, Length, Guard);
    }
    for (std::size_t Index = 0; Index < SpanCount; ++Index) {
      auto* HostBytes = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(Spans[Index].HostAddress));
      if (WriteGuest) {
        std::memcpy(HostBytes, Bytes + Offset, Spans[Index].Length);
      } else {
        std::memcpy(Bytes + Offset, HostBytes, Spans[Index].Length);
      }
      Offset += Spans[Index].Length;
    }
    if (WriteGuest) {
      AddressSpace->MarkSharedFileWriteLocked(GuestAddress, Length, Guard);
    }
    return true;
  }
#endif

  if (!IsValidLinearRange(GuestAddress, Length)) {
    return false;
  }
  auto* GuestBytes = reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(GuestAddress));
  if (WriteGuest) {
    std::memcpy(GuestBytes, Buffer, Length);
  } else {
    std::memcpy(Buffer, GuestBytes, Length);
  }
  return true;
}

bool ReadGuestU64NoFault(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t& Value) noexcept {
  return CopyGuestNoFault(Frame, Address, &Value, sizeof(Value), false);
}

bool ReadGuestU32NoFault(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint32_t& Value) noexcept {
  return CopyGuestNoFault(Frame, Address, &Value, sizeof(Value), false);
}

enum class OwnerDiedResult : std::uint8_t {
  Stop,
  NoWake,
  Wake,
  Retry,
};

OwnerDiedResult TryMarkFutexOwnerDied(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, std::uint32_t TID, bool Pending) noexcept {
  if ((GuestAddress & (alignof(std::uint32_t) - 1)) != 0 || Frame == nullptr ||
      GuestAddress > std::numeric_limits<std::uint64_t>::max() - sizeof(std::uint32_t)) {
    return OwnerDiedResult::Stop;
  }

  FEXCore::CPU::WasmGuestMemoryGuard Guard;
  std::uint64_t HostAddress = GuestAddress;
#if defined(ARCHITECTURE_wasm64)
  if (auto* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
    const auto RequiredProtection = FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write;
    const auto Check = AddressSpace->CheckLocked(GuestAddress, sizeof(std::uint32_t), RequiredProtection, Guard);
    if (Check.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None) {
      return OwnerDiedResult::Stop;
    }

    const auto Translation = AddressSpace->TranslateLocked(GuestAddress, sizeof(std::uint32_t), RequiredProtection, Guard);
    if (Translation.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Translation.Length < sizeof(std::uint32_t) ||
        !IsValidLinearRange(Translation.HostAddress, sizeof(std::uint32_t))) {
      return OwnerDiedResult::Stop;
    }
    HostAddress = Translation.HostAddress;
  } else
#endif
    if (!IsValidLinearRange(GuestAddress, sizeof(std::uint32_t))) {
    return OwnerDiedResult::Stop;
  }

  if ((HostAddress & (alignof(std::uint32_t) - 1)) != 0) {
    return OwnerDiedResult::Stop;
  }

  auto* HostWord = reinterpret_cast<std::uint32_t*>(static_cast<std::uintptr_t>(HostAddress));
  std::atomic_ref<std::uint32_t> AtomicWord {*HostWord};
  std::uint32_t Old = AtomicWord.load(std::memory_order_acquire);
  const std::uint32_t Owner = Old & FUTEX_TID_MASK;

  // Linux wakes a non-PI pending operation whose owner is already zero,
  // without modifying its futex word.
  if (Pending && Owner == 0) {
    return OwnerDiedResult::Wake;
  }
  if (Owner != TID) {
    return OwnerDiedResult::NoWake;
  }

  const std::uint32_t NewValue = (Old & FUTEX_WAITERS) | FUTEX_OWNER_DIED;
#if defined(ARCHITECTURE_wasm64)
  if (auto* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
    // The kernel's cmpxchg performs a write access even when its comparison
    // later fails; only mark after the owner check reaches this real CAS.
    AddressSpace->MarkPrivateFileCowLocked(GuestAddress, sizeof(NewValue), Guard);
  }
#endif
  if (!AtomicWord.compare_exchange_strong(Old, NewValue, std::memory_order_acq_rel, std::memory_order_acquire)) {
    return OwnerDiedResult::Retry;
  }
#if defined(ARCHITECTURE_wasm64)
  if (auto* AddressSpace = Frame->WasmAddressSpace; AddressSpace != nullptr && AddressSpace->PermissionsEnabledLocked(Guard)) {
    AddressSpace->MarkSharedFileWriteLocked(GuestAddress, sizeof(NewValue), Guard);
  }
#endif
  return (Old & FUTEX_WAITERS) != 0 ? OwnerDiedResult::Wake : OwnerDiedResult::NoWake;
}

bool ProcessRobustFutex(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t FutexAddress, std::uint32_t TID, bool PI, bool Pending) noexcept {
  // PI futexes require the kernel's rtmutex/exit_pi_state path. Do not treat a
  // regular futex update as equivalent for those entries.
  if (PI) {
    return true;
  }

  for (;;) {
    const OwnerDiedResult Result = TryMarkFutexOwnerDied(Frame, FutexAddress, TID, Pending);
    switch (Result) {
    case OwnerDiedResult::Stop: return false;
    case OwnerDiedResult::NoWake: return true;
    case OwnerDiedResult::Wake:
      // Use Linux's shared-key FUTEX_WAKE. The futex backend resolves private
      // VMAs and regular-file aliases; some shared-anonymous/special-file keys
      // remain unsupported and must not be changed into private wakes.
      (void)WafexGuestFutex(Frame, FutexAddress, FUTEX_WAKE, 1, 0, 0, 0);
      return true;
    case OwnerDiedResult::Retry: continue;
    }
  }
}

bool ProcessRobustEntry64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Entry, std::int64_t FutexOffset, std::uint32_t TID, bool PI,
                          bool Pending) noexcept {
  if (PI) {
    return true;
  }

  std::uint64_t FutexAddress;
  if (FutexOffset >= 0) {
    const auto PositiveOffset = static_cast<std::uint64_t>(FutexOffset);
    if (Entry > std::numeric_limits<std::uint64_t>::max() - PositiveOffset) {
      return false;
    }
    FutexAddress = Entry + PositiveOffset;
  } else {
    // Avoid negating INT64_MIN directly.
    const auto NegativeOffset = static_cast<std::uint64_t>(-(FutexOffset + 1)) + 1;
    if (Entry < NegativeOffset) {
      return false;
    }
    FutexAddress = Entry - NegativeOffset;
  }

  return ProcessRobustFutex(Frame, FutexAddress, TID, PI, Pending);
}

bool ProcessRobustEntry32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Entry, std::int32_t FutexOffset, std::uint32_t TID, bool PI,
                          bool Pending) noexcept {
  if (PI) {
    return true;
  }

  // compat_futex_uaddr() adds a compat_uptr_t base and compat_long_t offset,
  // producing a compat pointer with the guest's 32-bit wraparound semantics.
  const std::uint32_t FutexAddress = Entry + static_cast<std::uint32_t>(FutexOffset);
  return ProcessRobustFutex(Frame, FutexAddress, TID, PI, Pending);
}

bool AddAddress(std::uint64_t Base, std::uint64_t Offset, std::uint64_t& Result) noexcept {
  if (Base > std::numeric_limits<std::uint64_t>::max() - Offset) {
    return false;
  }
  Result = Base + Offset;
  return true;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetRobustList64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Head, std::uint64_t Length) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Length != RobustListHeadSize) {
    return ErrorResult(EINVAL);
  }

  auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
#if defined(ARCHITECTURE_wasm64)
  ThreadObject->ThreadInfo.WasmRobustListWordSize = static_cast<std::uint32_t>(sizeof(std::uint64_t));
#endif
  std::atomic_ref<std::uint64_t>(ThreadObject->ThreadInfo.robust_list_head).store(Head, std::memory_order_release);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetRobustList32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Head, std::uint32_t Length) {
  // The compat ABI has a 12-byte robust_list_head. Like Linux, record the
  // guest pointer without probing it; the kernel does not read the head here.
  if (Length != 12) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }

  auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
#if defined(ARCHITECTURE_wasm64)
  ThreadObject->ThreadInfo.WasmRobustListWordSize = static_cast<std::uint32_t>(sizeof(std::uint32_t));
#endif
  std::atomic_ref<std::uint64_t>(ThreadObject->ThreadInfo.robust_list_head).store(Head, std::memory_order_release);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetRobustList64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t HeadOut, std::uint64_t LengthOut) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }

  auto* CurrentThread = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  const auto CurrentTID = CurrentThread->ThreadInfo.TID.load(std::memory_order_acquire);
  const auto TargetTID = Pid == 0 ? CurrentTID : (Pid > 0 ? static_cast<std::uint32_t>(Pid) : 0);

  FEX::HLE::WasmThreadMetadata Target {};
  const bool HasTarget =
    TargetTID != 0 && FEX::HLE::_SyscallHandler != nullptr && FEX::HLE::_SyscallHandler->TM.GetWasmThreadMetadata(TargetTID, Target);
  if (!HasTarget || Target.PID != CurrentThread->ThreadInfo.PID || Target.ContextIdentity != Frame->Thread->CTX ||
      Frame->WasmAddressSpace == nullptr) {
    return ErrorResult(ProbeNativeRobustList(Pid));
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  const std::uint64_t Head = Target.RobustListHead;
  const std::uint64_t Length = RobustListHeadSize;
  // Linux writes the length first. If the head output then faults, the length
  // remains visible to the caller.
  if (!ValidateGuestBuffer(LengthOut, sizeof(Length)) ||
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(LengthOut)), &Length, sizeof(Length)) != 0) {
    return ErrorResult(EFAULT);
  }
  if (!ValidateGuestBuffer(HeadOut, sizeof(Head)) ||
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(HeadOut)), &Head, sizeof(Head)) != 0) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetRobustList32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint32_t HeadOut, std::uint32_t LengthOut) {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return ErrorResult(EFAULT);
  }

  auto* CurrentThread = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  if (CurrentThread == nullptr) {
    return ErrorResult(EFAULT);
  }
  const auto CurrentTID = CurrentThread->ThreadInfo.TID.load(std::memory_order_acquire);
  const auto TargetTID = Pid == 0 ? CurrentTID : (Pid > 0 ? static_cast<std::uint32_t>(Pid) : 0);

  FEX::HLE::WasmThreadMetadata Target {};
  const bool HasTarget =
    TargetTID != 0 && FEX::HLE::_SyscallHandler != nullptr && FEX::HLE::_SyscallHandler->TM.GetWasmThreadMetadata(TargetTID, Target);
  if (!HasTarget || Target.PID != CurrentThread->ThreadInfo.PID || Target.ContextIdentity != Frame->Thread->CTX || Frame->WasmAddressSpace == nullptr) {
    return ErrorResult(ProbeNativeRobustList(Pid));
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  const std::uint32_t Head = static_cast<std::uint32_t>(Target.RobustListHead);
  constexpr std::uint32_t Length = 12;
  // The compat kernel writes len_ptr first, then head_ptr. Preserve the
  // partial-write behavior when the second user copy fails.
  if (!ValidateGuestBuffer(LengthOut, sizeof(Length)) ||
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(LengthOut)), &Length, sizeof(Length)) != 0) {
    return ErrorResult(EFAULT);
  }
  if (!ValidateGuestBuffer(HeadOut, sizeof(Head)) ||
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(HeadOut)), &Head, sizeof(Head)) != 0) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

namespace FEX::HLE {
void CleanupGuestRobustList(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  if (Frame == nullptr || Frame->Thread == nullptr) {
    return;
  }

  auto* ThreadObject = ThreadManager::GetStateObjectFromCPUState(Frame);
  const std::uint64_t Head = std::atomic_ref<std::uint64_t>(ThreadObject->ThreadInfo.robust_list_head).load(std::memory_order_acquire);
  const std::uint32_t TID = ThreadObject->ThreadInfo.TID.load(std::memory_order_relaxed) & FUTEX_TID_MASK;
  if (Head == 0 || TID == 0) {
    return;
  }

#if defined(ARCHITECTURE_wasm64)
  const std::uint32_t WordSize = ThreadObject->ThreadInfo.WasmRobustListWordSize;
#else
  constexpr std::uint32_t WordSize = static_cast<std::uint32_t>(sizeof(std::uint64_t));
#endif

  if (WordSize == sizeof(std::uint32_t)) {
    const std::uint32_t Head32 = static_cast<std::uint32_t>(Head);
    // These additions intentionally wrap at the compat pointer width, matching
    // the kernel's compat_uptr_t arithmetic.
    const std::uint32_t HeadNextAddress = Head32 + static_cast<std::uint32_t>(offsetof(RobustListHead32ABI, ListNext));
    const std::uint32_t FutexOffsetAddress = Head32 + static_cast<std::uint32_t>(offsetof(RobustListHead32ABI, FutexOffset));
    const std::uint32_t PendingAddress = Head32 + static_cast<std::uint32_t>(offsetof(RobustListHead32ABI, ListOpPending));

    std::uint32_t RawEntry;
    std::uint32_t RawPending;
    std::uint32_t RawOffset;
    if (!ReadGuestU32NoFault(Frame, HeadNextAddress, RawEntry) || !ReadGuestU32NoFault(Frame, FutexOffsetAddress, RawOffset) ||
        !ReadGuestU32NoFault(Frame, PendingAddress, RawPending)) {
      return;
    }

    const std::int32_t FutexOffset = std::bit_cast<std::int32_t>(RawOffset);
    const std::uint32_t Pending = RawPending & ~std::uint32_t {1};
    const bool PendingPI = (RawPending & 1) != 0;
    std::uint32_t Entry = RawEntry & ~std::uint32_t {1};
    bool PI = (RawEntry & 1) != 0;
    std::uint64_t Limit = RobustListLimit;

    while (Entry != Head32) {
      std::uint32_t RawNext;
      const bool NextValid = ReadGuestU32NoFault(Frame, Entry, RawNext);

      // Match Linux ordering: read next, process this entry unless pending,
      // then stop if reading next failed.
      if (Entry != Pending && !ProcessRobustEntry32(Frame, Entry, FutexOffset, TID, PI, false)) {
        return;
      }
      if (!NextValid) {
        return;
      }

      Entry = RawNext & ~std::uint32_t {1};
      PI = (RawNext & 1) != 0;
      if (--Limit == 0) {
        break;
      }
    }

    if (Pending != 0) {
      (void)ProcessRobustEntry32(Frame, Pending, FutexOffset, TID, PendingPI, true);
    }
    return;
  }

  if (WordSize != sizeof(std::uint64_t)) {
    return;
  }

  std::uint64_t HeadNextAddress;
  std::uint64_t FutexOffsetAddress;
  std::uint64_t PendingAddress;
  if (!AddAddress(Head, offsetof(RobustListHead64ABI, ListNext), HeadNextAddress) ||
      !AddAddress(Head, offsetof(RobustListHead64ABI, FutexOffset), FutexOffsetAddress) ||
      !AddAddress(Head, offsetof(RobustListHead64ABI, ListOpPending), PendingAddress)) {
    return;
  }

  std::uint64_t RawEntry;
  std::uint64_t RawPending;
  std::uint64_t RawOffset;
  if (!ReadGuestU64NoFault(Frame, HeadNextAddress, RawEntry) || !ReadGuestU64NoFault(Frame, FutexOffsetAddress, RawOffset) ||
      !ReadGuestU64NoFault(Frame, PendingAddress, RawPending)) {
    return;
  }

  const std::int64_t FutexOffset = std::bit_cast<std::int64_t>(RawOffset);
  const std::uint64_t Pending = RawPending & ~std::uint64_t {1};
  const bool PendingPI = (RawPending & 1) != 0;
  std::uint64_t Entry = RawEntry & ~std::uint64_t {1};
  bool PI = (RawEntry & 1) != 0;
  std::uint64_t Limit = RobustListLimit;

  while (Entry != Head) {
    std::uint64_t RawNext;
    const bool NextValid = ReadGuestU64NoFault(Frame, Entry, RawNext);

    // Linux reads the next pointer first, then handles the current entry, and
    // only afterward exits on a fault reading that next pointer.
    if (Entry != Pending && !ProcessRobustEntry64(Frame, Entry, FutexOffset, TID, PI, false)) {
      return;
    }
    if (!NextValid) {
      return;
    }

    Entry = RawNext & ~std::uint64_t {1};
    PI = (RawNext & 1) != 0;
    if (--Limit == 0) {
      break;
    }
  }

  if (Pending != 0) {
    (void)ProcessRobustEntry64(Frame, Pending, FutexOffset, TID, PendingPI, true);
  }
}
} // namespace FEX::HLE
