// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestWaitID.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestRusage32.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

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

// The Linux x86-64 waitid siginfo ABI is 128 bytes. waitid writes only these
// six fields; the rest of the union is caller-owned and must be left intact.
struct alignas(8) X86WaitInfo {
  int32_t Signo;
  int32_t Error;
  int32_t Code;
  std::array<std::byte, 4> HeaderPadding {};
  int32_t PID;
  uint32_t UID;
  int32_t Status;
  std::array<std::byte, 100> UnionTail {};
};

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

template<typename T>
bool CopyFieldToGuest(uint64_t GuestInfo, size_t Offset, const T& Value) noexcept {
  if (Offset > UINT64_MAX - GuestInfo) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestInfo + Offset)), &Value, sizeof(Value)) == 0;
}

bool IsGuestRangeNumericallyValid(uint64_t Address, size_t Size, bool IsCompat32) noexcept {
  if (Size == 0) {
    return true;
  }

  const uint64_t MaxAddress = IsCompat32 ? UINT32_MAX : UINT64_MAX;
  return Address <= MaxAddress && static_cast<uint64_t>(Size - 1) <= MaxAddress - Address;
}

bool CopyWaitInfoToGuest(uint64_t GuestInfo, const X86WaitInfo& Info, bool IsCompat32) noexcept {
  // The kernel's user_write_access_begin checks the complete siginfo address
  // range numerically, then each unsafe_put_user checks only its own field.
  // In particular, an unmapped compat union tail does not by itself fail if
  // the six fields below are writable.
  if (!IsGuestRangeNumericallyValid(GuestInfo, sizeof(X86WaitInfo), IsCompat32)) {
    return false;
  }

  if (IsCompat32) {
    return CopyFieldToGuest(GuestInfo, 0, Info.Signo) && CopyFieldToGuest(GuestInfo, 4, Info.Error) &&
           CopyFieldToGuest(GuestInfo, 8, Info.Code) && CopyFieldToGuest(GuestInfo, 12, Info.PID) &&
           CopyFieldToGuest(GuestInfo, 16, Info.UID) && CopyFieldToGuest(GuestInfo, 20, Info.Status);
  }

  return CopyFieldToGuest(GuestInfo, offsetof(X86WaitInfo, Signo), Info.Signo) &&
         CopyFieldToGuest(GuestInfo, offsetof(X86WaitInfo, Error), Info.Error) &&
         CopyFieldToGuest(GuestInfo, offsetof(X86WaitInfo, Code), Info.Code) &&
         CopyFieldToGuest(GuestInfo, offsetof(X86WaitInfo, PID), Info.PID) &&
         CopyFieldToGuest(GuestInfo, offsetof(X86WaitInfo, UID), Info.UID) &&
         CopyFieldToGuest(GuestInfo, offsetof(X86WaitInfo, Status), Info.Status);
}

uint64_t RunGuestWaitID(int32_t Which, int32_t PID, uint64_t GuestInfo, int32_t Options, uint64_t GuestRusage, bool IsCompat32) {
  X86WaitInfo Info {};
  GuestRusage64 Usage {};
  if ((Options & WNOHANG) == 0) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_waitid, static_cast<long>(Which), static_cast<long>(PID),
                                          static_cast<long>(reinterpret_cast<uintptr_t>(&Info)), static_cast<long>(Options),
                                          static_cast<long>(GuestRusage == 0 ? 0 : reinterpret_cast<uintptr_t>(&Usage)));
  const int SyscallError = Result == -1 ? (errno != 0 ? errno : EIO) : 0;

  // The pinned kernel writes rusage before siginfo and only when an event was
  // actually reported. A later guest copyout fault cannot undo a consumed
  // child result.
  const bool HasEvent = Info.Signo == SIGCHLD;
  if (HasEvent && GuestRusage != 0) {
    if (IsCompat32) {
      if (!IsGuestRangeNumericallyValid(GuestRusage, sizeof(FEX::HLE::Wasm::GuestRusage32), true)) {
        return ErrorResult(EFAULT);
      }
      const FEX::HLE::Wasm::GuestRusage32 CompatUsage = FEX::HLE::Wasm::ToGuestRusage32(Usage);
      if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestRusage)), &CompatUsage,
                            sizeof(CompatUsage)) != 0) {
        return ErrorResult(EFAULT);
      }
    } else {
      if (!IsGuestRangeNumericallyValid(GuestRusage, sizeof(Usage), false) ||
          Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestRusage)), &Usage, sizeof(Usage)) != 0) {
        return ErrorResult(EFAULT);
      }
    }
  }

  // waitid writes the six siginfo fields even for WNOHANG without an event,
  // and also after wait selection/option errors. Preserve that error ordering:
  // a guest copyout error replaces the saved syscall error.
  if (GuestInfo != 0 && !CopyWaitInfoToGuest(GuestInfo, Info, IsCompat32)) {
    return ErrorResult(EFAULT);
  }

  return Result == -1 ? ErrorResult(SyscallError) : static_cast<uint64_t>(Result);
}
} // namespace

