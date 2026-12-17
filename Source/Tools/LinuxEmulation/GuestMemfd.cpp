// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMemfd.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <linux/limits.h>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr std::size_t MemfdPrefixLength = sizeof("memfd:") - 1;
constexpr std::size_t MemfdNameMaxLength = NAME_MAX - MemfdPrefixLength;
constexpr std::size_t MemfdNameCopyLength = MemfdNameMaxLength + 1;

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm64 memfd_create requires 64-bit pointers");
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t), "Linux64 syscall words must be 64 bits");
static_assert(NAME_MAX == 255, "Linux memfd_create name limit follows NAME_MAX");

#if !defined(SYS_memfd_create)
#error "Wasm64 memfd_create compatibility requires the Linux memfd_create syscall"
#endif

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

enum class NameCopyResult {
  Complete,
  Fault,
  TooLong,
};

NameCopyResult CopyName(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName, char (&HostName)[MemfdNameCopyLength]) noexcept {
  if (GuestName == 0) {
    return NameCopyResult::Fault;
  }
  for (std::size_t Offset = 0; Offset < MemfdNameCopyLength; ++Offset) {
    if (Offset > std::numeric_limits<std::uint64_t>::max() - GuestName) {
      return NameCopyResult::Fault;
    }

    char Value {};
    const std::uint64_t CurrentAddress = GuestName + static_cast<std::uint64_t>(Offset);
    const int CopyError = Wasm64CopyFromUser(&Value, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(CurrentAddress)), sizeof(Value));
    if (CopyError != 0) {
      return NameCopyResult::Fault;
    }

    HostName[Offset] = Value;
    if (Value == '\0') {
      return NameCopyResult::Complete;
    }
  }

  // The kernel copies NAME_MAX - strlen("memfd:") + 1 bytes and returns
  // -EINVAL when no terminator appears. Pass those same nonzero bytes to let
  // the kernel retain flags-before-name validation and produce that error.
  return NameCopyResult::TooLong;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestMemfdCreate64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  char HostName[MemfdNameCopyLength] {};
  const NameCopyResult CopyResult = CopyName(Frame, GuestName, HostName);
  const char* HostNamePointer = HostName;
  if (CopyResult == NameCopyResult::Fault) {
    // The kernel validates flags before copying the name. Keep that ordering
    // even when copying from guest memory failed.
    HostNamePointer = reinterpret_cast<const char*>(std::numeric_limits<std::uintptr_t>::max());
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_memfd_create, static_cast<long>(reinterpret_cast<std::uintptr_t>(HostNamePointer)),
                                          static_cast<long>(Flags));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}
