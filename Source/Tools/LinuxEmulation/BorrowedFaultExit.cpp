// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/BorrowedFaultExit.h"

#include "Interface/Core/Runtime/HostSyscall.h"

#include <cstdint>
#include <cstdlib>
#include <signal.h>
#include <sys/syscall.h>

namespace FEX::HLE {

[[noreturn]] void TerminateWasmBorrowedFault(int Signal) noexcept {
  switch (Signal) {
  case SIGBUS:
  case SIGFPE:
  case SIGILL:
  case SIGSEGV:
  case SIGTRAP: break;
  default: std::_Exit(125);
  }

  struct sigaction Default {};
  Default.sa_handler = SIG_DFL;
  sigemptyset(&Default.sa_mask);
  if (sigaction(Signal, &Default, nullptr) != 0) {
    std::_Exit(125);
  }

  using Wafex::HostSyscall;
  const long PID = HostSyscall(SYS_getpid);
  const long TID = HostSyscall(SYS_gettid);
  if (PID <= 0 || TID <= 0 || HostSyscall(SYS_tgkill, PID, TID, Signal) != 0) {
    std::_Exit(125);
  }

  // Queue while blocked. Only the fault signal is unblocked, so its default
  // action is applied without re-enabling the child's other dispositions.
  const std::uint64_t Mask = std::uint64_t {1} << (Signal - 1);
  HostSyscall(SYS_rt_sigprocmask, SIG_UNBLOCK, reinterpret_cast<long>(&Mask), 0L, sizeof(Mask));
  std::_Exit(125);
}

} // namespace FEX::HLE
