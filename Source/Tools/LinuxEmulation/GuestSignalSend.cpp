// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSignalSend.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestSignalInfo32.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#if defined(ARCHITECTURE_wasm64)
#include "Tools/LinuxEmulation/WasmThreadPool.h"
#endif

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// x86-64 siginfo is a 12-byte header, 4 bytes of padding, and a 112-byte
// aligned union. Keep the guest wire data opaque so pointer-like si_value
// payloads are copied as integers rather than translated into host pointers.
struct alignas(8) X86SigInfoWire {
  int32_t Signo;
  int32_t Error;
  int32_t Code;
  alignas(8) std::array<std::byte, 112> Fields {};
};

// The i386 compat_siginfo ABI has the same 128-byte total size, but its
// 116-byte union begins immediately after the 12-byte header.
struct CompatSigInfo32Wire {
  int32_t Signo;
  int32_t Error;
  int32_t Code;
  std::array<uint32_t, 29> Fields {};
};

// x86 signal/sicode values are fixed by the guest ABI. Do not let an
// incomplete libc header silently change the compat union layout.
constexpr int32_t X86SigILL = 4;
constexpr int32_t X86SigTRAP = 5;
constexpr int32_t X86SigBUS = 7;
constexpr int32_t X86SigFPE = 8;
constexpr int32_t X86SigSEGV = 11;
constexpr int32_t X86SigCHLD = 17;
constexpr int32_t X86SigPOLL = 29;
constexpr int32_t X86SigSYS = 31;
constexpr int32_t X86BusMCErrAR = 4;
constexpr int32_t X86BusMCErrAO = 5;
constexpr int32_t X86SegvBndErr = 3;
constexpr int32_t X86SegvPkuErr = 4;
constexpr int32_t X86TrapPerf = 6;

#if defined(SIGILL)
static_assert(SIGILL == X86SigILL);
#endif
#if defined(SIGTRAP)
static_assert(SIGTRAP == X86SigTRAP);
#endif
#if defined(SIGBUS)
static_assert(SIGBUS == X86SigBUS);
#endif
#if defined(SIGFPE)
static_assert(SIGFPE == X86SigFPE);
#endif
#if defined(SIGSEGV)
static_assert(SIGSEGV == X86SigSEGV);
#endif
#if defined(SIGCHLD)
static_assert(SIGCHLD == X86SigCHLD);
#endif
#if defined(SIGPOLL)
static_assert(SIGPOLL == X86SigPOLL);
#endif
#if defined(SIGSYS)
static_assert(SIGSYS == X86SigSYS);
#endif
#if defined(BUS_MCEERR_AR)
static_assert(BUS_MCEERR_AR == X86BusMCErrAR);
#endif
#if defined(BUS_MCEERR_AO)
static_assert(BUS_MCEERR_AO == X86BusMCErrAO);
#endif
#if defined(SEGV_BNDERR)
static_assert(SEGV_BNDERR == X86SegvBndErr);
#endif
#if defined(SEGV_PKUERR)
static_assert(SEGV_PKUERR == X86SegvPkuErr);
#endif
#if defined(TRAP_PERF)
static_assert(TRAP_PERF == X86TrapPerf);
#endif

static_assert(sizeof(void*) == sizeof(uint64_t));
static_assert(sizeof(unsigned long) == sizeof(uint64_t));
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(X86SigInfoWire) == 128);
static_assert(alignof(X86SigInfoWire) == 8);
static_assert(offsetof(X86SigInfoWire, Signo) == 0);
static_assert(offsetof(X86SigInfoWire, Error) == 4);
static_assert(offsetof(X86SigInfoWire, Code) == 8);
static_assert(offsetof(X86SigInfoWire, Fields) == 16);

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

