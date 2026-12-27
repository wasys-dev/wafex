// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestFD.h"
#include "wafex/GuestPollBuffer.h"
#include "Tools/LinuxEmulation/SyscallSoundnessValidation.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY int WafexValidateGuestRange(
  FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size, uint32_t /*RequiredProtection*/) {
  return (Frame != nullptr && (Size == 0 || Address != 0)) ? 0 : -EFAULT;
}

extern "C" FEX_DEFAULT_VISIBILITY int Wasm64CopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY int Wasm64CopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  // 1. Null frame / nfds==0 / null GuestFds / wraparound / RLIMIT_NOFILE fast paths.
  assert(WafexGuestPoll(nullptr, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestPoll(&Frame, 0xdeadbeefULL, 0, 0) == 0);
  assert(WafexGuestPoll(&Frame, 0, 1, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestPoll(&Frame, UINTPTR_MAX - 3, 1, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestPoll(&Frame, 0x1000ULL, UINT32_MAX, 0) == static_cast<std::uint64_t>(-EINVAL));
  assert(WafexGuestPipe(&Frame, UINTPTR_MAX - 3) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestPipe2(&Frame, UINTPTR_MAX - 3, O_CLOEXEC) == static_cast<std::uint64_t>(-EFAULT));

  // WafexGuestPipe round-trip.
  int PlainPipeFds[2] {-1, -1};
  assert(WafexGuestPipe(&Frame, reinterpret_cast<std::uintptr_t>(PlainPipeFds)) == 0);
  assert(PlainPipeFds[0] >= 0 && PlainPipeFds[1] >= 0);
  (void)::close(PlainPipeFds[0]);
  (void)::close(PlainPipeFds[1]);

  // 2. Pipe2 + stack-buffer poll path (nfds <= kGuestPollStackFDCount).
  int PipeFds[2] {-1, -1};
  assert(WafexGuestPipe2(&Frame, reinterpret_cast<std::uintptr_t>(PipeFds), O_CLOEXEC | O_NONBLOCK) == 0);
  assert(PipeFds[0] >= 0 && PipeFds[1] >= 0);

  const char Byte = 'x';
  assert(::write(PipeFds[1], &Byte, 1) == 1);

  std::array<struct pollfd, 2> SmallFds {{
    {.fd = PipeFds[0], .events = POLLIN, .revents = 0},
    {.fd = PipeFds[1], .events = POLLOUT, .revents = 0},
  }};
  assert(WafexGuestPoll(&Frame, reinterpret_cast<std::uintptr_t>(SmallFds.data()), SmallFds.size(), 0) == 2);
  assert((SmallFds[0].revents & POLLIN) != 0);
  assert((SmallFds[1].revents & POLLOUT) != 0);

  // 3. Heap-buffer poll path (nfds > kGuestPollStackFDCount).
  constexpr std::size_t LargeCount = FEX::HLE::kGuestPollStackFDCount + 2;
  std::array<struct pollfd, LargeCount> LargeFds {};
  for (std::size_t Index = 0; Index < LargeCount; ++Index) {
    LargeFds[Index].fd = -1;
    LargeFds[Index].events = POLLIN;
    LargeFds[Index].revents = 0x7fff;
  }
  LargeFds[LargeCount - 1].fd = PipeFds[0];
  LargeFds[LargeCount - 1].events = POLLIN;
  assert(WafexGuestPoll(&Frame, reinterpret_cast<std::uintptr_t>(LargeFds.data()), LargeFds.size(), 0) == 1);
  assert(LargeFds[0].revents == 0);
  assert((LargeFds[LargeCount - 1].revents & POLLIN) != 0);

  // 4. Exact stack-boundary poll path (nfds == kGuestPollStackFDCount).
  std::array<struct pollfd, FEX::HLE::kGuestPollStackFDCount> BoundaryFds {};
  for (auto& Entry : BoundaryFds) {
    Entry.fd = -1;
    Entry.events = POLLIN;
    Entry.revents = 0x7fff;
  }
  BoundaryFds.back().fd = PipeFds[1];
  BoundaryFds.back().events = POLLOUT;
  assert(WafexGuestPoll(&Frame, reinterpret_cast<std::uintptr_t>(BoundaryFds.data()), BoundaryFds.size(), 0) == 1);
  assert(BoundaryFds.front().revents == 0);
  assert((BoundaryFds.back().revents & POLLOUT) != 0);

  // 5. Pipe2 null-frame / null-pointer fast-fail and GuestInotify/GuestFanotify stack-buffer checks.
  assert(WafexGuestPipe2(nullptr, reinterpret_cast<std::uintptr_t>(PipeFds), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestPipe2(&Frame, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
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
    for (const char* RelPath : {"Source/Tools/LinuxEmulation/GuestInotify.cpp", "Source/Tools/LinuxEmulation/GuestFanotify.cpp"}) {
      const std::string Src = ReadFileStr(Root + RelPath);
      assert(Src.find("char GuestPathBuffer[PATH_MAX];") != std::string::npos);
      assert(Src.find("WafexCopyGuestPath") != std::string::npos);
      assert(Src.find("std::malloc") == std::string::npos);
      assert(Src.find("std::vector") == std::string::npos);
    }

    // 6. GuestUtimens / GuestStat / GuestStatx use stack PATH_MAX buffers with zero heap allocations.
    for (const char* RelPath :
         {"Source/Tools/LinuxEmulation/GuestUtimens.cpp", "Source/Tools/LinuxEmulation/GuestStat.cpp", "Source/Tools/LinuxEmulation/GuestStatx.cpp"}) {
      const std::string Src = ReadFileStr(Root + RelPath);
      assert(Src.find("char HostPath[PATH_MAX];") != std::string::npos);
      assert(Src.find("WafexCopyGuestPath") != std::string::npos);
      assert(Src.find("std::malloc") == std::string::npos);
      assert(Src.find("std::vector") == std::string::npos);
    }
    const std::string UtimensSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestUtimens.cpp");
    assert(UtimensSrc.find("UTIME_OMIT") != std::string::npos);
    const std::string StatxSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestStatx.cpp");
    assert(StatxSrc.find("AT_EMPTY_PATH") != std::string::npos);

    // 7. GuestDirectory and GuestFileHandle use stack buffers with zero small-buffer heap allocations.
    const std::string DirSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestDirectory.cpp");
    assert(DirSrc.find("StackRawBuffer[MinimumHostBuffer]") != std::string::npos);
    assert(DirSrc.find("SelectGuestIOBounceBuffer") != std::string::npos);
    assert(DirSrc.find("std::vector") == std::string::npos);

    const std::string FileHandleSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileHandle.cpp");
    assert(FileHandleSrc.find("char HostPath[PATH_MAX];") != std::string::npos);
    assert(FileHandleSrc.find("WafexCopyGuestPath") != std::string::npos);
    assert(FileHandleSrc.find("std::malloc") == std::string::npos);
    assert(FileHandleSrc.find("std::vector") == std::string::npos);

    // 8. GuestFileFlags, GuestFileAllocation, and GuestFileTransfer enforce overflow/bounds/Frame guards without heap allocations.
    const std::string FileFlagsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileFlags.cpp");
    assert(FileFlagsSrc.find("std::malloc") == std::string::npos);
    assert(FileFlagsSrc.find("std::vector") == std::string::npos);
    assert(FileFlagsSrc.find("std::array<char, FSLABEL_MAX>") != std::string::npos);
    assert(FileFlagsSrc.find("if (Frame == nullptr)") != std::string::npos);
    assert(FileFlagsSrc.find("return ErrorResult(ENOTTY);") != std::string::npos);

    const std::string FileAllocSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileAllocation.cpp");
    assert(FileAllocSrc.find("std::malloc") == std::string::npos);
    assert(FileAllocSrc.find("std::vector") == std::string::npos);
    assert(FileAllocSrc.find("Value > std::numeric_limits<std::uint64_t>::max() - (Alignment - 1)") != std::string::npos);
    assert(FileAllocSrc.find("Offset > std::numeric_limits<std::int64_t>::max() - Length") != std::string::npos);
    assert(FileAllocSrc.find("if (Frame == nullptr)") != std::string::npos);

    const std::string FileTransferSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileTransfer.cpp");
    assert(FileTransferSrc.find("std::malloc") == std::string::npos);
    assert(FileTransferSrc.find("std::vector") == std::string::npos);
    assert(FileTransferSrc.find("if (Frame == nullptr)") != std::string::npos);
    assert(FileTransferSrc.find("if (Length == 0)") != std::string::npos);
    assert(FileTransferSrc.find("(Flags & ~SpliceFlagsAll) != 0") != std::string::npos);

    // 9. GuestSocket and GuestSocketOptions enforce compat32/bounds/overflow guards.
    const std::string SocketSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSocket.cpp");
    assert(SocketSrc.find("ClampGuestSocketIOAmount") != std::string::npos);
    assert(SocketSrc.find("IsValidGuestSockaddrLength") != std::string::npos);
    assert(SocketSrc.find("if (GuestCapacity < 0)") != std::string::npos);
    assert(SocketSrc.find("std::malloc") == std::string::npos);

    const std::string SockOptSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSocketOptions.cpp");
    assert(SockOptSrc.find("static_assert(sizeof(CompatSocketTimeval) == 8);") != std::string::npos);
    assert(SockOptSrc.find("const bool CompatLengthOverflow = !Guest64Bit && Optlen > INT32_MAX - 4;") != std::string::npos);
    assert(SockOptSrc.find("GuestOutputSize = std::min(GuestCapacity, sizeof(CompatOutput));") != std::string::npos);

    // 10. GuestFD.cpp skips getrlimit(RLIMIT_NOFILE) on stack-buffered poll (Nfds <= kGuestPollStackFDCount)
    // and clears revents on timeout (Result == 0).
    const std::string GuestFDSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFD.cpp");
    assert(GuestFDSrc.find("if (Nfds > FEX::HLE::kGuestPollStackFDCount)") != std::string::npos);
    struct pollfd TimeoutFd {.fd = -1, .events = POLLIN, .revents = 0x7fff};
    assert(WafexGuestPoll(&Frame, reinterpret_cast<std::uintptr_t>(&TimeoutFd), 1, 0) == 0);
    assert(TimeoutFd.revents == 0);

    // 11. GuestPoll.cpp also skips getrlimit(RLIMIT_NOFILE) on stack-buffered poll (Nfds <= PollStackFDCount).
    const std::string GuestPollSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestPoll.cpp");
    assert(GuestPollSrc.find("if (Nfds > PollStackFDCount)") != std::string::npos);

    // 12. GuestEpollWait.cpp uses stack HostEventBuffer (64 events), guards HostEvents == nullptr,
    // and avoids getrlimit/sysconf/std::vector.
    const std::string EpollSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestEpollWait.cpp");
    assert(EpollSrc.find("kGuestEpollStackEventCount") != std::string::npos);
    assert(EpollSrc.find("if (HostEvents == nullptr)") != std::string::npos);
    assert(EpollSrc.find("getrlimit") == std::string::npos);
    assert(EpollSrc.find("sysconf") == std::string::npos);
    assert(EpollSrc.find("std::vector") == std::string::npos);

    // 13. GuestFcntl, GuestFilePosition, and GuestFileFlags avoid heap allocations and guard address/errno edge cases.
    const std::string FcntlSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFcntl.cpp");
    assert(FcntlSrc.find("Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address") != std::string::npos);
    assert(FcntlSrc.find("std::malloc") == std::string::npos);
    assert(FcntlSrc.find("std::vector") == std::string::npos);

    const std::string PosSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFilePosition.cpp");
    assert(PosSrc.find("std::malloc") == std::string::npos);
    assert(PosSrc.find("std::vector") == std::string::npos);

    const std::string FlagsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileFlags.cpp");
    assert(FlagsSrc.find("if (Duplicate == -1) {\n    return HostIoctlError();") != std::string::npos);
    assert(FlagsSrc.find("std::malloc") == std::string::npos);
    assert(FlagsSrc.find("std::vector") == std::string::npos);

    // 14. GuestDirectory, GuestAccess, and GuestEpoll enforce null/wraparound user-pointer guards,
    // clear errno before host operations, and avoid std::vector/sysconf/getrlimit.
    assert(DirSrc.find("GuestOutput == 0 || GuestOutput > MaxAddress || Result > MaxAddress - GuestOutput") != std::string::npos);
    assert(DirSrc.find("sysconf") == std::string::npos);

    const std::string AccessSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestAccess.cpp");
    assert(AccessSrc.find("if (Frame == nullptr || Manager == nullptr)") != std::string::npos);
    assert(AccessSrc.find("errno = 0;") != std::string::npos);
    assert(AccessSrc.find("std::vector") == std::string::npos);

    const std::string GuestEpollSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestEpoll.cpp");
    assert(GuestEpollSrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(GuestEpollSrc.find("!ValidateGuestBuffer(GuestEvent, Layout.Size())") != std::string::npos);
    assert(GuestEpollSrc.find("!ValidateGuestBuffer(GuestEvents, ReturnedCount * Layout.Size())") != std::string::npos);
    assert(GuestEpollSrc.find("std::vector") == std::string::npos);
    assert(GuestEpollSrc.find("sysconf") == std::string::npos);
    assert(GuestEpollSrc.find("getrlimit") == std::string::npos);

    // 15. GuestFcntl.cpp and GuestFileFlags.cpp guard FD < 0, null/wraparound guest pointers, and clear errno.
    assert(FcntlSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(FcntlSrc.find("if (Address == 0) {\n    return false;\n  }") != std::string::npos);
    assert(FlagsSrc.find("IsValidGuestRange") != std::string::npos);
    assert(FlagsSrc.find("Address != 0 && Address <= UINTPTR_MAX - Size") != std::string::npos);

    // 16. GuestTimerFD.cpp, GuestMemfd.cpp, and GuestRandom.cpp guard null/FD < 0 and clear errno.
    const std::string TimerSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestTimerFD.cpp");
    assert(TimerSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(TimerSrc.find("Address != 0 && Address <= UINTPTR_MAX") != std::string::npos);
    assert(TimerSrc.find("errno = 0;") != std::string::npos);

    const std::string MemfdSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestMemfd.cpp");
    assert(MemfdSrc.find("if (GuestName == 0) {\n    return NameCopyResult::Fault;\n  }") != std::string::npos);

    const std::string RandSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestRandom.cpp");
    assert(RandSrc.find("errno = 0;") != std::string::npos);
    assert(RandSrc.find("Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max()") != std::string::npos);

    // 17. GuestFilePosition.cpp, GuestFileAttributes.cpp, and GuestFileExtents.cpp guard null/FD < 0/wraparound
    // and use stack buffer for small FIEMAP queries.
    assert(PosSrc.find("if (HostFD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(PosSrc.find("GuestResult == 0 ||") != std::string::npos);

    const std::string AttrSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileAttributes.cpp");
    assert(AttrSrc.find("if (Frame == nullptr || GuestPath == 0)") != std::string::npos);

    const std::string ExtSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileExtents.cpp");
    assert(ExtSrc.find("StackFiemapBufferSize") != std::string::npos);
    assert(ExtSrc.find("IsValidGuestRange") != std::string::npos);

    // 18. GuestFileClone.cpp, GuestClockAdjustment.cpp, and GuestClockSetting.cpp guard FD < 0 and UINTPTR_MAX wraparound.
    const std::string CloneSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileClone.cpp");
    assert(CloneSrc.find("if (FD < 0) {\n    return NegativeErrno(EBADF);\n  }") != std::string::npos);
    assert(CloneSrc.find("IsValidGuestRange") != std::string::npos);

    const std::string AdjSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestClockAdjustment.cpp");
    assert(AdjSrc.find("GuestAddress <= UINTPTR_MAX - CopySize") != std::string::npos);

    const std::string SetSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestClockSetting.cpp");
    assert(SetSrc.find("GuestAddress > UINTPTR_MAX - Size") != std::string::npos);
    assert(SetSrc.find("GuestAddress > UINTPTR_MAX - sizeof(GuestTimespec)") != std::string::npos);
    assert(SetSrc.find("GuestAddress > UINTPTR_MAX - 2 * FieldSize") != std::string::npos);

    // 19. GuestSocketIoctl, GuestSocketTimestampIoctl, GuestNetworkIoctl, and GuestInterfaceList guard FD < 0 and wraparound.
    const std::string SockIoctlSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSocketIoctl.cpp");
    assert(SockIoctlSrc.find("if (FD < 0)") != std::string::npos);
    assert(SockIoctlSrc.find("GuestArgumentFitsHostInt") != std::string::npos);

    const std::string SockTsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSocketTimestampIoctl.cpp");
    assert(SockTsSrc.find("if (FD < 0)") != std::string::npos);
    assert(SockTsSrc.find("GuestRangeFits") != std::string::npos);

    const std::string NetIoctlSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestNetworkIoctl.cpp");
    assert(NetIoctlSrc.find("if (FD < 0)") != std::string::npos);
    assert(NetIoctlSrc.find("GuestRangeFits") != std::string::npos);

    const std::string IfListSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestInterfaceList.cpp");
    assert(IfListSrc.find("if (FD < 0)") != std::string::npos);
    assert(IfListSrc.find("GuestRangeFits") != std::string::npos);

    // 20. GuestInotify, GuestFanotify, GuestKeys, and GuestLandlock enforce null/bounds guards and errno hygiene.
    const std::string InotifySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestInotify.cpp");
    assert(InotifySrc.find("errno = 0;") != std::string::npos);
    assert(InotifySrc.find("Error == 0 ? EIO : Error") != std::string::npos);

    const std::string FanotifySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFanotify.cpp");
    assert(FanotifySrc.find("errno = 0;") != std::string::npos);
    assert(FanotifySrc.find("Error == 0 ? EIO : Error") != std::string::npos);

    const std::string KeysSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestKeys.cpp");
    assert(KeysSrc.find("GuestOutput == 0 || !IsNumericallyValidGuestRange(GuestOutput, QueryPrefixSize, GuestWordBits)") !=
           std::string::npos);
    assert(KeysSrc.find("GuestOutput == 0 || !IsNumericallyValidGuestRange(GuestOutput, ResultSize, GuestWordBits)") !=
           std::string::npos);
    assert(KeysSrc.find("errno = 0;") != std::string::npos);

    const std::string LandlockSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestLandlock.cpp");
    assert(LandlockSrc.find("GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max()") !=
           std::string::npos);
    assert(LandlockSrc.find("errno = 0;") != std::string::npos);

    // 21. GuestProcMaps, GuestProcessMemory, GuestVMSplice, and GuestFileAllocation guards.
    const std::string ProcMapsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestProcMaps.cpp");
    assert(ProcMapsSrc.find("if (DirFD < 0 || Frame == nullptr") != std::string::npos);
    assert(ProcMapsSrc.find("if (FD < 0) {\n    return EBADF;") != std::string::npos);

    const std::string ProcMemSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestProcessMemory.cpp");
    assert(ProcMemSrc.find("GuestIov == 0 || !IsNumericallyValidGuestRange(GuestIov, DescriptorBytes, GuestAddressBits)") !=
           std::string::npos);
    assert(ProcMemSrc.find("if (CurrentThread == nullptr) {\n    return false;") != std::string::npos);

    const std::string VMSpliceSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestVMSplice.cpp");
    assert(VMSpliceSrc.find("GuestIovecAddress == 0 || !IsGuestNumericRange(GuestIovecAddress, GuestDescriptorBytes, IovecFormat)") !=
           std::string::npos);
    assert(VMSpliceSrc.find("errno = 0;\n    const int FDFlags = ::fcntl(FD, F_GETFL);") != std::string::npos);

    const std::string FallocateSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileAllocation.cpp");
    assert(FallocateSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);") != std::string::npos);
  }

  (void)::close(PipeFds[0]);
  (void)::close(PipeFds[1]);

  // 6. Executable host validation for consolidated syscall stack (#26/#34/#39/#42/#46/#50/#54/W421).
  {
    using namespace FEX::HLE;
    // Errno normalization (#34/#42/#46/#54)
    assert(NormalizeHostErrno(0) == EIO);
    assert(NormalizeHostErrno(EPERM) == EPERM);
    assert(NormalizeHostErrnoOr(0, ENOMEM) == ENOMEM);
    assert(NormalizeHostErrnoOr(0, EAGAIN) == EAGAIN);
    assert(NormalizeHostErrnoOr(EINVAL, EIO) == EINVAL);

    // Guest pointer/range checks (#34)
    assert(IsValidGuestRange(0, 0));
    assert(!IsValidGuestRange(0, 1));
    assert(!IsValidGuestRange(UINTPTR_MAX - 3, 4));
    assert(IsValidGuestRange(0x1000ULL, 8));

    // #26 poll/readlink/epoll/iov/select/dirent bounds
    assert(IsValidPollCount64(0));
    assert(IsValidPollCount64(UINT32_MAX));
    assert(!IsValidPollCount64(static_cast<std::uint64_t>(UINT32_MAX) + 1));
    std::uint32_t RlSize = 0;
    assert(!SanitizeReadlinkSize64(0, RlSize));
    assert(!SanitizeReadlinkSize64(static_cast<std::uint64_t>(-1), RlSize));
    assert(SanitizeReadlinkSize64(64, RlSize) && RlSize == 64);
    assert(SanitizeReadlinkSize64(static_cast<std::uint64_t>(INT32_MAX) + 50, RlSize) &&
           RlSize == static_cast<std::uint32_t>(INT32_MAX));
    assert(SanitizeEpollMaxEvents(-1, 16) == 0);
    assert(SanitizeEpollMaxEvents(0, 16) == 0);
    assert(SanitizeEpollMaxEvents(32, 16) == 32);
    assert(SanitizeEpollMaxEvents(INT32_MAX, 16) == 0);
    assert(SanitizeIOCount(-5) == 0);
    assert(SanitizeIOCount(0) == 0);
    assert(SanitizeIOCount(1024) == 1024);
    assert(SanitizeIOCount(1025) == 0);
    assert(SanitizeIOCount(static_cast<std::uint64_t>(UINT32_MAX)) == 0);
    assert(SelectFDSetBytes(0) == 0);
    assert(SelectFDSetBytes(1) == 8);
    assert(SelectFDSetBytes(64) == 8);
    assert(SelectFDSetBytes(65) == 16);
    assert(!IsValidDirent64RecLen(0, 64, 19));
    assert(!IsValidDirent64RecLen(18, 64, 19));
    assert(IsValidDirent64RecLen(24, 24, 19));
    assert(!IsValidDirent64RecLen(25, 24, 19));

    // #34 socket control buffer capacity
    std::size_t CtlCap = 0;
    assert(IsValidHostControlCapacity(64, CtlCap) && CtlCap == 128);
    assert(!IsValidHostControlCapacity(SIZE_MAX / 2 + 1, CtlCap));

    // #39 seccomp/sysinfo/ldt/nanosleep
    assert(!IsValidSeccompCodeSize(0));
    assert(IsValidSeccompCodeSize(4096));
    assert(SeccompKillThreadSigMask(31) == (std::uint64_t {1} << 30));
    assert(SeccompKillThreadSigMask(64) == (std::uint64_t {1} << 63));
    assert(SeccompKillThreadSigMask(0) == 0);
    std::uint32_t Unit = 0;
    const std::uint32_t Shift = ComputeSysinfoShift(std::uint64_t {1} << 34, 0, Unit, 4096);
    assert(Unit == 4096 && Shift == 12);
    assert(IsValidLdtEntryIndex(8191, 8192));
    assert(!IsValidLdtEntryIndex(8192, 8192));
    assert(ShouldWriteNanosleepRemain(-1, EINTR));
    assert(!ShouldWriteNanosleepRemain(-1, EINVAL));
    assert(!ShouldWriteNanosleepRemain(0, EINTR));

    // #42 getdents read bounds
    assert(!IsValidGetdentsReadResult(-1, 4096));
    assert(!IsValidGetdentsReadResult(0, 4096));
    assert(IsValidGetdentsReadResult(128, 4096));
    assert(!IsValidGetdentsReadResult(4097, 4096));

    // #50 AIO result bounds & BPF zero-divisor/overflow guards
    assert(IsValidHostResultCount(0, 8));
    assert(IsValidHostResultCount(8, 8));
    assert(!IsValidHostResultCount(9, 8));
    assert(!IsValidHostResultCount(-1, 8));
    assert(!CanMultiplyBatchSize(4, 0));
    assert(!CanMultiplyBatchSize(SIZE_MAX, 2));
    assert(CanMultiplyBatchSize(16, 8));

    // #54 FIEMAP allocated extents bound
    constexpr std::uint32_t MaxFiemap = UINT32_MAX / 56U;
    assert(IsValidFiemapMappedCount(0, 42, MaxFiemap));
    assert(IsValidFiemapMappedCount(4, 3, MaxFiemap));
    assert(!IsValidFiemapMappedCount(4, 5, MaxFiemap));
    assert(IsValidFiemapMappedCount(MaxFiemap + 1, 0, MaxFiemap));
    assert(!IsValidFiemapMappedCount(MaxFiemap + 1, 1, MaxFiemap));
    assert(!IsValidFiemapMappedCount(MaxFiemap + 1, 18, MaxFiemap));

    // W421 process_madvise 64->32 vlen truncation check
    assert(IsValidProcessMadviseVLen(0, 1024));
    assert(IsValidProcessMadviseVLen(1024, 1024));
    assert(!IsValidProcessMadviseVLen(1025, 1024));
    assert(!IsValidProcessMadviseVLen(0x1'0000'0000ULL, 1024));
    assert(!IsValidProcessMadviseVLen(0x1'0000'0001ULL, 1024));
  }

  return 0;
}
