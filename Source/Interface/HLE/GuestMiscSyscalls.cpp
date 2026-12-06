// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestMiscSyscalls.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/HostSyscall.h"

#include <cerrno>
#include <cstdint>
#include <sys/mman.h>
#include <sys/syscall.h>

namespace {
constexpr std::uint32_t ValidPkeyAccessRightsMask = 0x3U; // PKEY_DISABLE_ACCESS | PKEY_DISABLE_WRITE
constexpr std::int32_t ValidMlockallFlags = MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestRemapFilePages64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Size,
  std::int32_t Prot, std::uint64_t Pgoff, std::uint32_t Flags) {
  (void)Frame;
  (void)Addr;
  (void)Size;
  (void)Prot;
  (void)Pgoff;
  (void)Flags;
  return ErrorResult(ENOSYS);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPkeyAlloc64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Flags, std::uint32_t AccessRights) {
  (void)Frame;
  if (Flags != 0 || (AccessRights & ~ValidPkeyAccessRightsMask) != 0) {
    return ErrorResult(EINVAL);
  }
  return ErrorResult(ENOSYS);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPkeyFree64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pkey) {
  (void)Frame;
  (void)Pkey;
  return ErrorResult(EINVAL);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMembarrier64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Cmd, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Flags != 0) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
#if defined(SYS_membarrier)
  errno = 0;
  const long Result = FEXWasm::HostSyscall(SYS_membarrier, static_cast<long>(Cmd), static_cast<long>(Flags), 0L);
  if (Result < 0) {
    return ErrorResult(errno != 0 ? errno : EINVAL);
  }
  return static_cast<std::uint64_t>(Result);
#else
  (void)Cmd;
  return ErrorResult(ENOSYS);
#endif
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMlockall64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Flags) {
  (void)Frame;
  if (Flags == 0 || (Flags & ~ValidMlockallFlags) != 0 ||
      (Flags & (MCL_CURRENT | MCL_FUTURE)) == 0) {
    return ErrorResult(EINVAL);
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMunlockall64(
  FEXCore::Core::CpuStateFrame* Frame) {
  (void)Frame;
  return 0;
}
