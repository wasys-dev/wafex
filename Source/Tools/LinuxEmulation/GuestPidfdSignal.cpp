// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestPidfdSignal.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestSignalInfo32.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// Linux x86-64 siginfo is a 12-byte header, 4 bytes of padding, and a
// 112-byte aligned union. Keep si_value and other union payloads opaque: they
// are copied as guest bits, not interpreted as host pointers.
struct alignas(8) X86SigInfoWire {
  std::int32_t Signo;
  std::int32_t Error;
  std::int32_t Code;
  alignas(8) std::array<std::byte, 112> Fields {};
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t));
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

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long SyscallAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}
} // namespace

#if !defined(SYS_pidfd_send_signal)
#error "Wasm pidfd signaling requires the target Linux pidfd_send_signal syscall number"
#endif

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPidfdSendSignal64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::int32_t Signal, std::uint64_t GuestInfo, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86SigInfoWire Info {};
  const void* HostInfoPointer = nullptr;
  if (GuestInfo != 0) {
    if (ValidateGuestBuffer(GuestInfo, sizeof(Info)) &&
        Wasm64CopyFromUser(&Info, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestInfo)), sizeof(Info)) == 0) {
      HostInfoPointer = &Info;
    } else {
      // Let the kernel validate flags and pidfd before reporting a bad info
      // pointer, matching pidfd_send_signal's syscall validation order.
      HostInfoPointer = reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max());
    }
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_pidfd_send_signal, static_cast<long>(PidFD), static_cast<long>(Signal),
                                          SyscallAddress(HostInfoPointer), static_cast<long>(Flags));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPidfdSendSignal32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::int32_t Signal, std::uint64_t GuestInfo,
  std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::array<std::byte, 128> GuestInfo32 {};
  siginfo_t HostInfo {};
  const void* HostInfoPointer {};
  if (GuestInfo != 0) {
    if (ValidateGuestBuffer(GuestInfo, GuestInfo32.size()) &&
        Wasm64CopyFromUser(GuestInfo32.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestInfo)),
                            GuestInfo32.size()) == 0) {
      // pidfd_send_signal preserves the embedded signal number so the kernel
      // can reject a mismatch with its separate signal argument.
      FEX::HLE::Wasm::ConvertCompatSigInfo32ToHost(GuestInfo32.data(), HostInfo, std::nullopt);
      HostInfoPointer = &HostInfo;
    } else {
      // Keep kernel argument validation order: flags and pidfd are checked
      // before the kernel copies the siginfo pointer.
      HostInfoPointer = reinterpret_cast<const void*>(std::numeric_limits<std::uintptr_t>::max());
    }
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_pidfd_send_signal, static_cast<long>(PidFD), static_cast<long>(Signal),
                                          SyscallAddress(HostInfoPointer), static_cast<long>(Flags));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return static_cast<std::uint64_t>(Result);
}
