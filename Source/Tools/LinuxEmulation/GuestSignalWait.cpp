// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSignalWait.h"

#include "ArchHelpers/UContext.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestSignalInfo32.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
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

struct X86Timespec64 {
  int64_t Seconds;
  int64_t Nanoseconds;
};

struct X86Timespec32 {
  int32_t Seconds;
  int32_t Nanoseconds;
};

enum class TimeoutLayout : uint8_t {
  Time32,
  Time64,
};

enum class SigInfoLayout : uint8_t {
  X86_64,
  X86_32,
};

// The x86-64 siginfo ABI is 3 32-bit header fields followed by an 8-byte
// aligned 112-byte union. The target wasm kernel uses asm-generic signal UAPI;
// x86-64 uses the same generic layout (without the x32 compatibility variant).
struct alignas(8) X86SigInfoWire {
  int32_t Signo;
  int32_t Error;
  int32_t Code;
  alignas(8) std::array<std::byte, 112> Fields {};
};

static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(unsigned long) == sizeof(uint64_t));
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(X86Timespec64) == 16);
static_assert(offsetof(X86Timespec64, Seconds) == 0);
static_assert(offsetof(X86Timespec64, Nanoseconds) == 8);
static_assert(sizeof(X86Timespec32) == 8);
static_assert(offsetof(X86Timespec32, Seconds) == 0);
static_assert(offsetof(X86Timespec32, Nanoseconds) == 4);
static_assert(sizeof(struct timespec) == sizeof(X86Timespec64));
static_assert(offsetof(struct timespec, tv_sec) == 0);
static_assert(offsetof(struct timespec, tv_nsec) == 8);

static_assert(sizeof(X86SigInfoWire) == 128);
static_assert(alignof(X86SigInfoWire) == 8);
static_assert(offsetof(X86SigInfoWire, Signo) == 0);
static_assert(offsetof(X86SigInfoWire, Error) == 4);
static_assert(offsetof(X86SigInfoWire, Code) == 8);
static_assert(offsetof(X86SigInfoWire, Fields) == 16);

// Check the actual target UAPI type against the x86-64 user ABI offsets. These
// assertions also cover the syscall's shared kernel siginfo layout.
static_assert(sizeof(siginfo_t) == sizeof(X86SigInfoWire));
static_assert(alignof(siginfo_t) == alignof(X86SigInfoWire));
static_assert(offsetof(siginfo_t, si_signo) == 0);
static_assert(offsetof(siginfo_t, si_errno) == 4);
static_assert(offsetof(siginfo_t, si_code) == 8);
static_assert(offsetof(siginfo_t, si_pid) == 16);
static_assert(offsetof(siginfo_t, si_uid) == 20);
static_assert(offsetof(siginfo_t, si_value) == 24);
static_assert(offsetof(siginfo_t, si_addr) == 16);
static_assert(offsetof(siginfo_t, si_addr_lsb) == 24);
static_assert(offsetof(siginfo_t, si_lower) == 32);
static_assert(offsetof(siginfo_t, si_upper) == 40);
static_assert(offsetof(siginfo_t, si_band) == 16);
static_assert(offsetof(siginfo_t, si_fd) == 24);
static_assert(offsetof(siginfo_t, si_call_addr) == 16);
static_assert(offsetof(siginfo_t, si_syscall) == 24);
static_assert(offsetof(siginfo_t, si_arch) == 28);
static_assert(offsetof(siginfo_t, si_status) == 24);
static_assert(offsetof(siginfo_t, si_utime) == 32);
static_assert(offsetof(siginfo_t, si_stime) == 40);
static_assert(sizeof(FEXCore::x86::siginfo_t) == 128);
static_assert(offsetof(FEXCore::x86::siginfo_t, si_signo) == 0);
static_assert(offsetof(FEXCore::x86::siginfo_t, si_errno) == 4);
static_assert(offsetof(FEXCore::x86::siginfo_t, si_code) == 8);
static_assert(offsetof(FEXCore::x86::siginfo_t, _sifields) == 12);

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

