// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestSignalWait.h"

#include "ArchHelpers/UContext.h"
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestSignalInfo32.h"
#include "FEXWasm/HostSyscall.h"
#include "FEXWasm/UserMemory.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void FEXWasmFlushDeferredHostSignalMask();
}
#endif

namespace {
void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::FEXWasmFlushDeferredHostSignalMask();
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
  if (FEXWasmCopyFromUser(&SignalSet, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestSet)), sizeof(SignalSet)) != 0) {
    return ErrorResult(EFAULT);
  }

  X86Timespec64 Timeout {};
  const X86Timespec64* TimeoutPointer {};
  if (GuestTimeout != 0) {
    if (TimeoutFormat == TimeoutLayout::Time32) {
      X86Timespec32 Timeout32 {};
      if (FEXWasmCopyFromUser(&Timeout32, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)), sizeof(Timeout32)) != 0) {
        return ErrorResult(EFAULT);
      }
      Timeout.Seconds = Timeout32.Seconds;
      Timeout.Nanoseconds = Timeout32.Nanoseconds;
    } else {
      if (FEXWasmCopyFromUser(&Timeout, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestTimeout)), sizeof(Timeout)) != 0) {
        return ErrorResult(EFAULT);
      }
    }
    TimeoutPointer = &Timeout;
  }

  siginfo_t HostInfo {};
  FlushDeferredHostSignalMask();
  const long Result = FEXWasm::HostSyscall(SYS_rt_sigtimedwait, static_cast<long>(reinterpret_cast<uintptr_t>(&SignalSet)),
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
      if (FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestInfo)), GuestInfo32.data(), GuestInfo32.size()) != 0) {
        return ErrorResult(EFAULT);
      }
    } else if (FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestInfo)), &HostInfo, sizeof(HostInfo)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSigTimedWait64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSet,
                                                                      uint64_t GuestInfo, uint64_t GuestTimeout, uint64_t SigSetSize) {
  return RunSignalTimedWait(Frame, GuestSet, GuestInfo, GuestTimeout, SigSetSize, TimeoutLayout::Time64, SigInfoLayout::X86_64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSigTimedWait32(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSet,
                                                                      uint64_t GuestInfo, uint64_t GuestTimeout, uint64_t SigSetSize) {
  return RunSignalTimedWait(Frame, GuestSet, GuestInfo, GuestTimeout, SigSetSize, TimeoutLayout::Time32, SigInfoLayout::X86_32);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSigTimedWaitTime64(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestSet,
                                                                          uint64_t GuestInfo, uint64_t GuestTimeout, uint64_t SigSetSize) {
  return RunSignalTimedWait(Frame, GuestSet, GuestInfo, GuestTimeout, SigSetSize, TimeoutLayout::Time64, SigInfoLayout::X86_32);
}
