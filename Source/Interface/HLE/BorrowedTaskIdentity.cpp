// SPDX-License-Identifier: MIT
#include "FEXWasm/BorrowedTaskIdentity.h"

#include "FEXWasm/HostSyscall.h"
#include "LinuxSyscalls/x64/SyscallsEnum.h"

#include <cerrno>
#include <sys/syscall.h>

namespace FEX::HLE {

std::optional<std::uint64_t> TryBorrowedTaskIdentitySyscall(std::uint64_t Number, std::uint64_t Arg0, std::uint64_t Arg1,
                                                          std::uint64_t Arg2) noexcept {
  using FEXWasm::HostSyscall;

  long Result;
  switch (Number) {
  case x64::SYSCALL_x64_getuid: Result = HostSyscall(SYS_getuid); break;
  case x64::SYSCALL_x64_getgid: Result = HostSyscall(SYS_getgid); break;
  case x64::SYSCALL_x64_geteuid: Result = HostSyscall(SYS_geteuid); break;
  case x64::SYSCALL_x64_getegid: Result = HostSyscall(SYS_getegid); break;
  case x64::SYSCALL_x64_setresuid:
  case x64::SYSCALL_x64_setresgid:
    // Bypass libc's process-wide setxid protocol. Linux consumes the low
    // unsigned 32 bits for each ID, including the unchanged-ID sentinel.
    Result = HostSyscall(Number == x64::SYSCALL_x64_setresuid ? SYS_setresuid : SYS_setresgid, static_cast<std::uint32_t>(Arg0),
                         static_cast<std::uint32_t>(Arg1), static_cast<std::uint32_t>(Arg2));
    break;
  case x64::SYSCALL_x64_setpgid:
    Result = HostSyscall(SYS_setpgid, static_cast<std::int32_t>(Arg0), static_cast<std::int32_t>(Arg1));
    break;
  case x64::SYSCALL_x64_close:
    // The borrowed child has its own descriptor table. The FEX file manager
    // is still shared with the parent.
    Result = HostSyscall(SYS_close, static_cast<std::int32_t>(Arg0));
    break;
  case x64::SYSCALL_x64_close_range:
    Result = HostSyscall(SYS_close_range, static_cast<std::uint32_t>(Arg0), static_cast<std::uint32_t>(Arg1),
                         static_cast<std::uint32_t>(Arg2));
    break;
  case x64::SYSCALL_x64_dup:
    Result = HostSyscall(SYS_dup, static_cast<std::int32_t>(Arg0));
    break;
  case x64::SYSCALL_x64_dup2:
    Result = ::dup2(static_cast<std::int32_t>(Arg0), static_cast<std::int32_t>(Arg1));
    break;
  case x64::SYSCALL_x64_dup3:
    Result = HostSyscall(SYS_dup3, static_cast<std::int32_t>(Arg0), static_cast<std::int32_t>(Arg1), static_cast<std::int32_t>(Arg2));
    break;
  default: return std::nullopt;
  }
  return static_cast<std::uint64_t>(Result == -1 ? -errno : Result);
}

} // namespace FEX::HLE