static_assert(sizeof(CompatSigInfo32Wire) == 128);
static_assert(alignof(CompatSigInfo32Wire) == alignof(uint32_t));
static_assert(offsetof(CompatSigInfo32Wire, Signo) == 0);
static_assert(offsetof(CompatSigInfo32Wire, Error) == 4);
static_assert(offsetof(CompatSigInfo32Wire, Code) == 8);
static_assert(offsetof(CompatSigInfo32Wire, Fields) == 12);

enum class CompatSigInfoLayout : uint8_t {
  Kill,
  Timer,
  Poll,
  Fault,
  FaultMCE,
  FaultBounds,
  FaultPKey,
  FaultPerf,
  Child,
  Realtime,
  Sys,
};

constexpr int32_t SigInfoMaxPositiveCode(int32_t Signal) noexcept {
  switch (Signal) {
  case X86SigILL: return 11;
  case X86SigFPE: return 15;
  case X86SigSEGV: return 10;
  case X86SigBUS: return 5;
  case X86SigTRAP: return 6;
  case X86SigCHLD: return 6;
  case X86SigPOLL: return 6;
  case X86SigSYS: return 2;
  default: return 0;
  }
}

CompatSigInfoLayout GetCompatSigInfoLayout(int32_t Signal, int32_t Code) noexcept {
  if (Code > SI_USER && Code < SI_KERNEL) {
    if (Code <= SigInfoMaxPositiveCode(Signal)) {
      if (Signal == X86SigBUS && Code >= X86BusMCErrAR && Code <= X86BusMCErrAO) {
        return CompatSigInfoLayout::FaultMCE;
      }
      if (Signal == X86SigSEGV && Code == X86SegvBndErr) {
        return CompatSigInfoLayout::FaultBounds;
      }
      if (Signal == X86SigSEGV && Code == X86SegvPkuErr) {
        return CompatSigInfoLayout::FaultPKey;
      }
      if (Signal == X86SigTRAP && Code == X86TrapPerf) {
        return CompatSigInfoLayout::FaultPerf;
      }
      switch (Signal) {
      case X86SigILL:
      case X86SigFPE:
      case X86SigSEGV:
      case X86SigBUS:
      case X86SigTRAP: return CompatSigInfoLayout::Fault;
      case X86SigCHLD: return CompatSigInfoLayout::Child;
      case X86SigPOLL: return CompatSigInfoLayout::Poll;
      case X86SigSYS: return CompatSigInfoLayout::Sys;
      default: break;
      }
    }

    // The pinned kernel uses SIL_POLL for unrecognized positive codes in the
    // generic poll-code range, even when the signal has no private code table.
    if (Code <= 6) {
      return CompatSigInfoLayout::Poll;
    }
    return CompatSigInfoLayout::Kill;
  }

  if (Code == SI_TIMER) {
    return CompatSigInfoLayout::Timer;
  }
  if (Code == SI_SIGIO) {
    return CompatSigInfoLayout::Poll;
  }
  if (Code < 0) {
    // The kernel's compat siginfo_layout classifies SI_QUEUE and the other
    // negative realtime codes by code before considering the signal number.
    return CompatSigInfoLayout::Realtime;
  }
  return CompatSigInfoLayout::Kill;
}

int32_t SignedField(const CompatSigInfo32Wire& Info, std::size_t Index) noexcept {
  return std::bit_cast<int32_t>(Info.Fields[Index]);
}

void* GuestPointerField(const CompatSigInfo32Wire& Info, std::size_t Index) noexcept {
  // Pointer-valued compat fields are payloads, not host pointers. Zero-extend
  // the 32-bit guest value without looking it up in guest memory.
  return reinterpret_cast<void*>(static_cast<uintptr_t>(Info.Fields[Index]));
}

template<typename T>
void StoreHostSigInfoField(siginfo_t& Info, std::size_t Offset, const T& Value) noexcept {
  std::memcpy(reinterpret_cast<std::byte*>(&Info) + Offset, &Value, sizeof(Value));
}

