// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestEpoll.h"
#include "Tools/LinuxEmulation/GuestEpollInternal.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Tools/LinuxEmulation/TemporarySignalMask.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 epoll syscall ABI requires 64-bit pointers");
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t), "Linux64 syscall words must be 64 bits");
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t), "Linux64 size_t must be 64 bits");
static_assert(sizeof(struct timespec) == 16, "Linux64 epoll_pwait2 timespec ABI must be 16 bytes");
static_assert(offsetof(struct timespec, tv_sec) == 0);
static_assert(offsetof(struct timespec, tv_nsec) == 8);
static_assert(sizeof(((struct timespec*)nullptr)->tv_sec) == sizeof(std::int64_t));
static_assert(sizeof(((struct timespec*)nullptr)->tv_nsec) == sizeof(std::int64_t));

#if !defined(SYS_epoll_pwait)
#error "Wasm64 epoll_pwait compatibility requires the Linux epoll_pwait syscall"
#endif
#if !defined(SYS_epoll_pwait2)
#error "Wasm64 epoll_pwait2 compatibility requires the Linux epoll_pwait2 syscall"
#endif

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void WafexFlushDeferredHostSignalMask();
}
#endif

namespace {
void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::WafexFlushDeferredHostSignalMask();
#endif
}
} // namespace

namespace {
constexpr std::uint64_t KernelSignalSetSize = sizeof(std::uint64_t);
constexpr std::int64_t NanosecondsPerSecond = 1'000'000'000;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long HostAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

bool IsGuestUserRange(std::uint64_t Address, std::uint64_t Length) noexcept {
  const std::uint64_t Maximum = FEX::HLE::SyscallHandler::TASK_MAX_64BIT;
  return Address <= Maximum && Length <= Maximum - Address;
}

int CopySignalMask(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize,
                   std::uint64_t& HostSignalMask) noexcept {
  if (GuestSignalMask == 0) {
    // set_user_sigmask() ignores sigsetsize when the mask pointer is null.
    return 0;
  }
  if (SignalSetSize != KernelSignalSetSize) {
    return EINVAL;
  }
  if (!IsGuestUserRange(GuestSignalMask, sizeof(HostSignalMask))) {
    return EFAULT;
  }
  (void)Frame;
  return Wasm64CopyFromUser(&HostSignalMask, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestSignalMask)), sizeof(HostSignalMask));
}

struct HostEventBuffer {
  std::array<struct epoll_event, FEX::HLE::EpollInternal::kGuestEpollStackEventCount> StackEvents;
  FEX::HLE::EpollInternal::GuestEpollHeapAlloc Storage {nullptr, &std::free};
  struct epoll_event* Events {};
  bool ForceKernelRangeFault {};

  void* SyscallPointer() const noexcept {
    return ForceKernelRangeFault ? reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max()) : Events;
  }
};

int AllocateHostEvents(std::int32_t MaxEvents, std::uint64_t GuestEvents, HostEventBuffer& Buffer) noexcept {
  if (MaxEvents <= 0 || MaxEvents > FEX::HLE::EpollInternal::MaxLinuxEpollEvents) {
    // Let the single raw syscall preserve fd-before-maxevents validation order.
    return 0;
  }

  const std::uint64_t GuestBytes = static_cast<std::uint64_t>(MaxEvents) * FEX::HLE::EpollInternal::LinuxKernelEpollEventSize;
  Buffer.ForceKernelRangeFault = !IsGuestUserRange(GuestEvents, GuestBytes);
  if (Buffer.ForceKernelRangeFault) {
    // ep_check_params() performs access_ok before checking the descriptor's type.
    // A deliberately invalid host user address preserves fd/maxevents ordering
    // while keeping the guest pointer out of the host syscall.
    return 0;
  }

  const std::size_t Count = static_cast<std::size_t>(MaxEvents);
  if (Count > std::numeric_limits<std::size_t>::max() / sizeof(struct epoll_event)) {
    return EINVAL;
  }
  Buffer.Events =
    FEX::HLE::EpollInternal::SelectGuestEpollBuffer(Count, Buffer.StackEvents.data(), Buffer.StackEvents.size(), Buffer.Storage);
  if (Buffer.Events == nullptr) {
    return ENOMEM;
  }
  return 0;
}

int CopyHostEventsToGuest(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestEvents, const struct epoll_event* HostEvents,
                          std::int32_t Result) noexcept {
  if (Result < 0) {
    return EIO;
  }
  if (HostEvents == nullptr) {
    return -EFAULT;
  }
  if (static_cast<std::uint32_t>(Result) > static_cast<std::uint32_t>(FEX::HLE::EpollInternal::MaxLinuxEpollEvents)) {
    return EIO;
  }

  const std::size_t ReturnedCount = static_cast<std::size_t>(Result);
  for (std::size_t Index = 0; Index < ReturnedCount; ++Index) {
    struct epoll_event HostEvent {};
    const auto* HostBytes = reinterpret_cast<const std::byte*>(HostEvents);
    std::memcpy(&HostEvent, HostBytes + Index * sizeof(struct epoll_event), sizeof(HostEvent));
    const FEX::HLE::EpollInternal::LinuxX64EpollEvent GuestEvent = FEX::HLE::EpollInternal::ToGuestEvent(HostEvent);
    const std::uint64_t GuestAddress = GuestEvents + Index * FEX::HLE::EpollInternal::LinuxKernelEpollEventSize;
    const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), &GuestEvent, sizeof(GuestEvent));
    if (CopyError != 0) {
      // Linux ep_send_events_proc returns the number of events already copied
      // when a later event faults; only a fault on the first event is -EFAULT.
      return Index == 0 ? -CopyError : static_cast<int>(Index);
    }
  }
  (void)Frame;
  return Result;
}

