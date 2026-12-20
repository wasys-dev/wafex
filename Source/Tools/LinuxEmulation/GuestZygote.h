// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Wafex {

inline constexpr uint32_t kWafexZygoteMagic = 0x57465A47u; // "WFZG"
inline constexpr uint32_t kWafexZygoteVersion = 1u;
inline constexpr uint32_t kWafexZygoteMaxPayloadBytes = 256u * 1024u;
inline constexpr uint32_t kWafexZygoteMaxFds = 16u;
inline constexpr uint32_t kWafexZygoteMaxArgs = 4096u;

struct ZygoteRequestHeader final {
  uint32_t Magic = kWafexZygoteMagic;
  uint32_t Version = kWafexZygoteVersion;
  uint32_t Argc = 0;
  uint32_t EnvpCount = 0;
  uint32_t CwdLen = 0;
  uint32_t FdCount = 0;
  uint32_t PayloadBytes = 0;
  uint32_t Reserved = 0;
};
static_assert(sizeof(ZygoteRequestHeader) == 32);

struct ZygoteResponse final {
  int32_t Status = 0;   // 0 on success, negative errno on protocol/fork failure.
  int32_t ExitCode = 0; // Guest exit status (or 128 + signal).
  int32_t ChildPid = 0;
  uint32_t Reserved = 0;
};
static_assert(sizeof(ZygoteResponse) == 16);

struct ZygoteExecRequest final {
  std::string Cwd;
  std::vector<std::string> Argv;
  std::vector<std::string> Envp;
  std::vector<int> Fds;
};

using ZygoteExecHandler = std::function<int(const ZygoteExecRequest&)>;

bool ValidateZygoteRequestHeader(const ZygoteRequestHeader& Header) noexcept;

/**
 * @brief Resident pre-instantiated FEX zygote server listening on an AF_UNIX socket.
 *
 * Each accepted request forks a fresh child that inherits the already-instantiated
 * FEX.wasm runtime and warm GuestPreIRCache / PersistentBlockCache, then invokes the
 * supplied exec handler (which calls ResetWasmGeneratedCodeAfterFork() and executes
 * the guest ELF). On protocol or socket errors, callers fall back to cold execve.
 */
class GuestZygoteServer final {
public:
  GuestZygoteServer() = default;
  ~GuestZygoteServer();
  GuestZygoteServer(const GuestZygoteServer&) = delete;
  GuestZygoteServer& operator=(const GuestZygoteServer&) = delete;

  bool Start(const std::string& SocketPath) noexcept;
  void RequestStop() noexcept { StopRequested.store(true, std::memory_order_release); }
  void Stop() noexcept;
  int ListenFd() const noexcept { return SocketFd; }
  const std::string& Path() const noexcept { return BoundPath; }

  // Accepts a single client request, forks, runs Handler in the child, waits, and replies.
  // Returns false on accept/protocol error or if stopped.
  bool AcceptAndHandleOne(const ZygoteExecHandler& Handler) noexcept;

  // Serves requests continuously until RequestStop()/Stop() is called.
  // Transient client/protocol errors are logged via negative ZygoteResponse::Status
  // and do not tear down the resident zygote server.
  void Run(const ZygoteExecHandler& Handler) noexcept;

  // Zero-fork serial in-process reuse mode (WAFEX_ZYGOTE_INPROC=1):
  // saves/restores server stdio (0..2) and cwd, executes Handler inside a
  // sigsetjmp exit guard (so single-threaded SYS_exit_group unwinds cleanly
  // via TryExitZygoteInProcess), closes leaked non-protected FDs >= 3, and
  // replies with ChildPid = getpid(). Eliminates host fork()/clone() overhead.
  bool AcceptAndHandleOneInProcess(const ZygoteExecHandler& Handler,
                                   const std::vector<int>& ExtraProtectedFDs = {}) noexcept;
  void RunInProcess(const ZygoteExecHandler& Handler,
                    const std::vector<int>& ExtraProtectedFDs = {}) noexcept;

private:
  int SocketFd = -1;
  std::atomic<bool> StopRequested {false};
  std::string BoundPath;
};

// Cooperative in-process zygote exit state (thread-local). Only active while
// GuestZygoteServer::AcceptAndHandleOneInProcess() executes Handler.
// Avoids sigsetjmp/siglongjmp so all C++ destructors and RAII guards run normally.
void BeginZygoteInProcessExitScope() noexcept;
void EndZygoteInProcessExitScope() noexcept;
bool TryExitZygoteInProcess(int ExitCode) noexcept;
bool IsZygoteInProcessExitRequested() noexcept;
bool ConsumeZygoteInProcessExit(int& OutExitCode) noexcept;

// Sends an exec request over an AF_UNIX zygote socket. Returns false if the zygote is
// unavailable or the RPC fails so the caller can fall back to standard cold execve.
bool RequestZygoteExec(const std::string& SocketPath,
                       const ZygoteExecRequest& Request,
                       ZygoteResponse& OutResponse) noexcept;

// Early main() hook for FEX clients: when WAFEX_ZYGOTE_SOCKET is set and
// WAFEX_ZYGOTE_ROLE is not "server", forwards argv[1..argc-1] (plus envp, cwd,
// and fds 0/1/2) to the resident zygote and returns its exit code. Returns
// std::nullopt on unset env, server role, or RPC failure so main() falls back
// transparently to standard cold startup.
std::optional<int> TryRunViaZygoteFromEnv(int Argc, char* const* Argv, char* const* Envp) noexcept;

} // namespace Wafex
