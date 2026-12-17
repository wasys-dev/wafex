// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/BorrowedExecSignals.h"

#include "Tools/LinuxEmulation/BorrowedSignalAction.h"

#include <errno.h>

namespace FEX::HLE {
namespace {
bool IsVisibleAndCatchable(int Signal) noexcept {
  // musl reserves 32 (timer), 33 (cancellation) and 34 (synchronization).
  return Signal != SIGKILL && Signal != SIGSTOP && (Signal < 32 || Signal > 34);
}
} // namespace

int BorrowedExecSignals::ApplyForExec(const BorrowedSignalActions& Actions) noexcept {
  struct sigaction Desired {};
  sigemptyset(&Desired.sa_mask);

  for (int Signal = 1; Signal < NSIG; ++Signal) {
    if (!IsVisibleAndCatchable(Signal)) {
      continue;
    }
    struct sigaction Old {};
    errno = 0;
    if (sigaction(Signal, nullptr, &Old) != 0) {
      const int Error = errno;
      return Error != 0 ? Error : EIO;
    }
    Desired.sa_handler = Actions.IsIgnored(Signal) ? SIG_IGN : SIG_DFL;
    if (Old.sa_handler == Desired.sa_handler) {
      continue;
    }
    errno = 0;
    if (sigaction(Signal, &Desired, nullptr) != 0) {
      const int Error = errno;
      return Error != 0 ? Error : EIO;
    }
    Saved[Signal] = Old;
    Changed[Signal] = true;
  }
  return 0;
}

int BorrowedExecSignals::Restore() noexcept {
  int Error = 0;
  for (int Signal = 1; Signal < NSIG; ++Signal) {
    if (!Changed[Signal]) {
      continue;
    }
    errno = 0;
    if (sigaction(Signal, &Saved[Signal], nullptr) == 0) {
      Changed[Signal] = false;
    } else if (Error == 0) {
      const int HostError = errno;
      Error = HostError != 0 ? HostError : EIO;
    }
  }
  return Error;
}
} // namespace FEX::HLE