long RawEpollPwait(std::int32_t EpollFD, HostEventBuffer& Buffer, std::int32_t MaxEvents, std::int32_t Timeout,
                   std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize, std::uint64_t HostSignalMask) noexcept {
  const void* SignalMask = GuestSignalMask == 0 ? nullptr : &HostSignalMask;
  if (SignalMask == nullptr) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  return ::syscall(static_cast<long>(SYS_epoll_pwait), static_cast<long>(EpollFD), HostAddress(Buffer.SyscallPointer()),
                   static_cast<long>(MaxEvents), static_cast<long>(Timeout), HostAddress(SignalMask), static_cast<unsigned long>(SignalSetSize));
}

long RawEpollPwait2(std::int32_t EpollFD, HostEventBuffer& Buffer, std::int32_t MaxEvents, const struct timespec* Timeout,
                    std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize, std::uint64_t HostSignalMask) noexcept {
  const void* SignalMask = GuestSignalMask == 0 ? nullptr : &HostSignalMask;
  if (SignalMask == nullptr) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  return ::syscall(static_cast<long>(SYS_epoll_pwait2), static_cast<long>(EpollFD), HostAddress(Buffer.SyscallPointer()),
                   static_cast<long>(MaxEvents), Timeout == nullptr ? 0L : HostAddress(Timeout), HostAddress(SignalMask),
                   static_cast<unsigned long>(SignalSetSize));
}

std::uint64_t FinishWait(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestEvents, HostEventBuffer& Buffer, long RawResult) noexcept {
  if (RawResult == -1) {
    return ErrorResult(errno != 0 ? errno : EIO);
  }
  if (RawResult < 0 || RawResult > FEX::HLE::EpollInternal::MaxLinuxEpollEvents) {
    return ErrorResult(EIO);
  }
  WafexRefreshSmallSharedMappingsIfDue(Frame, 1'000'000ULL);
  if (RawResult == 0) {
    return 0;
  }

  const int CopyResult = CopyHostEventsToGuest(Frame, GuestEvents, Buffer.Events, static_cast<std::int32_t>(RawResult));
  return CopyResult < 0 ? ErrorResult(-CopyResult) : static_cast<std::uint64_t>(CopyResult);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestEpollPwait64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD, std::uint64_t GuestEvents, std::int32_t MaxEvents,
                         std::int32_t Timeout, std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::uint64_t HostSignalMask {};
  const int MaskError = CopySignalMask(Frame, GuestSignalMask, SignalSetSize, HostSignalMask);
  if (MaskError != 0) {
    return ErrorResult(MaskError);
  }

  HostEventBuffer Buffer;
  const int AllocationError = AllocateHostEvents(MaxEvents, GuestEvents, Buffer);
  if (AllocationError != 0) {
    return ErrorResult(AllocationError);
  }

  Wafex::TemporarySyscallSignalMaskScope TemporarySignalMaskScope {Frame, GuestSignalMask != 0, HostSignalMask};
  const std::uint64_t EffectiveHostSignalMask =
    GuestSignalMask != 0 ? TemporarySignalMaskScope.HostMask() : HostSignalMask;

  const long RawResult = RawEpollPwait(EpollFD, Buffer, MaxEvents, Timeout, GuestSignalMask, SignalSetSize, EffectiveHostSignalMask);
  return FinishWait(Frame, GuestEvents, Buffer, RawResult);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestEpollPwait2(FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD, std::uint64_t GuestEvents, std::int32_t MaxEvents,
                        std::uint64_t GuestTimeout, std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // epoll_pwait2 reads and validates its timeout before applying sigmask.
  struct timespec HostTimeout {};
  const struct timespec* TimeoutPointer {};
  if (GuestTimeout != 0) {
    if (!IsGuestUserRange(GuestTimeout, sizeof(HostTimeout))) {
      return ErrorResult(EFAULT);
    }
    const int CopyError =
      Wasm64CopyFromUser(&HostTimeout, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimeout)), sizeof(HostTimeout));
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
    if (HostTimeout.tv_sec < 0 || HostTimeout.tv_nsec < 0 || HostTimeout.tv_nsec >= NanosecondsPerSecond) {
      return ErrorResult(EINVAL);
    }
    TimeoutPointer = &HostTimeout;
  }

  std::uint64_t HostSignalMask {};
  const int MaskError = CopySignalMask(Frame, GuestSignalMask, SignalSetSize, HostSignalMask);
  if (MaskError != 0) {
    return ErrorResult(MaskError);
  }

  HostEventBuffer Buffer;
  const int AllocationError = AllocateHostEvents(MaxEvents, GuestEvents, Buffer);
  if (AllocationError != 0) {
    return ErrorResult(AllocationError);
  }

  Wafex::TemporarySyscallSignalMaskScope TemporarySignalMaskScope {Frame, GuestSignalMask != 0, HostSignalMask};
  const std::uint64_t EffectiveHostSignalMask =
    GuestSignalMask != 0 ? TemporarySignalMaskScope.HostMask() : HostSignalMask;

  const long RawResult =
    RawEpollPwait2(EpollFD, Buffer, MaxEvents, TimeoutPointer, GuestSignalMask, SignalSetSize, EffectiveHostSignalMask);
  return FinishWait(Frame, GuestEvents, Buffer, RawResult);
}
