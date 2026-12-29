// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestNuma.h"
#include "Tools/LinuxEmulation/GuestSocketIoctl.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <linux/sockios.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

extern "C" int Wasm64CopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Src == nullptr && Size != 0) {
    return EFAULT;
  }
  if (Size != 0) {
    std::memcpy(Dest, Src, Size);
  }
  return 0;
}

extern "C" int Wasm64CopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Dest == nullptr && Size != 0) {
    return EFAULT;
  }
  if (Size != 0) {
    std::memcpy(Dest, Src, Size);
  }
  return 0;
}

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  // 1. Socket int-pointer ioctls (FIOSETOWN, FIOGETOWN, SIOCSPGRP, SIOCGPGRP, SIOCATMARK)
  int sv[2] {-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

  int pid = static_cast<int>(::getpid());
  assert(WafexGuestSocketIoctl64(&Frame, sv[0], FIOSETOWN, reinterpret_cast<std::uintptr_t>(&pid)) == 0);

  int owner = -1;
  assert(WafexGuestSocketIoctl64(&Frame, sv[0], FIOGETOWN, reinterpret_cast<std::uintptr_t>(&owner)) == 0);
  assert(owner == pid);

  assert(WafexGuestSocketIoctl64(&Frame, sv[0], SIOCSPGRP, reinterpret_cast<std::uintptr_t>(&pid)) == 0);
  int pgrp = -1;
  assert(WafexGuestSocketIoctl64(&Frame, sv[0], SIOCGPGRP, reinterpret_cast<std::uintptr_t>(&pgrp)) == 0);
  assert(pgrp == pid);

  int atmark = -1;
  assert(WafexGuestSocketIoctl64(&Frame, sv[0], SIOCATMARK, reinterpret_cast<std::uintptr_t>(&atmark)) == 0);
  assert(atmark == 0);

  // Faulting FIOSETOWN pointer must return EFAULT rather than crashing
  const auto fault_res = WafexGuestSocketIoctl64(&Frame, sv[0], FIOSETOWN, 0);
  assert(fault_res == static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));

  ::close(sv[0]);
  ::close(sv[1]);

  // 2. Unhandled pointer-bearing ioctl must be rejected with -ENOTTY, including
  // legacy unencoded 0x89xx / 0x54xx ranges, while FIOCLEX (0x5451) forwards.
  constexpr std::uint32_t DummyReadIoctl = _IOR('x', 1, std::uint64_t);
  constexpr std::uint32_t DummyWriteIoctl = _IOW('x', 2, std::uint32_t);
  assert(WafexGuestUnhandledIoctl(&Frame, 0, DummyReadIoctl, 0x1000) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
  assert(WafexGuestUnhandledIoctl(&Frame, 0, DummyWriteIoctl, 0x1000) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
  assert(WafexGuestUnhandledIoctl(&Frame, 0, 0x890B, 0x1000) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));

  int pipefd[2] {-1, -1};
  assert(::pipe(pipefd) == 0);
  assert(WafexGuestUnhandledIoctl(&Frame, pipefd[0], FIOCLEX, 0) == 0);
  ::close(pipefd[0]);
  ::close(pipefd[1]);

  // 3. GuestNuma dual-width (32-bit & 64-bit) get_mempolicy / set_mempolicy / move_pages
  std::int32_t mode32 = -1;
  std::uint32_t mask32[2] {0, 0};
  const auto gm32 = WafexGuestGetMempolicy(
    &Frame, reinterpret_cast<std::uintptr_t>(&mode32),
    reinterpret_cast<std::uintptr_t>(mask32), 65, 0, 0, true);
  assert(gm32 == 0 || gm32 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)));

  std::int32_t mode64 = -1;
  std::uint64_t mask64 = 0;
  const auto gm64 = WafexGuestGetMempolicy(
    &Frame, reinterpret_cast<std::uintptr_t>(&mode64),
    reinterpret_cast<std::uintptr_t>(&mask64), 65, 0, 0, false);
  assert(gm64 == 0 || gm64 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)));

  // Over-limit maxnode must return -EINVAL
  assert(WafexGuestSetMempolicy(&Frame, 0, reinterpret_cast<std::uintptr_t>(mask32), 100000, true) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));

  // move_pages with count=0
  const auto mp0 = WafexGuestMovePages(&Frame, 0, 0, 0, 0, 0, 0, true);
  assert(mp0 == 0 || mp0 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)));

  // Fast-fail checks: over-limit maxnode on mbind/get_mempolicy/migrate_pages, move_pages count/null, unknown socket ioctl.
  assert(WafexGuestMbind(&Frame, 0, 0, 0, 0, 100000, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  assert(WafexGuestGetMempolicy(&Frame, 0, 0, 100000, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  assert(WafexGuestMigratePages(&Frame, 0, 100000, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  assert(WafexGuestMovePages(&Frame, 0, (1ULL << 20) + 1, 0, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOMEM)));
  assert(WafexGuestMovePages(&Frame, 0, 1, 0, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(WafexGuestSocketIoctl64(&Frame, -1, 0x12345678u, 0) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));

  // 4. Null Frame fast-fail checks across GuestNuma entrypoints.
  assert(WafexGuestMbind(nullptr, 0, 0, 0, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(WafexGuestSetMempolicy(nullptr, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(WafexGuestGetMempolicy(nullptr, 0, 0, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(WafexGuestMigratePages(nullptr, 0, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  assert(WafexGuestMovePages(nullptr, 0, 0, 0, 0, 0, 0, false) ==
         static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));

  // 5. Nodemask stack-to-heap boundary: maxnode=1025 (> 1024-bit stack) and exact MaxNumaNodesBits (32768) vs 32769.
  {
    std::array<std::uint32_t, 33> LargeMask32 {};
    const auto gmLarge32 = WafexGuestGetMempolicy(
      &Frame, reinterpret_cast<std::uintptr_t>(&mode32),
      reinterpret_cast<std::uintptr_t>(LargeMask32.data()), 1025, 0, 0, true);
    assert(gmLarge32 == 0 || gmLarge32 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)));

    std::array<std::uint64_t, 17> LargeMask64 {};
    const auto gmLarge64 = WafexGuestGetMempolicy(
      &Frame, reinterpret_cast<std::uintptr_t>(&mode64),
      reinterpret_cast<std::uintptr_t>(LargeMask64.data()), 1025, 0, 0, false);
    assert(gmLarge64 == 0 || gmLarge64 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)));

    assert(WafexGuestGetMempolicy(&Frame, 0, 0, 4096ULL * 8ULL + 1, 0, 0, false) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL)));
  }

  // 6. move_pages stack boundary (count=16) and heap fallback (count=17) for 32-bit and 64-bit.
  {
    std::array<std::uint32_t, 17> Pages32 {};
    std::array<std::uint64_t, 17> Pages64 {};
    std::array<std::int32_t, 17> Status {};
    const auto mpStack32 = WafexGuestMovePages(
      &Frame, 0, 16, reinterpret_cast<std::uintptr_t>(Pages32.data()), 0,
      reinterpret_cast<std::uintptr_t>(Status.data()), 0, true);
    assert(mpStack32 == 0 || mpStack32 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)) ||
           mpStack32 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));

    const auto mpHeap64 = WafexGuestMovePages(
      &Frame, 0, 17, reinterpret_cast<std::uintptr_t>(Pages64.data()), 0,
      reinterpret_cast<std::uintptr_t>(Status.data()), 0, false);
    assert(mpHeap64 == 0 || mpHeap64 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOSYS)) ||
           mpHeap64 == static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
  }

  // 7. GuestSocketIoctl boundary tests: null Frame, SIOCOUTQ/TIOCOUTQ, EFAULT/EBADF, FIONCLEX, 0x54xx/0x89xx edges.
  {
    assert(WafexGuestSocketIoctl64(nullptr, 0, SIOCOUTQ, 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
    assert(WafexGuestUnhandledIoctl(nullptr, 0, FIOCLEX, 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));

    int sock[2] {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sock) == 0);
    int outq = -1;
    assert(WafexGuestSocketIoctl64(&Frame, sock[0], SIOCOUTQ, reinterpret_cast<std::uintptr_t>(&outq)) == 0);
    assert(outq == 0);
    assert(WafexGuestSocketIoctl64(&Frame, sock[0], SIOCOUTQ, 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
    assert(WafexGuestSocketIoctl64(&Frame, sock[0], SIOCATMARK, 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT)));
    assert(WafexGuestSocketIoctl64(&Frame, -1, FIOSETOWN, reinterpret_cast<std::uintptr_t>(&outq)) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(EBADF)));
    ::close(sock[0]);
    ::close(sock[1]);

    int pfd[2] {-1, -1};
    assert(::pipe(pfd) == 0);
    assert(WafexGuestUnhandledIoctl(&Frame, pfd[0], FIONCLEX, 0) == 0);
    ::close(pfd[0]);
    ::close(pfd[1]);

    assert(WafexGuestUnhandledIoctl(&Frame, 0, 0x5400, 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
    assert(WafexGuestUnhandledIoctl(&Frame, 0, 0x54FF, 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
    assert(WafexGuestUnhandledIoctl(&Frame, 0, 0x8900, 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
    assert(WafexGuestUnhandledIoctl(&Frame, 0, 0x89FF, 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
    assert(WafexGuestUnhandledIoctl(&Frame, 0, _IOC(_IOC_NONE, 'x', 1, 4), 0) ==
           static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY)));
  }

  // 8. GuestReadlink, GuestWorkingDirectory, and GuestPathAt stack PATH_MAX fast-path checks.
  {
    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    const auto ReadFileStr = [](const std::string& Path) {
      FILE* FP = std::fopen(Path.c_str(), "rb");
      assert(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };

    const std::string ReadlinkSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestReadlink.cpp");
    assert(ReadlinkSrc.find("char StackBuffer[PATH_MAX];") != std::string::npos);
    assert(ReadlinkSrc.find("std::malloc") == std::string::npos);

    const std::string WorkingDirSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestWorkingDirectory.cpp");
    assert(WorkingDirSrc.find("std::array<char, PATH_MAX> HostPath {};") != std::string::npos);
    assert(WorkingDirSrc.find("std::malloc") == std::string::npos);
    assert(WorkingDirSrc.find("std::vector") == std::string::npos);

    const std::string PathAtSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestPathAt.cpp");
    assert(PathAtSrc.find("char HostPath[PATH_MAX];") != std::string::npos);
    assert(PathAtSrc.find("char FirstHostPath[PATH_MAX];") != std::string::npos);
    assert(PathAtSrc.find("std::malloc") == std::string::npos);
    assert(PathAtSrc.find("std::vector") == std::string::npos);
  }

  // 9. GuestNuma exact Maxnode / MaxMovePagesCount boundaries & GuestSocketIoctl64 / UnhandledIoctl edge cases.
  {
    constexpr std::uint64_t OverMaxnode = 4096ULL * 8ULL + 1ULL;
    constexpr std::uint64_t OverMovePages = (1ULL << 20) + 1ULL;
    const auto EInval = static_cast<std::uint64_t>(-static_cast<std::int64_t>(EINVAL));
    const auto EFault = static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT));
    const auto ENoMem = static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOMEM));
    const auto EBadf = static_cast<std::uint64_t>(-static_cast<std::int64_t>(EBADF));
    const auto ENotty = static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY));

    assert(WafexGuestMbind(&Frame, 0, 0, 0, 0, OverMaxnode, 0, false) == EInval);
    assert(WafexGuestSetMempolicy(&Frame, 0, 0, OverMaxnode, false) == EInval);
    assert(WafexGuestGetMempolicy(&Frame, 0, 0, OverMaxnode, 0, 0, false) == EInval);
    assert(WafexGuestMigratePages(nullptr, 0, 0, 0, 0, false) == EFault);
    assert(WafexGuestMigratePages(&Frame, 0, OverMaxnode, 0, 0, false) == EInval);
    assert(WafexGuestMovePages(nullptr, 0, 0, 0, 0, 0, 0, false) == EFault);
    assert(WafexGuestMovePages(&Frame, 0, OverMovePages, 0, 0, 0, 0, false) == ENoMem);
    assert(WafexGuestMovePages(&Frame, 0, 1, 0, 0, 0, 0, false) == EFault);

    assert(WafexGuestSocketIoctl64(nullptr, 0, SIOCOUTQ, 0) == EFault);
    assert(WafexGuestSocketIoctl64(&Frame, -1, SIOCOUTQ, 0) == EBadf);
    assert(WafexGuestSocketIoctl64(&Frame, -1, 0x12345678U, 0) == ENotty);
    assert(WafexGuestUnhandledIoctl(nullptr, 0, FIOCLEX, 0) == EFault);
    assert(WafexGuestUnhandledIoctl(&Frame, 0, 0x5401U, 0) == ENotty);
  }

  // 10. GuestSocketIoctl64 pointer-wraparound, SIOCGIF* rejection, and SIOCSPGRP/SIOCGPGRP round-trip.
  {
    const auto EFault = static_cast<std::uint64_t>(-static_cast<std::int64_t>(EFAULT));
    const auto ENotty = static_cast<std::uint64_t>(-static_cast<std::int64_t>(ENOTTY));
    int sock[2] {-1, -1};
    assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, sock) == 0);

    const std::uint64_t WrapArg = static_cast<std::uint64_t>(UINTPTR_MAX) - 1ULL;
    assert(WafexGuestSocketIoctl64(&Frame, sock[0], SIOCOUTQ, WrapArg) == EFault);
    assert(WafexGuestSocketIoctl64(&Frame, sock[0], SIOCSPGRP, WrapArg) == EFault);

    for (const std::uint32_t IfCmd : {0x8912U /* SIOCGIFCONF */, 0x8913U /* SIOCGIFFLAGS */,
                                      0x8915U /* SIOCGIFADDR */, 0x8921U /* SIOCGIFMTU */}) {
      assert(WafexGuestSocketIoctl64(&Frame, sock[0], IfCmd, 0) == ENotty);
      assert(WafexGuestUnhandledIoctl(&Frame, sock[0], IfCmd, 0) == ENotty);
    }

    int pgrp = 0;
    assert(WafexGuestSocketIoctl64(&Frame, sock[0], SIOCSPGRP, reinterpret_cast<std::uintptr_t>(&pgrp)) == 0);
    int out_pgrp = -1;
    assert(WafexGuestSocketIoctl64(&Frame, sock[0], SIOCGPGRP, reinterpret_cast<std::uintptr_t>(&out_pgrp)) == 0);
    assert(out_pgrp == 0);

    ::close(sock[0]);
    ::close(sock[1]);
  }

  // 11. GuestIoctl CopyFromGuest/CopyToGuest guard address wraparound and FIONBIO/FIOASYNC skip redundant fcntl on valid copy.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream In(RepoRoot / "Source/Tools/LinuxEmulation/GuestIoctl.cpp");
    assert(In.is_open());
    const std::string IoctlSrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    assert(IoctlSrc.find("ValidateGuestRange(") == std::string::npos);
    assert(IoctlSrc.find("Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address") != std::string::npos);
    const auto FionbioPos = IoctlSrc.find("case FIONBIO:");
    assert(FionbioPos != std::string::npos);
    const auto FionbioBody = IoctlSrc.substr(FionbioPos, 350);
    assert(FionbioBody.find("if (!CopyFromGuest(Frame, GuestArgument, &FlagValue, sizeof(FlagValue)))") != std::string::npos);
    assert(FionbioBody.find("::fcntl(FD, F_GETFD)") != std::string::npos);
    assert(IoctlSrc.find("ErrorResult(errno)") == std::string::npos);
    assert(IoctlSrc.find("return ErrnoResult();") != std::string::npos);
  }

  // 12. GuestSocketOptions clears errno and never returns raw ErrorResult(errno).
  {
    const auto SockOptRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream SockOptIn(SockOptRoot / "Source/Tools/LinuxEmulation/GuestSocketOptions.cpp");
    assert(SockOptIn.is_open());
    const std::string SockOptSrc((std::istreambuf_iterator<char>(SockOptIn)), std::istreambuf_iterator<char>());
    assert(SockOptSrc.find("ErrorResult(errno)") == std::string::npos);
    assert(SockOptSrc.find("return ErrnoResult();") != std::string::npos);
    assert(SockOptSrc.find("errno = 0;\n  if (::setsockopt(FD, Level, HostOption, Optval, HostOptlen) < 0)") != std::string::npos);
    assert(SockOptSrc.find("errno = 0;\n  if (::getsockopt(FD, Level, HostOption, HostOptval, &HostOptlen) < 0)") != std::string::npos);
  }

  std::printf("TestGuestNumaIoctl: all pass\n");
  return 0;
}