void ConvertCompatSigInfo32(const CompatSigInfo32Wire& Guest, int32_t Signal, siginfo_t& Host) noexcept {
  Host = {};
  // compat __copy_siginfo_from_user32(sig, ...) replaces user si_signo with
  // the syscall argument before choosing a union layout.
  Host.si_signo = Signal;
  Host.si_errno = Guest.Error;
  Host.si_code = Guest.Code;

  switch (GetCompatSigInfoLayout(Signal, Guest.Code)) {
  case CompatSigInfoLayout::Kill:
    Host.si_pid = SignedField(Guest, 0);
    Host.si_uid = static_cast<uid_t>(Guest.Fields[1]);
    break;
  case CompatSigInfoLayout::Timer:
    Host.si_timerid = SignedField(Guest, 0);
    Host.si_overrun = SignedField(Guest, 1);
    Host.si_value.sival_ptr = GuestPointerField(Guest, 2);
    break;
  case CompatSigInfoLayout::Poll:
    Host.si_band = static_cast<long>(SignedField(Guest, 0));
    Host.si_fd = SignedField(Guest, 1);
    break;
  case CompatSigInfoLayout::Fault:
    Host.si_addr = GuestPointerField(Guest, 0);
    break;
  case CompatSigInfoLayout::FaultMCE:
    Host.si_addr = GuestPointerField(Guest, 0);
    Host.si_addr_lsb = std::bit_cast<int16_t>(static_cast<uint16_t>(Guest.Fields[1]));
    break;
  case CompatSigInfoLayout::FaultBounds:
    Host.si_addr = GuestPointerField(Guest, 0);
    Host.si_lower = GuestPointerField(Guest, 2);
    Host.si_upper = GuestPointerField(Guest, 3);
    break;
  case CompatSigInfoLayout::FaultPKey:
    Host.si_addr = GuestPointerField(Guest, 0);
    Host.si_pkey = Guest.Fields[2];
    break;
  case CompatSigInfoLayout::FaultPerf:
    Host.si_addr = GuestPointerField(Guest, 0);
    // The target's siginfo_t omits Linux's TRAP_PERF extension names, but its
    // x86-64 wire offsets are covered by the adjacent size/offset assertions.
    // Build the same raw union layout without relying on libc extensions.
    {
      const uint64_t Data = Guest.Fields[1];
      StoreHostSigInfoField(Host, 24, Data);
      StoreHostSigInfoField(Host, 32, Guest.Fields[2]);
      StoreHostSigInfoField(Host, 36, Guest.Fields[3]);
    }
    break;
  case CompatSigInfoLayout::Child:
    Host.si_pid = SignedField(Guest, 0);
    Host.si_uid = static_cast<uid_t>(Guest.Fields[1]);
    Host.si_status = SignedField(Guest, 2);
    Host.si_utime = SignedField(Guest, 3);
    Host.si_stime = SignedField(Guest, 4);
    break;
  case CompatSigInfoLayout::Realtime:
    Host.si_pid = SignedField(Guest, 0);
    Host.si_uid = static_cast<uid_t>(Guest.Fields[1]);
    Host.si_value.sival_ptr = GuestPointerField(Guest, 2);
    break;
  case CompatSigInfoLayout::Sys:
    Host.si_call_addr = GuestPointerField(Guest, 0);
    Host.si_syscall = SignedField(Guest, 1);
    Host.si_arch = Guest.Fields[2];
    break;
  }
}

