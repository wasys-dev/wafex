// SPDX-License-Identifier: MIT
#pragma once

namespace Wafex {

struct ZygoteInProcExitState final {
  bool Active = false;
  bool Requested = false;
  int ExitCode = 0;
  int ProtectedFds[5] {-1, -1, -1, -1, -1};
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
  for (int& Fd : State.ProtectedFds) {
    Fd = -1;
  }
}

inline void SetZygoteInProcessProtectedFds(int SocketFd, int ClientFd,
                                           int Saved0, int Saved1, int Saved2) noexcept {
  auto& State = GetZygoteInProcExitState();
  State.ProtectedFds[0] = SocketFd;
  State.ProtectedFds[1] = ClientFd;
  State.ProtectedFds[2] = Saved0;
  State.ProtectedFds[3] = Saved1;
  State.ProtectedFds[4] = Saved2;
}

inline const int* GetZygoteInProcessProtectedFds() noexcept {
  return GetZygoteInProcExitState().ProtectedFds;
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
