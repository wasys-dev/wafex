// SPDX-License-Identifier: MIT
#pragma once

namespace Wafex {

struct ZygoteInProcExitState final {
  bool Active = false;
  bool Requested = false;
  int ExitCode = 0;
};

inline ZygoteInProcExitState& GetZygoteInProcExitState() noexcept {
  thread_local ZygoteInProcExitState State {};
  return State;
}

// Cooperative in-process zygote exit state (thread-local). Only active while
// GuestZygoteServer::AcceptAndHandleOneInProcess() executes Handler.
// Avoids sigsetjmp/siglongjmp so all C++ destructors and RAII guards run normally.
inline void BeginZygoteInProcessExitScope() noexcept {
  auto& State = GetZygoteInProcExitState();
  State.Active = true;
  State.Requested = false;
  State.ExitCode = 0;
}

inline void EndZygoteInProcessExitScope() noexcept {
  auto& State = GetZygoteInProcExitState();
  State.Active = false;
  State.Requested = false;
  State.ExitCode = 0;
}

inline bool TryExitZygoteInProcess(int ExitCode) noexcept {
  auto& State = GetZygoteInProcExitState();
  if (!State.Active) {
    return false;
  }
  State.ExitCode = ExitCode & 0xFF;
  State.Requested = true;
  return true;
}

inline bool IsZygoteInProcessExitRequested() noexcept {
  const auto& State = GetZygoteInProcExitState();
  return State.Active && State.Requested;
}

inline bool ConsumeZygoteInProcessExit(int& OutExitCode) noexcept {
  auto& State = GetZygoteInProcExitState();
  if (!State.Requested) {
    return false;
  }
  OutExitCode = State.ExitCode & 0xFF;
  State.Requested = false;
  return true;
}

} // namespace Wafex