void ConvertHostSigInfo32(const siginfo_t& Host, CompatSigInfo32Wire& Guest) noexcept {
  Guest = {};
  Guest.Signo = Host.si_signo;
  Guest.Error = Host.si_errno;
  Guest.Code = Host.si_code;

  const auto StoreSigned = [&Guest](std::size_t Index, std::int64_t Value) {
    Guest.Fields[Index] = static_cast<uint32_t>(Value);
  };
  const auto StorePointer = [&Guest](std::size_t Index, const void* Value) {
    Guest.Fields[Index] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(Value));
  };

  switch (GetCompatSigInfoLayout(Host.si_signo, Host.si_code)) {
  case CompatSigInfoLayout::Kill:
    StoreSigned(0, Host.si_pid);
    Guest.Fields[1] = static_cast<uint32_t>(Host.si_uid);
    break;
  case CompatSigInfoLayout::Timer:
    StoreSigned(0, Host.si_timerid);
    StoreSigned(1, Host.si_overrun);
    Guest.Fields[2] = static_cast<uint32_t>(Host.si_value.sival_int);
    break;
  case CompatSigInfoLayout::Poll:
    StoreSigned(0, Host.si_band);
    StoreSigned(1, Host.si_fd);
    break;
  case CompatSigInfoLayout::Fault:
    StorePointer(0, Host.si_addr);
    break;
  case CompatSigInfoLayout::FaultMCE:
    StorePointer(0, Host.si_addr);
    Guest.Fields[1] = static_cast<uint16_t>(Host.si_addr_lsb);
    break;
  case CompatSigInfoLayout::FaultBounds:
    StorePointer(0, Host.si_addr);
    StorePointer(2, Host.si_lower);
    StorePointer(3, Host.si_upper);
    break;
  case CompatSigInfoLayout::FaultPKey:
    StorePointer(0, Host.si_addr);
    Guest.Fields[2] = static_cast<uint32_t>(Host.si_pkey);
    break;
  case CompatSigInfoLayout::FaultPerf:
    StorePointer(0, Host.si_addr);
    // Use the x86 compat offsets even when libc omits TRAP_PERF names.
    // compat_ulong_t truncates the perf data to 32 bits.
    {
      uint64_t PerfData {};
      uint32_t PerfType {};
      uint32_t PerfFlags {};
      const auto* HostBytes = reinterpret_cast<const std::byte*>(&Host);
      std::memcpy(&PerfData, HostBytes + 24, sizeof(PerfData));
      std::memcpy(&PerfType, HostBytes + 32, sizeof(PerfType));
      std::memcpy(&PerfFlags, HostBytes + 36, sizeof(PerfFlags));
      Guest.Fields[1] = static_cast<uint32_t>(PerfData);
      Guest.Fields[2] = PerfType;
      Guest.Fields[3] = PerfFlags;
    }
    break;
  case CompatSigInfoLayout::Child:
    StoreSigned(0, Host.si_pid);
    Guest.Fields[1] = static_cast<uint32_t>(Host.si_uid);
    StoreSigned(2, Host.si_status);
    StoreSigned(3, Host.si_utime);
    StoreSigned(4, Host.si_stime);
    break;
  case CompatSigInfoLayout::Realtime:
    StoreSigned(0, Host.si_pid);
    Guest.Fields[1] = static_cast<uint32_t>(Host.si_uid);
    Guest.Fields[2] = static_cast<uint32_t>(Host.si_value.sival_int);
    break;
  case CompatSigInfoLayout::Sys:
    StorePointer(0, Host.si_call_addr);
    StoreSigned(1, Host.si_syscall);
    Guest.Fields[2] = static_cast<uint32_t>(Host.si_arch);
    break;
  }
}

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

long SyscallWord(int32_t Value) noexcept {
  return static_cast<long>(Value);
}