static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(unsigned long) == sizeof(uint64_t));
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(X86WaitInfo) == 128 && alignof(X86WaitInfo) == 8);
static_assert(offsetof(X86WaitInfo, Signo) == 0);
static_assert(offsetof(X86WaitInfo, Error) == 4);
static_assert(offsetof(X86WaitInfo, Code) == 8);
static_assert(offsetof(X86WaitInfo, PID) == 16);
static_assert(offsetof(X86WaitInfo, UID) == 20);
static_assert(offsetof(X86WaitInfo, Status) == 24);
static_assert(sizeof(siginfo_t) == sizeof(X86WaitInfo) && alignof(siginfo_t) == alignof(X86WaitInfo));
static_assert(offsetof(siginfo_t, si_signo) == 0 && offsetof(siginfo_t, si_errno) == 4 && offsetof(siginfo_t, si_code) == 8);
static_assert(offsetof(siginfo_t, si_pid) == 16 && offsetof(siginfo_t, si_uid) == 20 && offsetof(siginfo_t, si_status) == 24);
static_assert(sizeof(GuestTimeval64) == 16);
static_assert(sizeof(GuestRusage64) == 144 && offsetof(GuestRusage64, InvoluntaryContextSwitches) == 136);
static_assert(sizeof(struct rusage) >= sizeof(GuestRusage64) && offsetof(struct rusage, ru_utime) == 0 &&
              offsetof(struct rusage, ru_stime) == 16 && offsetof(struct rusage, ru_maxrss) == 32 &&
              offsetof(struct rusage, ru_ixrss) == 40 && offsetof(struct rusage, ru_idrss) == 48 &&
              offsetof(struct rusage, ru_isrss) == 56 && offsetof(struct rusage, ru_minflt) == 64 &&
              offsetof(struct rusage, ru_majflt) == 72 && offsetof(struct rusage, ru_nswap) == 80 &&
              offsetof(struct rusage, ru_inblock) == 88 && offsetof(struct rusage, ru_oublock) == 96 &&
              offsetof(struct rusage, ru_msgsnd) == 104 && offsetof(struct rusage, ru_msgrcv) == 112 &&
              offsetof(struct rusage, ru_nsignals) == 120 && offsetof(struct rusage, ru_nvcsw) == 128 &&
              offsetof(struct rusage, ru_nivcsw) == 136);

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestWaitID64(FEXCore::Core::CpuStateFrame* Frame, int32_t Which,
                                                                  int32_t PID, uint64_t GuestInfo, int32_t Options,
                                                                  uint64_t GuestRusage) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunGuestWaitID(Which, PID, GuestInfo, Options, GuestRusage, false);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestWaitID32(FEXCore::Core::CpuStateFrame* Frame, int32_t Which,
                                                                  int32_t PID, uint64_t GuestInfo, int32_t Options,
                                                                  uint64_t GuestRusage) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunGuestWaitID(Which, PID, GuestInfo, Options, GuestRusage, true);
}
