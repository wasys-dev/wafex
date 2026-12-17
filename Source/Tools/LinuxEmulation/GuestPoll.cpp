// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestPoll.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "wafex/GuestPollBuffer.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/TemporarySignalMask.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <poll.h>
#include <sys/resource.h>
#include <sys/personality.h>
#include <sys/syscall.h>
#include <unistd.h>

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

struct X86KernelTimespec64 {
  std::int64_t Seconds;
  std::int64_t Nanoseconds;
};

struct X86KernelTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

struct LinuxPollListHeader {
  void* Next;
  std::uint32_t Length;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm ppoll requires 64-bit pointers");
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t), "Wasm ppoll requires 64-bit syscall words");
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t), "Wasm ppoll requires 64-bit size_t");
static_assert(sizeof(struct pollfd) == 8, "Linux x86-64 pollfd ABI must be 8 bytes");
static_assert(offsetof(struct pollfd, fd) == 0);
static_assert(offsetof(struct pollfd, events) == 4);
static_assert(offsetof(struct pollfd, revents) == 6);
static_assert(sizeof(X86KernelTimespec64) == 16, "Linux x86-64 __kernel_timespec ABI must be 16 bytes");
static_assert(offsetof(X86KernelTimespec64, Seconds) == 0);
static_assert(offsetof(X86KernelTimespec64, Nanoseconds) == 8);
static_assert(sizeof(X86KernelTimespec32) == 8, "Linux x86 ppoll time32 ABI must be 8 bytes");
static_assert(offsetof(X86KernelTimespec32, Seconds) == 0);
static_assert(offsetof(X86KernelTimespec32, Nanoseconds) == 4);
static_assert(sizeof(LinuxPollListHeader) == 16);

#if !defined(SYS_ppoll)
#error "Wasm64 ppoll compatibility requires the Linux ppoll syscall"
#endif

constexpr std::size_t PollStackFDCount = FEX::HLE::kGuestPollStackFDCount;
static_assert(PollStackFDCount == 30, "Keep the initial copy chunk aligned with Linux do_sys_poll");
constexpr std::uint64_t KernelSignalSetSize = sizeof(std::uint64_t);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

unsigned long HostAddress(const void* Pointer) noexcept {
  return static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

bool GuestRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  return FEX::HLE::GuestPollRangeFits(Address, Size);
}

std::uint64_t GuestAddressAt(std::uint64_t Base, std::size_t Offset) noexcept {
  return Base + static_cast<std::uint64_t>(Offset);
}
} // namespace

