// SPDX-License-Identifier: MIT
#include "LinuxSyscalls/SignalDelegator.h"

#if defined(ARCHITECTURE_wasm64)
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <sys/syscall.h>
#include <unistd.h>

#include <FEXCore/Utils/LogManager.h>

namespace FEX::HLE {
void SignalDelegator::ImportWasmIgnoredHostSignalActions() {
  static_assert(sizeof(long) == sizeof(void*), "Wasm signal action queries require the native word-sized syscall ABI");

  for (int Signal = 1; Signal <= static_cast<int>(MAX_SIGNALS); ++Signal) {
    if (Signal == SIGKILL || Signal == SIGSTOP) {
      continue;
    }

    kernel_sigaction InheritedAction {};
    errno = 0;
    const long Result = ::syscall(static_cast<long>(SYS_rt_sigaction), static_cast<long>(Signal), 0L,
                                  static_cast<long>(reinterpret_cast<std::uintptr_t>(&InheritedAction)),
                                  static_cast<long>(sizeof(std::uint64_t)), 0L, 0L);
    if (Result < 0) {
      const int Error = errno;
      // The host kernel may accept fewer signal numbers than this frontend.
      if (Error == EINVAL) {
        continue;
      }
      ERROR_AND_DIE_FMT("Failed to query inherited host disposition for signal {}: errno={} ({})", Signal, Error,
                        std::strerror(Error));
    }

    if (InheritedAction.handler == SIG_IGN) {
      HostHandlers[Signal].GuestAction.sigaction_handler.handler = SIG_IGN;
    }
  }
}

bool SignalDelegator::HandleSIGILL(FEX::HLE::ThreadStateObject* ThreadObject, int* SignalPtr, void* Info, void* UContext) {
  (void)ThreadObject;
  (void)SignalPtr;
  (void)Info;
  (void)UContext;

  // Wasm engine traps are not Linux SIGILL signals. Linux signals reach the
  // ordinary guest-delivery path; generated guest faults carry their own
  // SynchronousFaultData and do not need a native PC or ucontext.
  return false;
}

bool SignalDelegator::HandleFrontendSIGSEGV(FEX::HLE::ThreadStateObject* ThreadObject, int* SignalPtr, void* Info, void* UContext) {
  (void)ThreadObject;
  (void)SignalPtr;
  (void)Info;
  (void)UContext;

  // Checked Wasm user-memory operations report EFAULT before this native-PC
  // filter runs. No Wasm frontend fault repair consumes this signal here, so
  // return false and let ordinary Linux guest-signal delivery handle it.
  return false;
}
} // namespace FEX::HLE
#endif