bool ValidateGuestBuffer(uint64_t GuestAddress, size_t Size) noexcept {
  constexpr uint64_t MaxAddress = static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

bool IsGuestFaultTraceEnabled() noexcept {
  static const bool Enabled = []() noexcept {
    const char* Val = std::getenv("FEX_TRACE_GUEST_FAULTS");
    return Val != nullptr && Val[0] != '\0' && std::strcmp(Val, "0") != 0 &&
           std::strcmp(Val, "false") != 0 && std::strcmp(Val, "FALSE") != 0;
  }();
  return Enabled;
}

void TraceGuestSegvSend(const FEXCore::Core::CpuStateFrame* Frame, int32_t Signo, int32_t Code, uint64_t SiAddr,
                        long Target0, long Target1, bool HasTid) noexcept {
  if (__builtin_expect(Signo != X86SigSEGV || !IsGuestFaultTraceEnabled(), 1)) {
    return;
  }
  char Buf[512];
  const int Len = std::snprintf(
    Buf, sizeof(Buf),
    "[fex-sigsend] tid=%ld sig=%d async=1 si_code=%d si_addr=0x%llx target_pid=%ld target_tid=%ld rip=0x%llx rsp=0x%llx\n",
    static_cast<long>(::syscall(SYS_gettid)),
    Signo,
    Code,
    static_cast<unsigned long long>(SiAddr),
    Target0,
    HasTid ? Target1 : -1L,
    static_cast<unsigned long long>(Frame->State.rip),
    static_cast<unsigned long long>(Frame->State.gregs[FEXCore::X86State::REG_RSP]));
  if (Len > 0) {
    const size_t Clamped = static_cast<size_t>(Len > 511 ? 511 : Len);
    const auto Ignored = ::write(STDERR_FILENO, Buf, Clamped);
    (void)Ignored;
  }
}

void TraceGuestSegvSend(const FEXCore::Core::CpuStateFrame* Frame, const X86SigInfoWire& Info,
                        long Target0, long Target1, bool HasTid) noexcept {
  if (__builtin_expect(Info.Signo != X86SigSEGV || !IsGuestFaultTraceEnabled(), 1)) {
    return;
  }
  uint64_t SiAddr = 0;
  std::memcpy(&SiAddr, Info.Fields.data(), sizeof(SiAddr));
  TraceGuestSegvSend(Frame, Info.Signo, Info.Code, SiAddr, Target0, Target1, HasTid);
}

uint64_t CopyAndSend(FEXCore::Core::CpuStateFrame* Frame, long SyscallNumber, const long* Arguments,
                     size_t ArgumentCount, uint64_t GuestInfo) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86SigInfoWire Info {};
  if (!ValidateGuestBuffer(GuestInfo, sizeof(Info)) ||
      Wasm64CopyFromUser(&Info, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestInfo)), sizeof(Info)) != 0) {
    return ErrorResult(EFAULT);
  }

  TraceGuestSegvSend(Frame, Info, Arguments[0],
                     ArgumentCount == 3 ? Arguments[1] : -1L, ArgumentCount == 3);

  long Result {};
  const unsigned long InfoAddress = static_cast<unsigned long>(reinterpret_cast<uintptr_t>(&Info));
  errno = 0;
  switch (ArgumentCount) {
  case 2:
    Result = Wafex::HostSyscall(SyscallNumber, Arguments[0], Arguments[1], static_cast<long>(InfoAddress));
    break;
  case 3:
    Result = Wafex::HostSyscall(SyscallNumber, Arguments[0], Arguments[1], Arguments[2], static_cast<long>(InfoAddress));
    break;
  default:
    return ErrorResult(EINVAL);
  }

  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return static_cast<uint64_t>(Result);
}

