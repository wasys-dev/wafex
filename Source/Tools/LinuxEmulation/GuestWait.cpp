// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestWait.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestRusage32.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void WafexFlushDeferredHostSignalMask();
}
#endif

namespace {
using FEX::HLE::Wasm::GuestRusage64;
using FEX::HLE::Wasm::GuestTimeval64;

void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::WafexFlushDeferredHostSignalMask();
#endif
}

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

} // namespace

static_assert(sizeof(void*) == sizeof(std::uint64_t), "wait4 adapter requires 64-bit host pointers");
static_assert(sizeof(pid_t) == sizeof(std::int32_t), "Linux pid_t must be 32 bits");
static_assert(sizeof(int) == sizeof(std::int32_t), "Linux wait status must be 32 bits");
static_assert(sizeof(long) == sizeof(std::int64_t), "x86-64 rusage counters must be 64 bits");
static_assert(sizeof(timeval) == 16 && offsetof(timeval, tv_sec) == 0 && offsetof(timeval, tv_usec) == 8 &&
                sizeof(((timeval*)nullptr)->tv_sec) == 8 && sizeof(((timeval*)nullptr)->tv_usec) == 8,
              "x86-64 wait4 timevals must contain two 64-bit fields");
static_assert(sizeof(struct rusage) >= sizeof(GuestRusage64) && offsetof(struct rusage, ru_utime) == 0 &&
                offsetof(struct rusage, ru_stime) == 16 && offsetof(struct rusage, ru_maxrss) == 32 &&
                offsetof(struct rusage, ru_ixrss) == 40 && offsetof(struct rusage, ru_idrss) == 48 &&
                offsetof(struct rusage, ru_isrss) == 56 && offsetof(struct rusage, ru_minflt) == 64 &&
                offsetof(struct rusage, ru_majflt) == 72 && offsetof(struct rusage, ru_nswap) == 80 &&
                offsetof(struct rusage, ru_inblock) == 88 && offsetof(struct rusage, ru_oublock) == 96 &&
                offsetof(struct rusage, ru_msgsnd) == 104 && offsetof(struct rusage, ru_msgrcv) == 112 &&
                offsetof(struct rusage, ru_nsignals) == 120 && offsetof(struct rusage, ru_nvcsw) == 128 &&
                offsetof(struct rusage, ru_nivcsw) == 136,
              "host rusage fields must match the x86-64 ABI");
static_assert(sizeof(GuestTimeval64) == 16 && sizeof(GuestRusage64) == 144 && offsetof(GuestRusage64, InvoluntaryContextSwitches) == 136);

namespace {
std::uint64_t RunGuestWait4(std::int32_t Pid, std::uint64_t GuestStatus, std::int32_t Options, std::uint64_t GuestRusage,
                            bool IsCompat32) {
  int HostStatus {};
  struct rusage HostUsage {};
  int* Status = GuestStatus == 0 ? nullptr : &HostStatus;
  struct rusage* Usage = GuestRusage == 0 ? nullptr : &HostUsage;
  if ((Options & WNOHANG) == 0) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  const pid_t Result = ::wait4(static_cast<pid_t>(Pid), Status, Options, Usage);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  // WNOHANG can return zero without writing either host output. Leave guest
  // memory untouched in that case, including any caller-provided sentinels.
  if (Result == 0) {
    return 0;
  }

  // wait4 has already reaped a positive result at this point. As with Linux,
  // a bad guest output pointer reports EFAULT but cannot undo that reap.
  if (GuestStatus != 0) {
    const std::int32_t GuestExitStatus = static_cast<std::int32_t>(HostStatus);
    if (!ValidateGuestBuffer(GuestStatus, sizeof(GuestExitStatus))) {
      return ErrorResult(EFAULT);
    }
    const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestStatus)), &GuestExitStatus,
                                            sizeof(GuestExitStatus));
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
  }

  if (GuestRusage != 0) {
    int CopyError {};
    if (IsCompat32) {
      const FEX::HLE::Wasm::GuestRusage32 GuestUsage = FEX::HLE::Wasm::ToGuestRusage32(HostUsage);
      if (!ValidateGuestBuffer(GuestRusage, sizeof(GuestUsage))) {
        return ErrorResult(EFAULT);
      }
      CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestRusage)), &GuestUsage,
                                    sizeof(GuestUsage));
    } else {
      const GuestRusage64 GuestUsage = FEX::HLE::Wasm::ToGuestRusage64(HostUsage);
      if (!ValidateGuestBuffer(GuestRusage, sizeof(GuestUsage))) {
        return ErrorResult(EFAULT);
      }
      CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestRusage)), &GuestUsage,
                                    sizeof(GuestUsage));
    }
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
  }

  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestWait4(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestStatus, std::int32_t Options, std::uint64_t GuestRusage) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunGuestWait4(Pid, GuestStatus, Options, GuestRusage, false);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestWait4_32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestStatus, std::int32_t Options, std::uint64_t GuestRusage) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunGuestWait4(Pid, GuestStatus, Options, GuestRusage, true);
}
