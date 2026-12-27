// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestZygote.h"
#include "Tools/LinuxEmulation/GuestZygoteControl.h"

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace Wafex;

namespace {

std::string MakeTempSocketPath() {
  return "/tmp/wafex-test-zygote-" + std::to_string(::getpid()) + ".sock";
}

std::string ReadFdToString(int Fd) {
  std::string Out;
  char Buf[256];
  for (;;) {
    const ssize_t N = ::read(Fd, Buf, sizeof(Buf));
    if (N <= 0) {
      break;
    }
    Out.append(Buf, static_cast<size_t>(N));
  }
  return Out;
}

} // namespace

int main() {
  // 1. Header validation checks.
  ZygoteRequestHeader Valid {};
  Valid.Argc = 1;
  Valid.PayloadBytes = 8;
  assert(ValidateZygoteRequestHeader(Valid));

  ZygoteRequestHeader BadMagic = Valid;
  BadMagic.Magic ^= 1;
  assert(!ValidateZygoteRequestHeader(BadMagic));

  ZygoteRequestHeader TooBig = Valid;
  TooBig.PayloadBytes = kWafexZygoteMaxPayloadBytes + 1;
  assert(!ValidateZygoteRequestHeader(TooBig));

  ZygoteRequestHeader TooManyFds = Valid;
  TooManyFds.FdCount = kWafexZygoteMaxFds + 1;
  assert(!ValidateZygoteRequestHeader(TooManyFds));

  // 2. Missing socket returns false cleanly (cold-execve fallback contract).
  const std::string SockPath = MakeTempSocketPath();
  ::unlink(SockPath.c_str());
  ZygoteExecRequest MissingReq;
  MissingReq.Argv = {"/bin/echo", "hi"};
  ZygoteResponse MissingResp {};
  assert(!RequestZygoteExec(SockPath, MissingReq, MissingResp));

  // 3. Start resident zygote server and exercise SCM_RIGHTS stdout + exit codes + reuse.
  GuestZygoteServer Server;
  assert(Server.Start(SockPath));

  std::atomic<int> Handled {0};
  constexpr int kRequests = 10;
  std::thread ServerThread([&]() {
    for (int i = 0; i < kRequests; ++i) {
      const bool Ok = Server.AcceptAndHandleOne([](const ZygoteExecRequest& Req) -> int {
        if (Req.Argv.size() >= 2 && Req.Argv[0] == "/bin/echo") {
          const std::string Line = Req.Argv[1] + "\n";
          (void)::write(STDOUT_FILENO, Line.data(), Line.size());
          return 0;
        }
        if (!Req.Argv.empty() && Req.Argv[0] == "/bin/exit42") {
          return 42;
        }
        return 1;
      });
      assert(Ok);
      Handled.fetch_add(1, std::memory_order_relaxed);
    }
  });

  // Verify 9x warm echo requests via SCM_RIGHTS stdout capture.
  const auto T0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kRequests - 1; ++i) {
    int InPipe[2] {-1, -1};
    int OutPipe[2] {-1, -1};
    int ErrPipe[2] {-1, -1};
    assert(::pipe(InPipe) == 0 && ::pipe(OutPipe) == 0 && ::pipe(ErrPipe) == 0);

    ZygoteExecRequest Req;
    Req.Cwd = "/tmp";
    Req.Argv = {"/bin/echo", "hi"};
    Req.Envp = {"FOO=bar"};
    Req.Fds = {InPipe[0], OutPipe[1], ErrPipe[1]};

    ZygoteResponse Resp {};
    assert(RequestZygoteExec(SockPath, Req, Resp));
    assert(Resp.Status == 0);
    assert(Resp.ExitCode == 0);
    assert(Resp.ChildPid > 0);

    ::close(InPipe[0]);
    ::close(InPipe[1]);
    ::close(OutPipe[1]);
    ::close(ErrPipe[0]);
    ::close(ErrPipe[1]);

    const std::string Output = ReadFdToString(OutPipe[0]);
    ::close(OutPipe[0]);
    assert(Output == "hi\n");
  }
  const auto T1 = std::chrono::steady_clock::now();

  // Verify non-zero exit code propagation.
  ZygoteExecRequest ExitReq;
  ExitReq.Argv = {"/bin/exit42"};
  ZygoteResponse ExitResp {};
  assert(RequestZygoteExec(SockPath, ExitReq, ExitResp));
  assert(ExitResp.Status == 0);
  assert(ExitResp.ExitCode == 42);

  ServerThread.join();
  Server.Stop();
  assert(Handled.load() == kRequests);

  // 4. Verify TryRunViaZygoteFromEnv early main() client hook.
  {
    char Arg0[] = "/FEX";
    char Arg1[] = "/bin/exit42";
    char* Argv[] = {Arg0, Arg1, nullptr};
    char Env0[] = "FOO=bar";
    char Env1[] = "WAFEX_ZYGOTE_SOCKET=/ignored";
    char* Envp[] = {Env0, Env1, nullptr};

    ::unsetenv("WAFEX_ZYGOTE_SOCKET");
    ::unsetenv("WAFEX_ZYGOTE_ROLE");
    assert(!TryRunViaZygoteFromEnv(2, Argv, Envp).has_value());

    ::setenv("WAFEX_ZYGOTE_SOCKET", SockPath.c_str(), 1);
    ::setenv("WAFEX_ZYGOTE_ROLE", "server", 1);
    assert(!TryRunViaZygoteFromEnv(2, Argv, Envp).has_value());

    ::unsetenv("WAFEX_ZYGOTE_ROLE");
    assert(Server.Start(SockPath));
    std::thread HookServer([&]() {
      const bool Ok = Server.AcceptAndHandleOne([](const ZygoteExecRequest& Req) -> int {
        assert(Req.Argv.size() == 1 && Req.Argv[0] == "/bin/exit42");
        assert(Req.Envp.size() == 1 && Req.Envp[0] == "FOO=bar");
        return 42;
      });
      assert(Ok);
    });
    const auto HookCode = TryRunViaZygoteFromEnv(2, Argv, Envp);
    assert(HookCode.has_value() && *HookCode == 42);
    HookServer.join();
    Server.Stop();
    ::unsetenv("WAFEX_ZYGOTE_SOCKET");
  }

  // 5. Verify Server.Run() survives malformed client packets and stops cleanly.
  {
    assert(Server.Start(SockPath));
    std::atomic<int> GoodCalls {0};
    std::thread RunThread([&]() {
      Server.Run([&](const ZygoteExecRequest& Req) -> int {
        GoodCalls.fetch_add(1, std::memory_order_relaxed);
        return (!Req.Argv.empty() && Req.Argv[0] == "/bin/ok") ? 7 : 1;
      });
    });

    // Send bad-magic header directly over AF_UNIX.
    const int BadFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(BadFd >= 0);
    struct sockaddr_un Addr {};
    Addr.sun_family = AF_UNIX;
    std::memcpy(Addr.sun_path, SockPath.c_str(), SockPath.size() + 1);
    assert(::connect(BadFd, reinterpret_cast<const struct sockaddr*>(&Addr), sizeof(Addr)) == 0);
    ZygoteRequestHeader BadHdr {};
    BadHdr.Magic = 0xDEADBEEFu;
    assert(::send(BadFd, &BadHdr, sizeof(BadHdr), MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(BadHdr)));
    ZygoteResponse ErrResp {};
    assert(::recv(BadFd, &ErrResp, sizeof(ErrResp), MSG_WAITALL) == static_cast<ssize_t>(sizeof(ErrResp)));
    ::close(BadFd);
    assert(ErrResp.Status < 0);

    // Server must still be alive and handle the next valid request.
    ZygoteExecRequest OkReq;
    OkReq.Argv = {"/bin/ok"};
    ZygoteResponse OkResp {};
    assert(RequestZygoteExec(SockPath, OkReq, OkResp));
    assert(OkResp.Status == 0 && OkResp.ExitCode == 7);

    Server.Stop();
    RunThread.join();
  }

  // 6. Verify SIGCHLD=SIG_IGN / SA_NOCLDWAIT (ECHILD) waits for child exit via pipe
  //    and propagates exit code without triggering double execution.
  {
    struct sigaction OldAct {};
    assert(::sigaction(SIGCHLD, nullptr, &OldAct) == 0);

    struct sigaction IgnAct {};
    IgnAct.sa_handler = SIG_IGN;
    sigemptyset(&IgnAct.sa_mask);
    assert(::sigaction(SIGCHLD, &IgnAct, nullptr) == 0);

    assert(Server.Start(SockPath));
    std::thread IgnThread([&]() {
      Server.Run([](const ZygoteExecRequest& Req) -> int {
        ::usleep(25000);
        if (!Req.Argv.empty() && Req.Argv[0] == "/bin/slow23") {
          const char Msg[] = "once\n";
          (void)::write(STDOUT_FILENO, Msg, sizeof(Msg) - 1);
          return 23;
        }
        return 19;
      });
    });

    int InPipe[2] {-1, -1};
    int OutPipe[2] {-1, -1};
    int ErrPipe[2] {-1, -1};
    assert(::pipe(InPipe) == 0 && ::pipe(OutPipe) == 0 && ::pipe(ErrPipe) == 0);

    ZygoteExecRequest SlowReq;
    SlowReq.Argv = {"/bin/slow23"};
    SlowReq.Fds = {InPipe[0], OutPipe[1], ErrPipe[1]};

    ZygoteResponse SlowResp {};
    const auto S0 = std::chrono::steady_clock::now();
    assert(RequestZygoteExec(SockPath, SlowReq, SlowResp));
    const auto S1 = std::chrono::steady_clock::now();
    const double ElapsedMs = std::chrono::duration<double, std::milli>(S1 - S0).count();

    ::close(InPipe[0]);
    ::close(InPipe[1]);
    ::close(OutPipe[1]);
    ::close(ErrPipe[0]);
    ::close(ErrPipe[1]);
    const std::string SlowOut = ReadFdToString(OutPipe[0]);
    ::close(OutPipe[0]);

    assert(SlowResp.Status == 0);
    assert(SlowResp.ExitCode == 23);
    assert(SlowOut == "once\n");
    assert(ElapsedMs >= 20.0);

    // Also test SA_NOCLDWAIT with a dummy handler.
    struct sigaction NoWaitAct {};
    NoWaitAct.sa_handler = [](int) {};
    sigemptyset(&NoWaitAct.sa_mask);
    NoWaitAct.sa_flags = SA_NOCLDWAIT;
    assert(::sigaction(SIGCHLD, &NoWaitAct, nullptr) == 0);

    ZygoteExecRequest NwReq;
    NwReq.Argv = {"/bin/nw19"};
    ZygoteResponse NwResp {};
    assert(RequestZygoteExec(SockPath, NwReq, NwResp));
    assert(NwResp.Status == 0);
    assert(NwResp.ExitCode == 19);

    Server.Stop();
    IgnThread.join();
    assert(::sigaction(SIGCHLD, &OldAct, nullptr) == 0);
  }

  // 7. Verify Start() never unlinks non-socket files, but replaces stale sockets.
  {
    const std::string RegPath = SockPath + ".reg";
    FILE* F = std::fopen(RegPath.c_str(), "w");
    assert(F != nullptr);
    assert(std::fputs("keep", F) >= 0);
    std::fclose(F);

    GuestZygoteServer GuardServer;
    assert(!GuardServer.Start(RegPath));
    FILE* Check = std::fopen(RegPath.c_str(), "r");
    assert(Check != nullptr);
    char Buf[16] {};
    assert(std::fgets(Buf, sizeof(Buf), Check) != nullptr);
    std::fclose(Check);
    assert(std::strcmp(Buf, "keep") == 0);
    ::unlink(RegPath.c_str());

    // Create a stale AF_UNIX socket on disk and verify Start() reclaims it.
    const int StaleFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(StaleFd >= 0);
    struct sockaddr_un Addr {};
    Addr.sun_family = AF_UNIX;
    std::memcpy(Addr.sun_path, SockPath.c_str(), SockPath.size() + 1);
    ::unlink(SockPath.c_str());
    assert(::bind(StaleFd, reinterpret_cast<const struct sockaddr*>(&Addr), sizeof(Addr)) == 0);
    ::close(StaleFd);
    assert(GuardServer.Start(SockPath));
    GuardServer.Stop();
  }

  // 8. Verify zero-fork RunInProcess(): stdout capture, TryExitZygoteInProcess unwind,
  //    leaked FD reclamation, cwd restoration, and identical ChildPid == getpid().
  {
    char OrigCwd[4096] {};
    assert(::getcwd(OrigCwd, sizeof(OrigCwd)) != nullptr);

    assert(Server.Start(SockPath));
    std::atomic<int> LeakedFd {-1};
    std::vector<int> ExtraProtected;

    // 8a. Warm echo 5x via InProcess (pass client pipe FDs as protected since test shares PID).
    double InProcTotalMs = 0.0;
    for (int i = 0; i < 5; ++i) {
      int InPipe[2] {-1, -1};
      int OutPipe[2] {-1, -1};
      int ErrPipe[2] {-1, -1};
      assert(::pipe(InPipe) == 0 && ::pipe(OutPipe) == 0 && ::pipe(ErrPipe) == 0);
      ExtraProtected = {InPipe[0], InPipe[1], OutPipe[0], OutPipe[1], ErrPipe[0], ErrPipe[1]};

      std::thread OneShot([&]() {
        const bool Ok = Server.AcceptAndHandleOneInProcess(
          [&](const ZygoteExecRequest& Req) -> int {
            if (!Req.Argv.empty() && Req.Argv[0] == "/bin/echo" && Req.Argv.size() >= 2) {
              const std::string Line = Req.Argv[1] + "\n";
              (void)::write(STDOUT_FILENO, Line.data(), Line.size());
              if (i == 0) {
                LeakedFd.store(::open("/dev/null", O_RDONLY), std::memory_order_relaxed);
              }
              return 0;
            }
            return 1;
          },
          ExtraProtected);
        assert(Ok);
      });

      ZygoteExecRequest Req;
      Req.Cwd = "/tmp";
      Req.Argv = {"/bin/echo", "inproc"};
      Req.Fds = {InPipe[0], OutPipe[1], ErrPipe[1]};

      ZygoteResponse Resp {};
      const auto I0 = std::chrono::steady_clock::now();
      assert(RequestZygoteExec(SockPath, Req, Resp));
      const auto I1 = std::chrono::steady_clock::now();
      InProcTotalMs += std::chrono::duration<double, std::milli>(I1 - I0).count();

      OneShot.join();
      assert(Resp.Status == 0);
      assert(Resp.ExitCode == 0);
      assert(Resp.ChildPid == static_cast<int32_t>(::getpid()));

      ::close(InPipe[0]);
      ::close(InPipe[1]);
      ::close(OutPipe[1]);
      ::close(ErrPipe[0]);
      ::close(ErrPipe[1]);
      const std::string Out = ReadFdToString(OutPipe[0]);
      ::close(OutPipe[0]);
      assert(Out == "inproc\n");

      // Leaked FD opened inside handler must have been closed by cleanup.
      if (i == 0 && LeakedFd.load() >= 0) {
        errno = 0;
        assert(::fcntl(LeakedFd.load(), F_GETFD) == -1 && errno == EBADF);
      }

      // Server cwd must be restored after request changed it to /tmp.
      char AfterCwd[4096] {};
      assert(::getcwd(AfterCwd, sizeof(AfterCwd)) != nullptr);
      assert(std::strcmp(AfterCwd, OrigCwd) == 0);
    }

    // 8b. Verify cooperative TryExitZygoteInProcess(42) propagates ExitCode == 42
    //     and runs C++ destructors normally (no siglongjmp).
    bool DtorRan = false;
    std::thread ExitThread([&]() {
      const bool Ok = Server.AcceptAndHandleOneInProcess(
        [&](const ZygoteExecRequest&) -> int {
          struct ScopeGuard {
            bool& Flag;
            ~ScopeGuard() { Flag = true; }
          } Guard {DtorRan};
          assert(!IsZygoteInProcessExitRequested());
          const int* PFds = GetZygoteInProcessProtectedFds();
          assert(PFds[0] == Server.ListenFd() && PFds[1] >= 0);
          assert(TryExitZygoteInProcess(42));
          assert(IsZygoteInProcessExitRequested());
          return 0;
        },
        {});
      assert(Ok);
    });
    ZygoteExecRequest ExitReq2;
    ExitReq2.Argv = {"/bin/exit_group42"};
    ZygoteResponse ExitResp2 {};
    assert(RequestZygoteExec(SockPath, ExitReq2, ExitResp2));
    ExitThread.join();
    assert(DtorRan);
    assert(ExitResp2.Status == 0 && ExitResp2.ExitCode == 42);
    assert(ExitResp2.ChildPid == static_cast<int32_t>(::getpid()));

    Server.Stop();
    std::printf("  InProcess 5x warm echo avg=%.3f ms\n", InProcTotalMs / 5.0);
  }

  // 9. Verify same-ELF code-cache retention guard (ShouldPreserveZygoteCodeCache).
  {
    ZygoteExecCodeIdentity Base {};
    Base.Valid = true;
    Base.Dev = 1;
    Base.Ino = 12345;
    Base.Size = 65536;
    Base.MTimeSec = 1700000000;
    Base.MTimeNSec = 500;
    Base.EntryRIP = 0x401000;
    Base.CodeWriteGen = 7;
    Base.Is64Bit = true;

    assert(ShouldPreserveZygoteCodeCache(true, Base, Base, 7));
    assert(!ShouldPreserveZygoteCodeCache(false, Base, Base, 7));
    assert(!ShouldPreserveZygoteCodeCache(true, Base, Base, 8));

    auto Mutate = [&](auto Fn) {
      ZygoteExecCodeIdentity Diff = Base;
      Fn(Diff);
      assert(!ShouldPreserveZygoteCodeCache(true, Base, Diff, 7));
    };
    Mutate([](auto& Id) { Id.Valid = false; });
    Mutate([](auto& Id) { Id.Dev = 2; });
    Mutate([](auto& Id) { Id.Ino = 99999; });
    Mutate([](auto& Id) { Id.Size = 65537; });
    Mutate([](auto& Id) { Id.MTimeSec = 1700000001; });
    Mutate([](auto& Id) { Id.MTimeNSec = 501; });
    Mutate([](auto& Id) { Id.CTimeSec = 1; });
    Mutate([](auto& Id) { Id.CTimeNSec = 1; });
    Mutate([](auto& Id) { Id.EntryRIP = 0x402000; });
    Mutate([](auto& Id) { Id.Is64Bit = false; });
  }

  // Zygote control-message cleanup, truncation, malformed cmsg_len, and overflow-safe payload sizing.
  {
    auto IsFdOpen = [](int Fd) -> bool {
      errno = 0;
      return ::fcntl(Fd, F_GETFD) != -1;
    };
    auto IsFdClosed = [](int Fd) -> bool {
      errno = 0;
      return ::fcntl(Fd, F_GETFD) == -1 && errno == EBADF;
    };
    auto MakePipeReads = [](std::size_t Count, std::vector<int>& Reads) {
      Reads.clear();
      for (std::size_t i = 0; i < Count; ++i) {
        int P[2] {-1, -1};
        assert(::pipe2(P, O_CLOEXEC) == 0);
        ::close(P[1]);
        Reads.push_back(P[0]);
      }
    };

    // Malformed cmsg_len < CMSG_LEN(0) must NOT underflow or touch unrelated FDs.
    {
      int Sentinel[2] {-1, -1};
      assert(::pipe2(Sentinel, O_CLOEXEC) == 0);
      alignas(struct cmsghdr) std::uint8_t Buf[64] {};
      struct msghdr Msg {};
      Msg.msg_control = Buf;
      Msg.msg_controllen = sizeof(Buf);
      struct cmsghdr* C = CMSG_FIRSTHDR(&Msg);
      assert(C != nullptr);
      C->cmsg_level = SOL_SOCKET;
      C->cmsg_type = SCM_RIGHTS;
      C->cmsg_len = 0;
      errno = EPROTO;
      CloseAllZygoteControlFds(Msg);
      assert(errno == EPROTO);
      assert(IsFdOpen(Sentinel[0]) && IsFdOpen(Sentinel[1]));
      ::close(Sentinel[0]);
      ::close(Sentinel[1]);
    }

    // Multi-CMSG CloseAllZygoteControlFds: non-FD CMSG + two SCM_RIGHTS CMSGs (4 live FDs).
    {
      std::vector<int> FdsA, FdsB;
      MakePipeReads(2, FdsA);
      MakePipeReads(2, FdsB);
      const std::size_t S0 = CMSG_SPACE(8);
      const std::size_t S1 = CMSG_SPACE(2 * sizeof(int));
      const std::size_t S2 = CMSG_SPACE(2 * sizeof(int));
      alignas(struct cmsghdr) std::uint8_t Buf[256] {};
      assert(S0 + S1 + S2 <= sizeof(Buf));
      struct msghdr Msg {};
      Msg.msg_control = Buf;
      Msg.msg_controllen = S0 + S1 + S2;

      struct cmsghdr* C0 = CMSG_FIRSTHDR(&Msg);
      C0->cmsg_level = SOL_SOCKET;
      C0->cmsg_type = 0x7fff;
      C0->cmsg_len = CMSG_LEN(8);
      struct cmsghdr* C1 = CMSG_NXTHDR(&Msg, C0);
      C1->cmsg_level = SOL_SOCKET;
      C1->cmsg_type = SCM_RIGHTS;
      C1->cmsg_len = CMSG_LEN(2 * sizeof(int));
      std::memcpy(CMSG_DATA(C1), FdsA.data(), 2 * sizeof(int));
      struct cmsghdr* C2 = CMSG_NXTHDR(&Msg, C1);
      C2->cmsg_level = SOL_SOCKET;
      C2->cmsg_type = SCM_RIGHTS;
      C2->cmsg_len = CMSG_LEN(2 * sizeof(int));
      std::memcpy(CMSG_DATA(C2), FdsB.data(), 2 * sizeof(int));

      errno = EILSEQ;
      CloseAllZygoteControlFds(Msg);
      assert(errno == EILSEQ);
      assert(IsFdClosed(FdsA[0]) && IsFdClosed(FdsA[1]));
      assert(IsFdClosed(FdsB[0]) && IsFdClosed(FdsB[1]));
    }

    // ExtractAndCloseZygoteControlFds: MaxFds=2 across 2 CMSGs keeps prefix open, closes overflow.
    {
      std::vector<int> FdsA, FdsB, Extracted;
      MakePipeReads(2, FdsA);
      MakePipeReads(2, FdsB);
      const std::size_t S1 = CMSG_SPACE(2 * sizeof(int));
      const std::size_t S2 = CMSG_SPACE(2 * sizeof(int));
      alignas(struct cmsghdr) std::uint8_t Buf[256] {};
      struct msghdr Msg {};
      Msg.msg_control = Buf;
      Msg.msg_controllen = S1 + S2;
      struct cmsghdr* C1 = CMSG_FIRSTHDR(&Msg);
      C1->cmsg_level = SOL_SOCKET;
      C1->cmsg_type = SCM_RIGHTS;
      C1->cmsg_len = CMSG_LEN(2 * sizeof(int));
      std::memcpy(CMSG_DATA(C1), FdsA.data(), 2 * sizeof(int));
      struct cmsghdr* C2 = CMSG_NXTHDR(&Msg, C1);
      C2->cmsg_level = SOL_SOCKET;
      C2->cmsg_type = SCM_RIGHTS;
      C2->cmsg_len = CMSG_LEN(2 * sizeof(int));
      std::memcpy(CMSG_DATA(C2), FdsB.data(), 2 * sizeof(int));

      bool Truncated = false;
      ExtractAndCloseZygoteControlFds(Msg, 2, Extracted, Truncated);
      assert(Truncated && Extracted.size() == 2);
      assert(Extracted[0] == FdsA[0] && IsFdOpen(Extracted[0]));
      assert(Extracted[1] == FdsA[1] && IsFdOpen(Extracted[1]));
      assert(IsFdClosed(FdsB[0]) && IsFdClosed(FdsB[1]));
      ::close(Extracted[0]);
      ::close(Extracted[1]);
    }

    // ExtractAndCloseZygoteControlFds with MSG_CTRUNC closes all live FDs and leaves OutFds empty.
    {
      std::vector<int> Fds, Extracted;
      MakePipeReads(2, Fds);
      alignas(struct cmsghdr) std::uint8_t Buf[128] {};
      struct msghdr Msg {};
      Msg.msg_flags = MSG_CTRUNC;
      Msg.msg_control = Buf;
      Msg.msg_controllen = CMSG_SPACE(2 * sizeof(int));
      struct cmsghdr* C1 = CMSG_FIRSTHDR(&Msg);
      C1->cmsg_level = SOL_SOCKET;
      C1->cmsg_type = SCM_RIGHTS;
      C1->cmsg_len = CMSG_LEN(2 * sizeof(int));
      std::memcpy(CMSG_DATA(C1), Fds.data(), 2 * sizeof(int));

      bool Truncated = false;
      ExtractAndCloseZygoteControlFds(Msg, 4, Extracted, Truncated);
      assert(Truncated && Extracted.empty());
      assert(IsFdClosed(Fds[0]) && IsFdClosed(Fds[1]));
    }

    // ComputeZygotePayloadSize boundary & overflow rejection.
    {
      std::size_t Total = 0;
      std::vector<std::string> Argv {"ab", "cde"};
      std::vector<std::string> Envp {"K=V"};
      assert(ComputeZygotePayloadSize(4, Argv, Envp, 15, Total) && Total == 15);
      assert(!ComputeZygotePayloadSize(4, Argv, Envp, 14, Total));
      assert(!ComputeZygotePayloadSize(16, {}, {}, 15, Total));
    }
  }

  const double AvgMs =
    std::chrono::duration<double, std::milli>(T1 - T0).count() / static_cast<double>(kRequests - 1);
  std::printf("TestGuestZygote PASS (9x warm echo avg=%.3f ms)\n", AvgMs);
  return 0;
}
