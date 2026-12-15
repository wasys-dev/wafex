// SPDX-License-Identifier: MIT
#pragma once

#include <memory>

namespace FEX::HLE {

// Parent-owned deferred exec bytes. Capture before leaving the borrowed child
// callback; retain the owner through Execute and its failure handling.
class BorrowedExec {
public:
  BorrowedExec() noexcept;
  ~BorrowedExec();
  BorrowedExec(const BorrowedExec&) = delete;
  BorrowedExec& operator=(const BorrowedExec&) = delete;

  // Zero or a positive errno. Failure leaves the existing state unchanged.
  // The inherited descriptor belongs to the child's separate fd table.
  int Capture(const char* Path, char* const* Argv, char* const* Envp, int InheritedChildFD) noexcept;
  bool Ready() const noexcept;
  // Linux raw result; a successful exec normally does not return.
  long Execute() const noexcept;
  void ResetAfterFailedExec() noexcept;

private:
  struct State;
  std::unique_ptr<State> Pending;
};

} // namespace FEX::HLE