static std::uint64_t RunPpoll(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFds, std::uint64_t NfdsArgument,
                              std::uint64_t GuestTimeout, std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize,
                              bool GuestTimeoutIs32Bit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // The x86-64 syscall declares nfds as unsigned int. Match its low-word
  // narrowing before limits checks and array-size arithmetic.
  const auto Nfds = static_cast<std::uint32_t>(NfdsArgument);
  // Linux's zero-length scoped write still performs access_ok(ufds, 0). It
  // accepts the inclusive task-size boundary, but rejects higher addresses.
  // Keep that failure until after ppoll has waited and updated the timeout.
  const bool ZeroLengthOutputFault = Nfds == 0 && GuestFds > FEX::HLE::SyscallHandler::TASK_MAX_64BIT;

  X86KernelTimespec64 Timeout {};
  const X86KernelTimespec64* HostTimeout = nullptr;
  if (GuestTimeout != 0) {
    if (GuestTimeoutIs32Bit) {
      X86KernelTimespec32 GuestTimeout32 {};
      if (!GuestRangeFits(GuestTimeout, sizeof(GuestTimeout32)) ||
          Wasm64CopyFromUser(&GuestTimeout32, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimeout)),
                              sizeof(GuestTimeout32)) != 0) {
        return ErrorResult(EFAULT);
      }
      Timeout.Seconds = GuestTimeout32.Seconds;
      Timeout.Nanoseconds = GuestTimeout32.Nanoseconds;
    } else {
      if (!GuestRangeFits(GuestTimeout, sizeof(Timeout)) ||
          Wasm64CopyFromUser(&Timeout, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestTimeout)), sizeof(Timeout)) != 0) {
        return ErrorResult(EFAULT);
      }
    }
    if (Timeout.Seconds < 0 || Timeout.Nanoseconds < 0 || Timeout.Nanoseconds >= 1'000'000'000) {
      return ErrorResult(EINVAL);
    }
    HostTimeout = &Timeout;
  }

  std::uint64_t SignalMask {};
  const std::uint64_t* HostSignalMask = nullptr;
  if (GuestSignalMask != 0) {
    // set_user_sigmask checks the kernel-sized set before touching the pointer.
    if (SignalSetSize != KernelSignalSetSize) {
      return ErrorResult(EINVAL);
    }
    if (!GuestRangeFits(GuestSignalMask, sizeof(SignalMask)) ||
        Wasm64CopyFromUser(&SignalMask, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestSignalMask)), sizeof(SignalMask)) != 0) {
      return ErrorResult(EFAULT);
    }
    HostSignalMask = &SignalMask;
  }

  // do_sys_poll rejects nfds against RLIMIT_NOFILE before reading ufds.
  // Skip the extra getrlimit syscall for stack-buffered small polls; kernel ppoll still enforces RLIMIT_NOFILE.
  bool AboveDescriptorLimit = false;
  if (Nfds > PollStackFDCount) {
    struct rlimit Limit {};
    errno = 0;
    if (::getrlimit(RLIMIT_NOFILE, &Limit) != 0) {
      const int Error = errno;
      return ErrorResult(Error == 0 ? EIO : Error);
    }
    AboveDescriptorLimit = static_cast<std::uint64_t>(Nfds) > static_cast<std::uint64_t>(Limit.rlim_cur);
  }
  if (static_cast<std::size_t>(Nfds) > std::numeric_limits<std::size_t>::max() / sizeof(struct pollfd)) {
    // On Wasm64 this is unreachable for the syscall's 32-bit nfds, but keep
    // the multiplication guard explicit for the host allocation below.
    return ErrorResult(EINVAL);
  }
  const std::size_t DescriptorBytes = static_cast<std::size_t>(Nfds) * sizeof(struct pollfd);
  const bool DescriptorRangeFits = Nfds == 0 || GuestRangeFits(GuestFds, DescriptorBytes);

  std::array<struct pollfd, PollStackFDCount> StackDescriptors {};
  struct pollfd* Descriptors = StackDescriptors.data();
  FEX::HLE::GuestPollHeapAlloc HeapDescriptors {nullptr, &std::free};

  const std::size_t InitialCount = std::min<std::size_t>(Nfds, PollStackFDCount);
  const std::size_t InitialBytes = InitialCount * sizeof(struct pollfd);
  int PrePollError = 0;
  bool HaveDescriptors = false;
  if (AboveDescriptorLimit) {
    PrePollError = EINVAL;
  } else if (!DescriptorRangeFits) {
    PrePollError = EFAULT;
  } else if (InitialBytes != 0 && Wasm64CopyFromUser(StackDescriptors.data(),
                                                      reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestFds)), InitialBytes) != 0) {
    PrePollError = EFAULT;
  } else {
    HaveDescriptors = true;
  }

  if (PrePollError == 0 && static_cast<std::size_t>(Nfds) > PollStackFDCount) {
    HeapDescriptors.reset(static_cast<struct pollfd*>(std::malloc(DescriptorBytes)));
    if (!HeapDescriptors) {
      PrePollError = ENOMEM;
      HaveDescriptors = false;
    } else {
      std::memcpy(HeapDescriptors.get(), StackDescriptors.data(), InitialBytes);
      const std::size_t RemainingBytes = DescriptorBytes - InitialBytes;
      const std::uint64_t RemainingAddress = GuestAddressAt(GuestFds, InitialBytes);
      if (Wasm64CopyFromUser(HeapDescriptors.get() + InitialCount,
                              reinterpret_cast<const void*>(static_cast<std::uintptr_t>(RemainingAddress)), RemainingBytes) != 0) {
        PrePollError = EFAULT;
        HaveDescriptors = false;
      } else {
        Descriptors = HeapDescriptors.get();
      }
    }
  }

  if (PrePollError != 0) {
    return ErrorResult(PrePollError);
  }

  const bool HasNonzeroTimeout = HostTimeout != nullptr && (Timeout.Seconds != 0 || Timeout.Nanoseconds != 0);
  if (Nfds == 0 && HostTimeout != nullptr && !HasNonzeroTimeout && HostSignalMask == nullptr && !ZeroLengthOutputFault) {
    return 0;
  }
  std::uint64_t EffectiveSignalMask {};
  const std::uint64_t* EffectiveHostSignalMask = nullptr;
  Wafex::TemporarySyscallSignalMaskScope TemporarySignalMaskScope {Frame, HostSignalMask != nullptr, SignalMask};
  if (HostSignalMask != nullptr) {
    EffectiveSignalMask = TemporarySignalMaskScope.HostMask();
    EffectiveHostSignalMask = &EffectiveSignalMask;
  } else {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  const long RawResult =
    Wafex::HostSyscall(static_cast<long>(SYS_ppoll), HostAddress(Nfds == 0 || !HaveDescriptors ? nullptr : Descriptors),
                         static_cast<unsigned long>(Nfds), HostAddress(HostTimeout), HostAddress(EffectiveHostSignalMask),
                         static_cast<unsigned long>(SignalSetSize));
  const int Error = RawResult == -1 ? (errno != 0 ? errno : EIO) : 0;

  // do_sys_poll writes revents after do_poll even when it was interrupted.
  // Its earlier nfds/copy/allocation failures return before this copyout.
  int OutputError = 0;
  if (Nfds != 0 && HaveDescriptors && (RawResult >= 0 || Error == EINTR)) {
    for (std::uint32_t Index = 0; Index < Nfds; ++Index) {
      const std::size_t Offset = static_cast<std::size_t>(Index) * sizeof(struct pollfd) + offsetof(struct pollfd, revents);
      const std::uint64_t GuestRevents = GuestAddressAt(GuestFds, Offset);
      const auto* Revents = reinterpret_cast<const std::byte*>(Descriptors + Index) + offsetof(struct pollfd, revents);
      if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestRevents)), Revents, sizeof(Descriptors->revents)) != 0) {
        OutputError = EFAULT;
        break;
      }
    }
  }

  if (HasNonzeroTimeout && (FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame)->persona & STICKY_TIMEOUTS) == 0) {
    // Linux poll_select_finish updates a nonzero timeout only when
    // !STICKY_TIMEOUTS. If copy_to_user then fails, it falls through to the
    // sticky return path and preserves ret (mapping only ERESTARTNOHAND to
    // EINTR), so a failed copyout must not replace the poll result here.
    if (GuestTimeoutIs32Bit) {
      // A compat timeout cannot grow beyond its signed 32-bit input seconds.
      // Preserve its original 8-byte layout when returning the kernel's
      // remaining time.
      const X86KernelTimespec32 GuestTimeout32 {
        .Seconds = static_cast<std::int32_t>(Timeout.Seconds),
        .Nanoseconds = static_cast<std::int32_t>(Timeout.Nanoseconds),
      };
      (void)Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestTimeout)), &GuestTimeout32,
                              sizeof(GuestTimeout32));
    } else {
      (void)Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestTimeout)), &Timeout, sizeof(Timeout));
    }
  }

  if (ZeroLengthOutputFault) {
    return ErrorResult(EFAULT);
  }
  if (OutputError != 0) {
    return ErrorResult(OutputError);
  }
  if (PrePollError != 0) {
    return ErrorResult(PrePollError);
  }
  return RawResult == -1 ? ErrorResult(Error) : static_cast<std::uint64_t>(RawResult);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPpoll64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFds,
                                                                    std::uint64_t Nfds, std::uint64_t GuestTimeout,
                                                                    std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize) {
  return RunPpoll(Frame, GuestFds, Nfds, GuestTimeout, GuestSignalMask, SignalSetSize, false);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPpoll32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFds,
                                                                    std::uint64_t Nfds, std::uint64_t GuestTimeout,
                                                                    std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize) {
  return RunPpoll(Frame, GuestFds, Nfds, GuestTimeout, GuestSignalMask, SignalSetSize, true);
}
