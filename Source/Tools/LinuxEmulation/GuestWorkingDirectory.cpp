// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestWorkingDirectory.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <limits.h>
#include <sys/syscall.h>
#include <unistd.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm cwd helpers require 64-bit pointers");
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t), "x86-64 getcwd size argument must be 64 bits");
static_assert(PATH_MAX == 4096, "Linux x86-64 getcwd uses a PATH_MAX-sized kernel buffer");

namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestChdir(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::array<char, PATH_MAX> HostPath {};
  const int PathError = FEX::HLE::WafexCopyGuestPath(Frame, GuestPath, HostPath.data(), HostPath.size());
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  errno = 0;
  if (::chdir(HostPath.data()) == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetcwd(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestBuffer, std::uint64_t Size) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Linux's getcwd syscall uses an internal PATH_MAX buffer and returns the
  // number of copied bytes, including NUL. Calling it directly preserves the
  // raw ABI's ERANGE ordering and any "(unreachable)" prefix; libc getcwd
  // would instead return a pointer and may rewrite that path.
  std::array<char, PATH_MAX> HostPath {};
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_getcwd, reinterpret_cast<long>(HostPath.data()), static_cast<unsigned long>(Size));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  if (Result <= 0 || static_cast<unsigned long>(Result) > HostPath.size()) {
    return ErrorResult(EIO);
  }

  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  const std::size_t CopySize = static_cast<std::size_t>(Result);
  if (GuestBuffer == 0 || GuestBuffer > MaxAddress || CopySize > MaxAddress - GuestBuffer) {
    return ErrorResult(EFAULT);
  }
  const int CopyError =
    Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer)), HostPath.data(), CopySize);
  if (CopyError != 0) {
    return ErrorResult(CopyError);
  }
  return static_cast<std::uint64_t>(Result);
}
