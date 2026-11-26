// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <bitset>
#include <signal.h>

namespace FEX::HLE {
class BorrowedExecSignals {
public:
  BorrowedExecSignals() = default;
  BorrowedExecSignals(const BorrowedExecSignals&) = delete;
  BorrowedExecSignals& operator=(const BorrowedExecSignals&) = delete;

  // Use only in the borrow child, with signals blocked and an independent
  // sighand. An error leaves any completed replacements available to Restore.
  int ClearCaught() noexcept;

  // Re-block signals before explicit rollback. Attempt every saved action
  // even if one fails. Both methods return zero or a positive errno.
  int Restore() noexcept;

private:
  std::array<struct sigaction, NSIG> Saved {};
  std::bitset<NSIG> Changed {};
};
} // namespace FEX::HLE
