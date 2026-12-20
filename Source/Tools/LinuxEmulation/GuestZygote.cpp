// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestZygote.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <string_view>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

namespace Wafex {
namespace {

bool WriteAll(int Fd, const uint8_t* Data, size_t Size) noexcept {
  size_t Written = 0;
  while (Written < Size) {
    const ssize_t N = ::send(Fd, Data + Written, Size - Written, MSG_NOSIGNAL);
    if (N < 0 && errno == EINTR) {
      continue;
    }
    if (N <= 0) {
      return false;
    }
    Written += static_cast<size_t>(N);
  }
  return true;
}

bool ReadAll(int Fd, uint8_t* Data, size_t Size) noexcept {
  size_t Read = 0;
  while (Read < Size) {
    const ssize_t N = ::recv(Fd, Data + Read, Size - Read, 0);
    if (N < 0 && errno == EINTR) {
      continue;
    }
    if (N <= 0) {
      return false;
    }
    Read += static_cast<size_t>(N);
  }
  return true;
}

bool SendHeaderWithFds(int Fd, const ZygoteRequestHeader& Header, const std::vector<int>& Fds) noexcept {
  struct iovec Iov {};
  Iov.iov_base = const_cast<ZygoteRequestHeader*>(&Header);
  Iov.iov_len = sizeof(Header);

  struct msghdr Msg {};
  Msg.msg_iov = &Iov;
  Msg.msg_iovlen = 1;

  alignas(struct cmsghdr) uint8_t CmsgBuf[CMSG_SPACE(sizeof(int) * kWafexZygoteMaxFds)] {};
  if (!Fds.empty()) {
    const size_t FdBytes = Fds.size() * sizeof(int);
    Msg.msg_control = CmsgBuf;
    Msg.msg_controllen = CMSG_SPACE(FdBytes);
    struct cmsghdr* Cmsg = CMSG_FIRSTHDR(&Msg);
    Cmsg->cmsg_level = SOL_SOCKET;
    Cmsg->cmsg_type = SCM_RIGHTS;
    Cmsg->cmsg_len = CMSG_LEN(FdBytes);
    std::memcpy(CMSG_DATA(Cmsg), Fds.data(), FdBytes);
  }

  for (;;) {
    const ssize_t N = ::sendmsg(Fd, &Msg, MSG_NOSIGNAL);
    if (N < 0 && errno == EINTR) {
      continue;
    }
    return N == static_cast<ssize_t>(sizeof(Header));
  }
}

bool RecvHeaderWithFds(int Fd, ZygoteRequestHeader& Header, std::vector<int>& OutFds) noexcept {
  OutFds.clear();
  struct iovec Iov {};
  Iov.iov_base = &Header;
  Iov.iov_len = sizeof(Header);

  alignas(struct cmsghdr) uint8_t CmsgBuf[CMSG_SPACE(sizeof(int) * kWafexZygoteMaxFds)] {};
  struct msghdr Msg {};
  Msg.msg_iov = &Iov;
  Msg.msg_iovlen = 1;
  Msg.msg_control = CmsgBuf;
  Msg.msg_controllen = sizeof(CmsgBuf);

  ssize_t N = 0;
  for (;;) {
    N = ::recvmsg(Fd, &Msg, 0);
    if (N < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (N != static_cast<ssize_t>(sizeof(Header))) {
    // Handle any partially received header bytes gracefully by failing fast.
    if (struct cmsghdr* Cmsg = CMSG_FIRSTHDR(&Msg); Cmsg != nullptr && Cmsg->cmsg_level == SOL_SOCKET && Cmsg->cmsg_type == SCM_RIGHTS) {
      const size_t Count = (Cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      const int* RawFds = reinterpret_cast<const int*>(CMSG_DATA(Cmsg));
      for (size_t i = 0; i < Count; ++i) {
        if (RawFds[i] >= 0) {
          ::close(RawFds[i]);
        }
      }
    }
    return false;
  }

  for (struct cmsghdr* Cmsg = CMSG_FIRSTHDR(&Msg); Cmsg != nullptr; Cmsg = CMSG_NXTHDR(&Msg, Cmsg)) {
    if (Cmsg->cmsg_level == SOL_SOCKET && Cmsg->cmsg_type == SCM_RIGHTS) {
      const size_t PayloadLen = Cmsg->cmsg_len >= CMSG_LEN(0) ? Cmsg->cmsg_len - CMSG_LEN(0) : 0;
      const size_t Count = PayloadLen / sizeof(int);
      const int* RawFds = reinterpret_cast<const int*>(CMSG_DATA(Cmsg));
      for (size_t i = 0; i < Count; ++i) {
        if (OutFds.size() < kWafexZygoteMaxFds) {
          OutFds.push_back(RawFds[i]);
        } else if (RawFds[i] >= 0) {
          ::close(RawFds[i]);
        }
      }
    }
  }
  return true;
}

bool ParsePayload(const ZygoteRequestHeader& Header, const std::vector<uint8_t>& Payload, ZygoteExecRequest& Out) noexcept {
  if (Payload.size() != Header.PayloadBytes || Header.CwdLen > Payload.size()) {
    return false;
  }
  Out.Cwd.assign(reinterpret_cast<const char*>(Payload.data()), Header.CwdLen);
  size_t Pos = Header.CwdLen;

  Out.Argv.clear();
  Out.Argv.reserve(Header.Argc);
  for (uint32_t i = 0; i < Header.Argc; ++i) {
    const void* Nul = std::memchr(Payload.data() + Pos, '\0', Payload.size() - Pos);
    if (!Nul) {
      return false;
    }
    const size_t End = static_cast<size_t>(static_cast<const uint8_t*>(Nul) - Payload.data());
    Out.Argv.emplace_back(reinterpret_cast<const char*>(Payload.data() + Pos), End - Pos);
    Pos = End + 1;
  }

  Out.Envp.clear();
  Out.Envp.reserve(Header.EnvpCount);
  for (uint32_t i = 0; i < Header.EnvpCount; ++i) {
    const void* Nul = std::memchr(Payload.data() + Pos, '\0', Payload.size() - Pos);
    if (!Nul) {
      return false;
    }
    const size_t End = static_cast<size_t>(static_cast<const uint8_t*>(Nul) - Payload.data());
    Out.Envp.emplace_back(reinterpret_cast<const char*>(Payload.data() + Pos), End - Pos);
    Pos = End + 1;
  }
  return Pos == Payload.size();
}

void CloseFds(std::vector<int>& Fds) noexcept {
  for (int Fd : Fds) {
    if (Fd >= 0) {
      ::close(Fd);
    }
  }
  Fds.clear();
}

bool FillSockAddr(const std::string& Path, struct sockaddr_un& Addr) noexcept {
  std::memset(&Addr, 0, sizeof(Addr));
  if (Path.empty() || Path.size() >= sizeof(Addr.sun_path)) {
    return false;
  }
  Addr.sun_family = AF_UNIX;
  std::memcpy(Addr.sun_path, Path.c_str(), Path.size() + 1);
  return true;
}

} // namespace

bool ValidateZygoteRequestHeader(const ZygoteRequestHeader& Header) noexcept {
  if (Header.Magic != kWafexZygoteMagic || Header.Version != kWafexZygoteVersion) {
    return false;
  }
  if (Header.PayloadBytes > kWafexZygoteMaxPayloadBytes ||
      Header.CwdLen > Header.PayloadBytes ||
      Header.FdCount > kWafexZygoteMaxFds ||
      Header.Argc > kWafexZygoteMaxArgs ||
      Header.EnvpCount > kWafexZygoteMaxArgs ||
      Header.Reserved != 0) {
    return false;
  }
  return true;
}

GuestZygoteServer::~GuestZygoteServer() {
  Stop();
}

bool GuestZygoteServer::Start(const std::string& SocketPath) noexcept {
  Stop();
  struct sockaddr_un Addr {};
  if (!FillSockAddr(SocketPath, Addr)) {
    return false;
  }
  const int Fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (Fd < 0) {
    return false;
  }
  struct stat St {};
  if (::lstat(SocketPath.c_str(), &St) == 0) {
    if (!S_ISSOCK(St.st_mode)) {
      ::close(Fd);
      return false;
    }
    ::unlink(SocketPath.c_str());
  }
  if (::bind(Fd, reinterpret_cast<const struct sockaddr*>(&Addr), sizeof(Addr)) != 0) {
    ::close(Fd);
    return false;
  }
  (void)::chmod(SocketPath.c_str(), 0600);
  if (::listen(Fd, 16) != 0) {
    ::close(Fd);
    ::unlink(SocketPath.c_str());
    return false;
  }
  StopRequested.store(false, std::memory_order_release);
  SocketFd = Fd;
  BoundPath = SocketPath;
  return true;
}

void GuestZygoteServer::Stop() noexcept {
  StopRequested.store(true, std::memory_order_release);
  if (SocketFd >= 0) {
    ::shutdown(SocketFd, SHUT_RDWR);
    ::close(SocketFd);
    SocketFd = -1;
  }
  if (!BoundPath.empty()) {
    ::unlink(BoundPath.c_str());
    BoundPath.clear();
  }
}

void GuestZygoteServer::Run(const ZygoteExecHandler& Handler) noexcept {
  if (!Handler) {
    return;
  }
  while (!StopRequested.load(std::memory_order_acquire) && SocketFd >= 0) {
    (void)AcceptAndHandleOne(Handler);
  }
}

bool GuestZygoteServer::AcceptAndHandleOne(const ZygoteExecHandler& Handler) noexcept {
  if (SocketFd < 0 || !Handler) {
    return false;
  }
  int ClientFd = -1;
  for (;;) {
    ClientFd = ::accept4(SocketFd, nullptr, nullptr, SOCK_CLOEXEC);
    if (ClientFd < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (ClientFd < 0) {
    return false;
  }

  auto SendError = [&](int32_t Err) {
    ZygoteResponse Resp {};
    Resp.Status = -Err;
    (void)WriteAll(ClientFd, reinterpret_cast<const uint8_t*>(&Resp), sizeof(Resp));
    ::close(ClientFd);
  };

  ZygoteRequestHeader Header {};
  std::vector<int> ReceivedFds;
  if (!RecvHeaderWithFds(ClientFd, Header, ReceivedFds) ||
      !ValidateZygoteRequestHeader(Header) ||
      ReceivedFds.size() != Header.FdCount) {
    CloseFds(ReceivedFds);
    SendError(EINVAL);
    return false;
  }

  std::vector<uint8_t> Payload(Header.PayloadBytes);
  if (Header.PayloadBytes > 0 && !ReadAll(ClientFd, Payload.data(), Payload.size())) {
    CloseFds(ReceivedFds);
    SendError(EIO);
    return false;
  }

  ZygoteExecRequest Request;
  if (!ParsePayload(Header, Payload, Request)) {
    CloseFds(ReceivedFds);
    SendError(EINVAL);
    return false;
  }
  Payload.clear();
  Payload.shrink_to_fit();
  Request.Fds = ReceivedFds;

  // Create an O_CLOEXEC exit-notification pipe so that even when SIGCHLD is
  // SIG_IGN / SA_NOCLDWAIT (causing waitpid() to return ECHILD), the parent
  // still waits for child completion and receives the exit code without
  // falsely failing and triggering a concurrent cold-execve double run.
  int ExitPipe[2] {-1, -1};
  if (::pipe2(ExitPipe, O_CLOEXEC) != 0) {
    const int Err = errno ? errno : EMFILE;
    CloseFds(ReceivedFds);
    SendError(Err);
    return false;
  }

  struct ZygoteChildContext {
    pid_t ParentPid;
    int ClientFd;
    int SocketFd;
    int ExitPipeReadFd;
    int ExitPipeWriteFd;
    const ZygoteExecRequest* Request;
    const ZygoteExecHandler* Handler;
  };

  auto RunChildImpl = [](ZygoteChildContext& Ctx) -> int {
    // Child process: bind passed stdin/stdout/stderr fds, chdir, run handler, exit.
    ::close(Ctx.ClientFd);
    ::close(Ctx.SocketFd);
    ::close(Ctx.ExitPipeReadFd);
    int ExitWriteFd = Ctx.ExitPipeWriteFd;
    const auto& Req = *Ctx.Request;
    for (size_t i = 0; i < Req.Fds.size() && i < 3; ++i) {
      const int TargetFd = static_cast<int>(i);
      if (Req.Fds[i] != TargetFd) {
        if (ExitWriteFd == TargetFd) {
          const int Moved = ::fcntl(ExitWriteFd, F_DUPFD_CLOEXEC, 3);
          if (Moved >= 0) {
            ::close(ExitWriteFd);
            ExitWriteFd = Moved;
          }
        }
        (void)::dup2(Req.Fds[i], TargetFd);
      }
    }
    for (int Fd : Req.Fds) {
      if (Fd >= 3 && Fd != ExitWriteFd) {
        ::close(Fd);
      }
    }
    auto NotifyAndExit = [&](int Code) -> void {
      const uint8_t CodeByte = static_cast<uint8_t>(Code & 0xFF);
      for (;;) {
        const ssize_t N = ::write(ExitWriteFd, &CodeByte, 1);
        if (N < 0 && errno == EINTR) {
          continue;
        }
        break;
      }
      ::close(ExitWriteFd);
      ::_exit(static_cast<int>(CodeByte));
    };
    (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (::getppid() != Ctx.ParentPid) {
      NotifyAndExit(128 + SIGTERM);
    }
    if (!Req.Cwd.empty() && ::chdir(Req.Cwd.c_str()) != 0) {
      NotifyAndExit(126);
    }
    const int ExitCode = (*Ctx.Handler)(Req);
    NotifyAndExit(ExitCode);
    return 0;
  };

  struct ZygoteChildRunner {
    ZygoteChildContext Ctx;
    decltype(RunChildImpl)* Fn;
  };
  ZygoteChildRunner Runner {
    {::getpid(), ClientFd, SocketFd, ExitPipe[0], ExitPipe[1], &Request, &Handler},
    &RunChildImpl,
  };

#if defined(ARCHITECTURE_wasm64)
  constexpr size_t kZygoteStackSize = 1024 * 1024;
  void* const StackBase = ::mmap(nullptr, kZygoteStackSize, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (StackBase == MAP_FAILED || !StackBase) {
    const int Err = (StackBase == MAP_FAILED && errno) ? errno : ENOMEM;
    if (StackBase && StackBase != MAP_FAILED) {
      ::munmap(StackBase, kZygoteStackSize);
    }
    ::close(ExitPipe[0]);
    ::close(ExitPipe[1]);
    CloseFds(ReceivedFds);
    SendError(Err);
    return false;
  }
  auto* const StackTop = static_cast<char*>(StackBase) + kZygoteStackSize;
  auto ChildEntry = +[](void* Arg) -> int {
    auto* R = static_cast<ZygoteChildRunner*>(Arg);
    return (*R->Fn)(R->Ctx);
  };
  errno = 0;
  const pid_t Pid = static_cast<pid_t>(::clone(ChildEntry, StackTop, SIGCHLD, &Runner));
  const int ForkErr = errno ? errno : EAGAIN;
  ::munmap(StackBase, kZygoteStackSize);
#else
  const pid_t Pid = ::fork();
  const int ForkErr = errno ? errno : EAGAIN;
#endif
  if (Pid < 0) {
    ::close(ExitPipe[0]);
    ::close(ExitPipe[1]);
    CloseFds(ReceivedFds);
    SendError(ForkErr);
    return false;
  }
#if !defined(ARCHITECTURE_wasm64)
  if (Pid == 0) {
    RunChildImpl(Runner.Ctx);
  }
#endif

  ::close(ExitPipe[1]);
  CloseFds(ReceivedFds);
  int WStatus = 0;
  pid_t W = -1;
  int WaitErr = 0;
  for (;;) {
    W = ::waitpid(Pid, &WStatus, 0);
    if (W < 0 && errno == EINTR) {
      continue;
    }
    if (W < 0) {
      WaitErr = errno ? errno : ECHILD;
    }
    break;
  }

  ZygoteResponse Resp {};
  Resp.ChildPid = static_cast<int32_t>(Pid);
  if (W == Pid) {
    Resp.Status = 0;
    if (WIFEXITED(WStatus)) {
      Resp.ExitCode = WEXITSTATUS(WStatus);
    } else if (WIFSIGNALED(WStatus)) {
      Resp.ExitCode = 128 + WTERMSIG(WStatus);
    } else {
      Resp.ExitCode = 1;
    }
  } else if (WaitErr == ECHILD) {
    // Child was auto-reaped (SIGCHLD=SIG_IGN or SA_NOCLDWAIT). Block until
    // the child writes its exit byte or closes the O_CLOEXEC pipe on exit so
    // the caller never falls back to cold execve while the child still runs.
    uint8_t CodeByte = 1;
    ssize_t N = 0;
    for (;;) {
      N = ::read(ExitPipe[0], &CodeByte, 1);
      if (N < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
    Resp.Status = 0;
    Resp.ExitCode = (N == 1) ? static_cast<int32_t>(CodeByte) : 1;
  } else {
    Resp.Status = -WaitErr;
  }
  ::close(ExitPipe[0]);
  const bool Sent = WriteAll(ClientFd, reinterpret_cast<const uint8_t*>(&Resp), sizeof(Resp));
  ::close(ClientFd);
  return Sent;
}

namespace {

thread_local bool InProcExitScopeActive = false;
thread_local bool InProcExitRequested = false;
thread_local int InProcExitCode = 0;

bool IsProtectedFd(int Fd, int SocketFd, int ClientFd, const int SavedStdio[3],
                   const std::vector<int>& ExtraProtected) noexcept {
  if (Fd == SocketFd || Fd == ClientFd) {
    return true;
  }
  for (int i = 0; i < 3; ++i) {
    if (Fd == SavedStdio[i]) {
      return true;
    }
  }
  for (int P : ExtraProtected) {
    if (Fd == P) {
      return true;
    }
  }
  return false;
}

std::vector<int> SnapshotOpenFds() noexcept {
  std::vector<int> Open;
  DIR* Dir = ::opendir("/proc/self/fd");
  if (!Dir) {
    return Open;
  }
  const int DirFd = ::dirfd(Dir);
  while (struct dirent* Ent = ::readdir(Dir)) {
    if (Ent->d_name[0] == '.') {
      continue;
    }
    char* End = nullptr;
    const long Val = std::strtol(Ent->d_name, &End, 10);
    if (!End || *End != '\0' || Val < 3 || Val == DirFd) {
      continue;
    }
    Open.push_back(static_cast<int>(Val));
  }
  ::closedir(Dir);
  std::sort(Open.begin(), Open.end());
  return Open;
}

void CloseNonProtectedGuestFds(int SocketFd, int ClientFd, const int SavedStdio[3],
                                const std::vector<int>& ExtraProtected,
                                const std::vector<int>& PreOpenFds) noexcept {
  DIR* Dir = ::opendir("/proc/self/fd");
  if (!Dir) {
    return;
  }
  const int DirFd = ::dirfd(Dir);
  std::vector<int> ToClose;
  while (struct dirent* Ent = ::readdir(Dir)) {
    if (Ent->d_name[0] == '.') {
      continue;
    }
    char* End = nullptr;
    const long Val = std::strtol(Ent->d_name, &End, 10);
    if (!End || *End != '\0' || Val < 3 || Val == DirFd) {
      continue;
    }
    const int Fd = static_cast<int>(Val);
    if (!IsProtectedFd(Fd, SocketFd, ClientFd, SavedStdio, ExtraProtected) &&
        !std::binary_search(PreOpenFds.begin(), PreOpenFds.end(), Fd)) {
      ToClose.push_back(Fd);
    }
  }
  ::closedir(Dir);
  for (int Fd : ToClose) {
    ::close(Fd);
  }
}

} // namespace

void BeginZygoteInProcessExitScope() noexcept {
  InProcExitScopeActive = true;
  InProcExitRequested = false;
  InProcExitCode = 0;
}

void EndZygoteInProcessExitScope() noexcept {
  InProcExitScopeActive = false;
  InProcExitRequested = false;
  InProcExitCode = 0;
}

bool TryExitZygoteInProcess(int ExitCode) noexcept {
  if (!InProcExitScopeActive) {
    return false;
  }
  InProcExitCode = ExitCode & 0xFF;
  InProcExitRequested = true;
  return true;
}

bool IsZygoteInProcessExitRequested() noexcept {
  return InProcExitScopeActive && InProcExitRequested;
}

bool ConsumeZygoteInProcessExit(int& OutExitCode) noexcept {
  if (!InProcExitRequested) {
    return false;
  }
  OutExitCode = InProcExitCode & 0xFF;
  InProcExitRequested = false;
  return true;
}

void GuestZygoteServer::RunInProcess(const ZygoteExecHandler& Handler,
                                     const std::vector<int>& ExtraProtectedFDs) noexcept {
  if (!Handler) {
    return;
  }
  while (!StopRequested.load(std::memory_order_acquire) && SocketFd >= 0) {
    (void)AcceptAndHandleOneInProcess(Handler, ExtraProtectedFDs);
  }
}

bool GuestZygoteServer::AcceptAndHandleOneInProcess(const ZygoteExecHandler& Handler,
                                                    const std::vector<int>& ExtraProtectedFDs) noexcept {
  if (SocketFd < 0 || !Handler) {
    return false;
  }
  int ClientFd = -1;
  for (;;) {
    ClientFd = ::accept4(SocketFd, nullptr, nullptr, SOCK_CLOEXEC);
    if (ClientFd < 0 && errno == EINTR) {
      continue;
    }
    break;
  }
  if (ClientFd < 0) {
    return false;
  }

  auto SendError = [&](int32_t Err) {
    ZygoteResponse Resp {};
    Resp.Status = -Err;
    (void)WriteAll(ClientFd, reinterpret_cast<const uint8_t*>(&Resp), sizeof(Resp));
    ::close(ClientFd);
  };

  ZygoteRequestHeader Header {};
  std::vector<int> ReceivedFds;
  if (!RecvHeaderWithFds(ClientFd, Header, ReceivedFds) ||
      !ValidateZygoteRequestHeader(Header) ||
      ReceivedFds.size() != Header.FdCount) {
    CloseFds(ReceivedFds);
    SendError(EINVAL);
    return false;
  }

  std::vector<uint8_t> Payload(Header.PayloadBytes);
  if (Header.PayloadBytes > 0 && !ReadAll(ClientFd, Payload.data(), Payload.size())) {
    CloseFds(ReceivedFds);
    SendError(EIO);
    return false;
  }

  ZygoteExecRequest Request;
  if (!ParsePayload(Header, Payload, Request)) {
    CloseFds(ReceivedFds);
    SendError(EINVAL);
    return false;
  }
  Payload.clear();
  Payload.shrink_to_fit();
  Request.Fds = ReceivedFds;

  // Save server stdio (0..2) and cwd before binding request FDs and cwd.
  int SavedStdio[3] {-1, -1, -1};
  for (int i = 0; i < 3; ++i) {
    SavedStdio[i] = ::fcntl(i, F_DUPFD_CLOEXEC, 3);
  }
  char SavedCwdBuf[4096];
  const bool HasSavedCwd = (::getcwd(SavedCwdBuf, sizeof(SavedCwdBuf)) != nullptr);

  // Bind passed stdin/stdout/stderr fds for the duration of this request.
  for (size_t i = 0; i < Request.Fds.size() && i < 3; ++i) {
    const int TargetFd = static_cast<int>(i);
    if (Request.Fds[i] != TargetFd) {
      (void)::dup2(Request.Fds[i], TargetFd);
    }
  }
  CloseFds(ReceivedFds);
  Request.Fds.clear();

  const std::vector<int> PreOpenFds = SnapshotOpenFds();

  int ExitCode = 0;
  if (!Request.Cwd.empty() && ::chdir(Request.Cwd.c_str()) != 0) {
    ExitCode = 126;
  } else {
    BeginZygoteInProcessExitScope();
    ExitCode = Handler(Request) & 0xFF;
    (void)ConsumeZygoteInProcessExit(ExitCode);
    EndZygoteInProcessExitScope();
  }

  // Reclaim any non-protected FDs opened by the guest command.
  CloseNonProtectedGuestFds(SocketFd, ClientFd, SavedStdio, ExtraProtectedFDs, PreOpenFds);

  // Restore server stdio (0..2) and cwd.
  for (int i = 0; i < 3; ++i) {
    if (SavedStdio[i] >= 0) {
      (void)::dup2(SavedStdio[i], i);
      ::close(SavedStdio[i]);
      SavedStdio[i] = -1;
    }
  }
  if (HasSavedCwd) {
    (void)::chdir(SavedCwdBuf);
  }

  ZygoteResponse Resp {};
  Resp.Status = 0;
  Resp.ExitCode = ExitCode & 0xFF;
  Resp.ChildPid = static_cast<int32_t>(::getpid());
  const bool Sent = WriteAll(ClientFd, reinterpret_cast<const uint8_t*>(&Resp), sizeof(Resp));
  ::close(ClientFd);
  return Sent;
}

bool RequestZygoteExec(const std::string& SocketPath,
                       const ZygoteExecRequest& Request,
                       ZygoteResponse& OutResponse) noexcept {
  OutResponse = {};
  if (Request.Fds.size() > kWafexZygoteMaxFds ||
      Request.Argv.size() > kWafexZygoteMaxArgs ||
      Request.Envp.size() > kWafexZygoteMaxArgs) {
    return false;
  }
  size_t PayloadSize = Request.Cwd.size();
  for (const auto& A : Request.Argv) {
    PayloadSize += A.size() + 1;
  }
  for (const auto& E : Request.Envp) {
    PayloadSize += E.size() + 1;
  }
  if (PayloadSize > kWafexZygoteMaxPayloadBytes) {
    return false;
  }

  struct sockaddr_un Addr {};
  if (!FillSockAddr(SocketPath, Addr)) {
    return false;
  }
  const int Fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (Fd < 0) {
    return false;
  }
  if (::connect(Fd, reinterpret_cast<const struct sockaddr*>(&Addr), sizeof(Addr)) != 0) {
    ::close(Fd);
    return false;
  }

  ZygoteRequestHeader Header {};
  Header.Argc = static_cast<uint32_t>(Request.Argv.size());
  Header.EnvpCount = static_cast<uint32_t>(Request.Envp.size());
  Header.CwdLen = static_cast<uint32_t>(Request.Cwd.size());
  Header.FdCount = static_cast<uint32_t>(Request.Fds.size());
  Header.PayloadBytes = static_cast<uint32_t>(PayloadSize);

  std::vector<uint8_t> Payload;
  Payload.reserve(PayloadSize);
  Payload.insert(Payload.end(), Request.Cwd.begin(), Request.Cwd.end());
  for (const auto& A : Request.Argv) {
    Payload.insert(Payload.end(), A.begin(), A.end());
    Payload.push_back(0);
  }
  for (const auto& E : Request.Envp) {
    Payload.insert(Payload.end(), E.begin(), E.end());
    Payload.push_back(0);
  }

  const bool Sent = SendHeaderWithFds(Fd, Header, Request.Fds) &&
                    (Payload.empty() || WriteAll(Fd, Payload.data(), Payload.size()));
  const bool Got = Sent && ReadAll(Fd, reinterpret_cast<uint8_t*>(&OutResponse), sizeof(OutResponse));
  ::close(Fd);
  return Got && OutResponse.Status == 0;
}

std::optional<int> TryRunViaZygoteFromEnv(int Argc, char* const* Argv, char* const* Envp) noexcept {
  const char* SockPath = std::getenv("WAFEX_ZYGOTE_SOCKET");
  if (!SockPath || SockPath[0] == '\0' || Argc < 2 || !Argv) {
    return std::nullopt;
  }
  if (const char* Role = std::getenv("WAFEX_ZYGOTE_ROLE"); Role && std::string_view(Role) == "server") {
    return std::nullopt;
  }

  ZygoteExecRequest Req;
  char CwdBuf[4096];
  if (::getcwd(CwdBuf, sizeof(CwdBuf)) != nullptr) {
    Req.Cwd = CwdBuf;
  }
  Req.Argv.reserve(static_cast<size_t>(Argc - 1));
  for (int i = 1; i < Argc; ++i) {
    if (!Argv[i]) {
      return std::nullopt;
    }
    Req.Argv.emplace_back(Argv[i]);
  }
  if (Envp) {
    for (char* const* E = Envp; *E; ++E) {
      const std::string_view Entry(*E);
      if (!Entry.starts_with("WAFEX_ZYGOTE_SOCKET=") && !Entry.starts_with("WAFEX_ZYGOTE_ROLE=")) {
        Req.Envp.emplace_back(Entry);
      }
    }
  }
  Req.Fds = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};

  ZygoteResponse Resp {};
  if (!RequestZygoteExec(SockPath, Req, Resp)) {
    return std::nullopt;
  }
  return Resp.ExitCode;
}

} // namespace Wafex