uint64_t CopyAndSend32(FEXCore::Core::CpuStateFrame* Frame, long SyscallNumber, const long* Arguments,
                       size_t ArgumentCount, int32_t Signal, uint64_t GuestInfo) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  CompatSigInfo32Wire GuestInfo32 {};
  if (!ValidateGuestBuffer(GuestInfo, sizeof(GuestInfo32)) ||
      Wasm64CopyFromUser(&GuestInfo32, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestInfo)), sizeof(GuestInfo32)) != 0) {
    return ErrorResult(EFAULT);
  }

  siginfo_t HostInfo {};
  FEX::HLE::Wasm::ConvertCompatSigInfo32ToHost(&GuestInfo32, HostInfo, Signal);
  TraceGuestSegvSend(Frame, HostInfo.si_signo, HostInfo.si_code,
                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(HostInfo.si_addr)),
                     Arguments[0], ArgumentCount == 3 ? Arguments[1] : -1L, ArgumentCount == 3);
  const unsigned long InfoAddress = static_cast<unsigned long>(reinterpret_cast<uintptr_t>(&HostInfo));

  long Result {};
  errno = 0;
  switch (ArgumentCount) {
  case 2:
    Result = Wafex::HostSyscall(SyscallNumber, Arguments[0], Arguments[1], static_cast<long>(InfoAddress));
    break;
  case 3:
    Result = Wafex::HostSyscall(SyscallNumber, Arguments[0], Arguments[1], Arguments[2], static_cast<long>(InfoAddress));
    break;
  default:
    return ErrorResult(EINVAL);
  }

  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return static_cast<uint64_t>(Result);
}
} // namespace

namespace FEX::HLE::Wasm {
void ConvertCompatSigInfo32ToHost(const void* GuestWire, siginfo_t& HostInfo,
                                  std::optional<int32_t> SignoOverride) noexcept {
  CompatSigInfo32Wire GuestInfo {};
  std::memcpy(&GuestInfo, GuestWire, sizeof(GuestInfo));
  ConvertCompatSigInfo32(GuestInfo, SignoOverride.value_or(GuestInfo.Signo), HostInfo);
}

void ConvertHostSigInfoToCompat32(const siginfo_t& HostInfo, void* GuestWire) noexcept {
  CompatSigInfo32Wire GuestInfo {};
  ConvertHostSigInfo32(HostInfo, GuestInfo);
  std::memcpy(GuestWire, &GuestInfo, sizeof(GuestInfo));
}
} // namespace FEX::HLE::Wasm

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSigqueueinfo64(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                        int32_t Signal, uint64_t GuestInfo) {
  const long Arguments[] {SyscallWord(PID), SyscallWord(Signal)};
  return CopyAndSend(Frame, static_cast<long>(SYS_rt_sigqueueinfo), Arguments, std::size(Arguments), GuestInfo);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestTgsigqueueinfo64(FEXCore::Core::CpuStateFrame* Frame, int32_t TGID,
                                                                         int32_t TID, int32_t Signal, uint64_t GuestInfo) {
#if defined(ARCHITECTURE_wasm64)
  if (TGID == ::getpid() && WafexIsIdlePooledHostTID(TID)) {
    return ErrorResult(ESRCH);
  }
#endif
  const long Arguments[] {SyscallWord(TGID), SyscallWord(TID), SyscallWord(Signal)};
  return CopyAndSend(Frame, static_cast<long>(SYS_rt_tgsigqueueinfo), Arguments, std::size(Arguments), GuestInfo);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSigqueueinfo32(FEXCore::Core::CpuStateFrame* Frame, int32_t PID,
                                                                        int32_t Signal, uint64_t GuestInfo) {
  const long Arguments[] {SyscallWord(PID), SyscallWord(Signal)};
  return CopyAndSend32(Frame, static_cast<long>(SYS_rt_sigqueueinfo), Arguments, std::size(Arguments), Signal, GuestInfo);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestTgsigqueueinfo32(FEXCore::Core::CpuStateFrame* Frame, int32_t TGID,
                                                                         int32_t TID, int32_t Signal, uint64_t GuestInfo) {
#if defined(ARCHITECTURE_wasm64)
  if (TGID == ::getpid() && WafexIsIdlePooledHostTID(TID)) {
    return ErrorResult(ESRCH);
  }
#endif
  const long Arguments[] {SyscallWord(TGID), SyscallWord(TID), SyscallWord(Signal)};
  return CopyAndSend32(Frame, static_cast<long>(SYS_rt_tgsigqueueinfo), Arguments, std::size(Arguments), Signal, GuestInfo);
}