bool ValidateGuestBuffer(uint64_t GuestAddress, size_t Size) {
  constexpr uint64_t MaxAddress = static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

template<typename T>
bool CopyFromGuest(uint64_t GuestAddress, T& Value) {
  if (!ValidateGuestBuffer(GuestAddress, sizeof(T))) {
    return false;
  }
  return Wasm64CopyFromUser(&Value, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), sizeof(T)) == 0;
}

bool CopyToGuest(uint64_t GuestAddress, const void* Source, size_t Size) {
  if (!ValidateGuestBuffer(GuestAddress, Size)) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress)), Source, Size) == 0;
}

bool IsValidTimeout(const X86Timespec64& Timeout) {
  constexpr int64_t NanosecondsPerSecond = 1'000'000'000LL;
  return Timeout.Seconds >= 0 && Timeout.Nanoseconds >= 0 && Timeout.Nanoseconds < NanosecondsPerSecond;
}

uint64_t RunSignalTimedWait(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSet, uint64_t GuestInfo, uint64_t GuestTimeout,
                            uint64_t SigSetSize, TimeoutLayout TimeoutFormat, SigInfoLayout InfoFormat) {
  if (SigSetSize != sizeof(uint64_t)) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  uint64_t SignalSet {};
  if (!CopyFromGuest(GuestSet, SignalSet)) {
    return ErrorResult(EFAULT);
  }

  X86Timespec64 Timeout {};
  const X86Timespec64* TimeoutPointer {};
  if (GuestTimeout != 0) {
    if (TimeoutFormat == TimeoutLayout::Time32) {
      X86Timespec32 Timeout32 {};
      if (!CopyFromGuest(GuestTimeout, Timeout32)) {
        return ErrorResult(EFAULT);
      }
      Timeout.Seconds = Timeout32.Seconds;
      Timeout.Nanoseconds = Timeout32.Nanoseconds;
    } else {
      if (!CopyFromGuest(GuestTimeout, Timeout)) {
        return ErrorResult(EFAULT);
      }
    }
    if (!IsValidTimeout(Timeout)) {
      return ErrorResult(EINVAL);
    }
    TimeoutPointer = &Timeout;
  }

  siginfo_t HostInfo {};
  FlushDeferredHostSignalMask();
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_rt_sigtimedwait, static_cast<long>(reinterpret_cast<uintptr_t>(&SignalSet)),
                                          static_cast<long>(GuestInfo == 0 ? 0 : reinterpret_cast<uintptr_t>(&HostInfo)),
                                          static_cast<long>(TimeoutPointer == nullptr ? 0 : reinterpret_cast<uintptr_t>(TimeoutPointer)),
                                          static_cast<long>(sizeof(SignalSet)));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  if (Result > 0 && GuestInfo != 0) {
    if (InfoFormat == SigInfoLayout::X86_32) {
      std::array<std::byte, sizeof(siginfo_t)> GuestInfo32 {};
      FEX::HLE::Wasm::ConvertHostSigInfoToCompat32(HostInfo, GuestInfo32.data());
      if (!CopyToGuest(GuestInfo, GuestInfo32.data(), GuestInfo32.size())) {
        return ErrorResult(EFAULT);
      }
    } else if (!CopyToGuest(GuestInfo, &HostInfo, sizeof(HostInfo))) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSigTimedWait64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSet,
                                                                      uint64_t GuestInfo, uint64_t GuestTimeout, uint64_t SigSetSize) {
  return RunSignalTimedWait(Frame, GuestSet, GuestInfo, GuestTimeout, SigSetSize, TimeoutLayout::Time64, SigInfoLayout::X86_64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSigTimedWait32(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSet,
                                                                      uint64_t GuestInfo, uint64_t GuestTimeout, uint64_t SigSetSize) {
  return RunSignalTimedWait(Frame, GuestSet, GuestInfo, GuestTimeout, SigSetSize, TimeoutLayout::Time32, SigInfoLayout::X86_32);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSigTimedWaitTime64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSet,
                                                                          uint64_t GuestInfo, uint64_t GuestTimeout, uint64_t SigSetSize) {
  return RunSignalTimedWait(Frame, GuestSet, GuestInfo, GuestTimeout, SigSetSize, TimeoutLayout::Time64, SigInfoLayout::X86_32);
}
