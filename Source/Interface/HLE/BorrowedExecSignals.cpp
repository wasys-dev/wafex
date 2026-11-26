// SPDX-License-Identifier: MIT
#include "FEXWasm/BorrowedExecSignals.h"

#include <errno.h>

namespace FEX::HLE {
namespace {
bool IsVisibleAndCatchable(int Signal) noexcept {
  // musl reserves 32 (timer), 33 (cancellation) and 34 (synchronization).
  return Signal != SIGKILL && Signal != SIGSTOP && (Signal < 32 || Signal > 34);
}
} // namespace

int BorrowedExecSignals::ClearCaught() noexcept {
  struct sigaction Default {};
  Default.sa_handler = SIG_DFL;
  sigemptyset(&Default.sa_mask);

  for (int Signal = 1; Signal < NSIG; ++Signal) {
    if (!IsVisibleAndCatchable(Signal)) {
      continue;
    }
    struct sigaction Old {};
    if (sigaction(Signal, nullptr, &Old) != 0) {
      return errno;
    }
    if (Old.sa_handler == SIG_DFL || Old.sa_handler == SIG_IGN) {
      continue;
    }
    if (sigaction(Signal, &Default, nullptr) != 0) {
      return errno;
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
    if (sigaction(Signal, &Saved[Signal], nullptr) == 0) {
      Changed[Signal] = false;
    } else if (Error == 0) {
      Error = errno;
    }
  }
  return Error;
}
} // namespace FEX::HLE
