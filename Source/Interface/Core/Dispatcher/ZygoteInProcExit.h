// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace Wafex {

struct ZygoteExecCodeIdentity final {
  bool Valid = false;
  uint64_t Dev = 0;
  uint64_t Ino = 0;
  int64_t Size = 0;
  int64_t MTimeSec = 0;
  int64_t MTimeNSec = 0;
  int64_t CTimeSec = 0;
  int64_t CTimeNSec = 0;
  uint64_t EntryRIP = 0;
  uint64_t CodeWriteGen = 0;
  bool Is64Bit = false;
};

inline bool ShouldPreserveZygoteCodeCache(bool AllowRetention,
                                          const ZygoteExecCodeIdentity& Prev,
                                          const ZygoteExecCodeIdentity& Next,
                                          uint64_t CurrentCodeWriteGen) noexcept {
  return AllowRetention && Prev.Valid && Next.Valid &&
         Prev.Dev == Next.Dev &&
         Prev.Ino == Next.Ino &&
         Prev.Size == Next.Size &&
         Prev.MTimeSec == Next.MTimeSec &&
         Prev.MTimeNSec == Next.MTimeNSec &&
         Prev.CTimeSec == Next.CTimeSec &&
         Prev.CTimeNSec == Next.CTimeNSec &&
         Prev.EntryRIP == Next.EntryRIP &&
         Prev.Is64Bit == Next.Is64Bit &&
         Prev.CodeWriteGen == CurrentCodeWriteGen;
}

struct ZygoteInProcExitState final {
  bool Active = false;
  bool Requested = false;
  bool SuppressMapInvalidate = false;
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
  State.SuppressMapInvalidate = false;
  State.ExitCode = 0;
  for (int& Fd : State.ProtectedFds) {
    Fd = -1;
  }
}

inline void EndZygoteInProcessExitScope() noexcept {
  auto& State = GetZygoteInProcExitState();
  State.Active = false;
  State.Requested = false;
  State.SuppressMapInvalidate = false;
  State.ExitCode = 0;
  for (int& Fd : State.ProtectedFds) {
    Fd = -1;
  }
}

inline void SetZygoteSuppressMapInvalidate(bool Suppress) noexcept {
  GetZygoteInProcExitState().SuppressMapInvalidate = Suppress;
}

inline bool ShouldZygoteSuppressMapInvalidate() noexcept {
  const auto& State = GetZygoteInProcExitState();
  return State.Active && State.SuppressMapInvalidate;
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

inline bool IsZygoteInProcessActive() noexcept {
  return GetZygoteInProcExitState().Active;
}

inline bool IsZygoteInProcessExitRequested() noexcept {
  const auto& State = GetZygoteInProcExitState();
  return State.Active && State.Requested;
}

inline bool ConsumeZygoteInProcessExit(int& OutExitCode) noexcept {
  auto& State = GetZygoteInProcExitState();
  if (!State.Active || !State.Requested) {
    return false;
  }
  OutExitCode = State.ExitCode & 0xFF;
  State.Requested = false;
  return true;
}

} // namespace Wafex
