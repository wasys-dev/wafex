// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "Tools/LinuxEmulation/GuestMessage.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "../ThunkLibs/libz/GzipStream.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;

int ValidateWasmCopyFromGuestRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size) noexcept {
  return (Frame != nullptr && (Size == 0 || Address != 0)) ? 0 : EFAULT;
}

int ValidateWasmCopyToGuestRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size) noexcept {
  return (Frame != nullptr && (Size == 0 || Address != 0)) ? 0 : EFAULT;
}
} // namespace FEXCore::CPU

void WafexSyncSharedMappingsForIpcSend(FEXCore::Core::CpuStateFrame* /*Frame*/) noexcept {}
void WafexRefreshSharedMappingsAfterIpcRecv(FEXCore::Core::CpuStateFrame* /*Frame*/) noexcept {}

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

  int Sockets[2] {-1, -1};
  assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, Sockets) == 0);
  int PipeFds[2] {-1, -1};
  assert(::pipe2(PipeFds, O_CLOEXEC) == 0);

  // Send 64-byte payload + 1 SCM_RIGHTS FD using stack buffers in both
  // PrepareSendMessage and PrepareReceiveMessage.
  std::array<std::byte, 64> SendPayload {};
  SendPayload[0] = std::byte {0x42};
  SendPayload[63] = std::byte {0x99};
  struct iovec SendIov {SendPayload.data(), SendPayload.size()};
  alignas(struct cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(int))> SendControl {};
  struct msghdr SendMsg {};
  SendMsg.msg_iov = &SendIov;
  SendMsg.msg_iovlen = 1;
  SendMsg.msg_control = SendControl.data();
  SendMsg.msg_controllen = SendControl.size();
  auto* SendCmsg = CMSG_FIRSTHDR(&SendMsg);
  SendCmsg->cmsg_level = SOL_SOCKET;
  SendCmsg->cmsg_type = SCM_RIGHTS;
  SendCmsg->cmsg_len = CMSG_LEN(sizeof(int));
  std::memcpy(CMSG_DATA(SendCmsg), &PipeFds[0], sizeof(int));

  assert(WafexGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&SendMsg), 0) == SendPayload.size());

  std::array<std::byte, 64> RecvPayload {};
  struct iovec RecvIov {RecvPayload.data(), RecvPayload.size()};
  alignas(struct cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(int))> RecvControl {};
  struct msghdr RecvMsg {};
  RecvMsg.msg_iov = &RecvIov;
  RecvMsg.msg_iovlen = 1;
  RecvMsg.msg_control = RecvControl.data();
  RecvMsg.msg_controllen = RecvControl.size();

  assert(WafexGuestRecvMsg(&Frame, Sockets[1], reinterpret_cast<std::uintptr_t>(&RecvMsg), 0) == RecvPayload.size());
  assert(RecvPayload[0] == std::byte {0x42});
  assert(RecvPayload[63] == std::byte {0x99});
  assert(RecvMsg.msg_controllen == CMSG_SPACE(sizeof(int)));

  auto* RecvCmsg = CMSG_FIRSTHDR(&RecvMsg);
  assert(RecvCmsg != nullptr);
  assert(RecvCmsg->cmsg_level == SOL_SOCKET);
  assert(RecvCmsg->cmsg_type == SCM_RIGHTS);
  int ReceivedFD = -1;
  std::memcpy(&ReceivedFD, CMSG_DATA(RecvCmsg), sizeof(int));
  assert(ReceivedFD >= 0 && ReceivedFD != PipeFds[0]);

  (void)::close(ReceivedFD);

  // Boundary tests: null Frame/GuestMsg EFAULT, empty MSG_DONTWAIT EAGAIN, and
  // GuestMessageControl / GuestRecvMMsg stack fast-path verification.
  assert(WafexGuestSendMsg(nullptr, Sockets[0], reinterpret_cast<std::uintptr_t>(&SendMsg), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestRecvMsg(nullptr, Sockets[1], reinterpret_cast<std::uintptr_t>(&RecvMsg), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestSendMsg(&Frame, Sockets[0], 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestRecvMsg(&Frame, Sockets[1], 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestRecvMsg(&Frame, Sockets[1], reinterpret_cast<std::uintptr_t>(&RecvMsg), MSG_DONTWAIT) ==
         static_cast<std::uint64_t>(-EAGAIN));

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
    const std::string ControlSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestMessageControl.cpp");
    assert(ControlSrc.find("std::malloc") == std::string::npos);
    assert(ControlSrc.find("std::vector") == std::string::npos);

    const std::string RecvMMsgSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestRecvMMsg.cpp");
    assert(RecvMMsgSrc.find("constexpr std::uint32_t kStackReceiveMessageCount = 8;") != std::string::npos);
    assert(RecvMMsgSrc.find("GuestMMsgHdr64 StackHostMessages[kStackReceiveMessageCount];") != std::string::npos);

    const std::string SockSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSocket.cpp");
    assert(SockSrc.find("Size <= UINTPTR_MAX - Address") != std::string::npos);
    assert(SockSrc.find("Size > UINTPTR_MAX - GuestAddress") != std::string::npos);
    assert(SockSrc.find("ErrnoResult()") != std::string::npos);
    assert(SockSrc.find("if (FD < 0)") != std::string::npos);

    const std::string SockCallSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSocketCall.cpp");
    assert(SockCallSrc.find("GuestArguments == 0") != std::string::npos);
    assert(SockCallSrc.find("errno = 0;") != std::string::npos);

    const std::string SockOptSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSocketOptions.cpp");
    assert(SockOptSrc.find("GuestAddress == 0 || GuestAddress > UINTPTR_MAX - Size") != std::string::npos);
    assert(SockOptSrc.find("ErrorWithSocketCheck") != std::string::npos);
    const auto GetOptPos = SockOptSrc.find("GetSocketOption(");
    assert(GetOptPos != std::string::npos);
    const auto GetOptHead = SockOptSrc.substr(GetOptPos, 350);
    assert(GetOptHead.find("if (FD < 0)") != std::string::npos);
    assert(GetOptHead.find("ValidateSocketFD(FD);") == std::string::npos);
  }

  // Additional cmsg/iovec/bounds/overflow safety checks on GuestMessage.cpp.
  {
    assert(WafexGuestSendMsg32(nullptr, Sockets[0], 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(WafexGuestRecvMsg32(nullptr, Sockets[1], 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(WafexGuestSendMMsg64(nullptr, Sockets[0], 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));

    msghdr BadIovLen {};
    BadIovLen.msg_iovlen = 1025;
    assert(WafexGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&BadIovLen), 0) ==
           static_cast<std::uint64_t>(-EINVAL));

    msghdr BadCtrlLen {};
    BadCtrlLen.msg_controllen = static_cast<std::size_t>(INT_MAX) + 1ULL;
    assert(WafexGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&BadCtrlLen), 0) ==
           static_cast<std::uint64_t>(-ENOBUFS));

    iovec NegIov {};
    NegIov.iov_base = SendPayload.data();
    NegIov.iov_len = static_cast<std::size_t>(-1);
    msghdr BadNegIovMsg {};
    BadNegIovMsg.msg_iov = &NegIov;
    BadNegIovMsg.msg_iovlen = 1;
    assert(WafexGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&BadNegIovMsg), 0) ==
           static_cast<std::uint64_t>(-EINVAL));

    iovec WrapIov {};
    WrapIov.iov_base = reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max() - 4);
    WrapIov.iov_len = 16;
    msghdr WrapIovMsg {};
    WrapIovMsg.msg_iov = &WrapIov;
    WrapIovMsg.msg_iovlen = 1;
    assert(WafexGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&WrapIovMsg), 0) ==
           static_cast<std::uint64_t>(-EFAULT));

    // UINTPTR_MAX wraparound on msghdr, msg_control, and sendmmsg GuestMessages.
    assert(WafexGuestSendMsg(&Frame, Sockets[0], std::numeric_limits<std::uintptr_t>::max() - 8, 0) ==
           static_cast<std::uint64_t>(-EFAULT));
    assert(WafexGuestRecvMsg(&Frame, Sockets[1], std::numeric_limits<std::uintptr_t>::max() - 8, 0) ==
           static_cast<std::uint64_t>(-EFAULT));
    assert(WafexGuestSendMMsg64(&Frame, Sockets[0], std::numeric_limits<std::uintptr_t>::max() - 8, 1, 0) ==
           static_cast<std::uint64_t>(-EFAULT));
    assert(WafexGuestSendMMsg64(&Frame, Sockets[0], 0x1000ULL, 0, 0) == 0);
    assert(WafexGuestSendMMsg64(&Frame, Sockets[0], 0x1000ULL, 1, static_cast<std::int32_t>(0x80000000U)) ==
           static_cast<std::uint64_t>(-EINVAL));

    msghdr WrapCtrlMsg {};
    WrapCtrlMsg.msg_control = reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max() - 4);
    WrapCtrlMsg.msg_controllen = 16;
    assert(WafexGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&WrapCtrlMsg), 0) ==
           static_cast<std::uint64_t>(-EFAULT));

    // Verify SendMessages stack fast-path (<= 8) and heap fallback (> 8) both send and populate msg_len.
    std::array<std::uint8_t, 10> Bytes {'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j'};
    std::array<iovec, 10> BatchIovs {};
    std::array<mmsghdr, 10> BatchMsgs {};
    for (std::size_t i = 0; i < 10; ++i) {
      BatchIovs[i].iov_base = &Bytes[i];
      BatchIovs[i].iov_len = 1;
      BatchMsgs[i].msg_hdr.msg_iov = &BatchIovs[i];
      BatchMsgs[i].msg_hdr.msg_iovlen = 1;
      BatchMsgs[i].msg_len = 0;
    }
    assert(WafexGuestSendMMsg64(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(BatchMsgs.data()), 2, 0) == 2);
    assert(BatchMsgs[0].msg_len == 1 && BatchMsgs[1].msg_len == 1);
    std::array<std::uint8_t, 2> SmallRecv {};
    assert(::recv(Sockets[1], &SmallRecv[0], 1, 0) == 1 && SmallRecv[0] == 'a');
    assert(::recv(Sockets[1], &SmallRecv[1], 1, 0) == 1 && SmallRecv[1] == 'b');
    BatchMsgs[0].msg_len = 0;
    BatchMsgs[1].msg_len = 0;

    assert(WafexGuestSendMMsg64(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(BatchMsgs.data()), 10, 0) == 10);
    for (std::size_t i = 0; i < 10; ++i) {
      assert(BatchMsgs[i].msg_len == 1);
    }
    std::array<std::uint8_t, 10> RecvBuf {};
    for (std::size_t i = 0; i < 10; ++i) {
      assert(::recv(Sockets[1], &RecvBuf[i], 1, 0) == 1);
      assert(RecvBuf[i] == Bytes[i]);
    }

    // Verify Compat32 sendmsg/recvmsg SCM_RIGHTS FD passing.

    struct alignas(4) CompatCmsgHdr {
      std::uint32_t Length;
      std::int32_t Level;
      std::int32_t Type;
    };
    struct alignas(4) CompatIov {
      std::uint32_t Base;
      std::uint32_t Length;
    };
    struct alignas(4) CompatMsghdr {
      std::uint32_t Name;
      std::int32_t NameLength;
      std::uint32_t IOV;
      std::uint32_t IOVLength;
      std::uint32_t Control;
      std::uint32_t ControlLength;
      std::int32_t Flags;
    };
    // Allocate a low (<4GiB) mmap region for Compat32 pointers on 64-bit host tests.
    void* LowMem = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    assert(LowMem != MAP_FAILED);
    auto* BasePtr = static_cast<std::byte*>(LowMem);
    std::uint8_t* SendByte32 = reinterpret_cast<std::uint8_t*>(BasePtr + 0);
    *SendByte32 = 0x5a;
    std::uint8_t* RecvByte32 = reinterpret_cast<std::uint8_t*>(BasePtr + 16);
    *RecvByte32 = 0;
    auto* IovSend32 = reinterpret_cast<CompatIov*>(BasePtr + 32);
    IovSend32->Base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(SendByte32));
    IovSend32->Length = 1;
    auto* IovRecv32 = reinterpret_cast<CompatIov*>(BasePtr + 48);
    IovRecv32->Base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(RecvByte32));
    IovRecv32->Length = 1;

    auto* CtrlSend32 = reinterpret_cast<std::byte*>(BasePtr + 64);
    CompatCmsgHdr SendCmsg {static_cast<std::uint32_t>(sizeof(CompatCmsgHdr) + sizeof(std::int32_t)), SOL_SOCKET, SCM_RIGHTS};
    std::memcpy(CtrlSend32, &SendCmsg, sizeof(SendCmsg));
    std::memcpy(CtrlSend32 + sizeof(SendCmsg), &PipeFds[0], sizeof(std::int32_t));

    auto* CtrlRecv32 = reinterpret_cast<std::byte*>(BasePtr + 128);
    std::memset(CtrlRecv32, 0, 64);

    auto* MsgSend32 = reinterpret_cast<CompatMsghdr*>(BasePtr + 256);
    *MsgSend32 = {};
    MsgSend32->IOV = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(IovSend32));
    MsgSend32->IOVLength = 1;
    MsgSend32->Control = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(CtrlSend32));
    MsgSend32->ControlLength = static_cast<std::uint32_t>(sizeof(CompatCmsgHdr) + sizeof(std::int32_t));

    auto* MsgRecv32 = reinterpret_cast<CompatMsghdr*>(BasePtr + 320);
    *MsgRecv32 = {};
    MsgRecv32->IOV = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(IovRecv32));
    MsgRecv32->IOVLength = 1;
    MsgRecv32->Control = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(CtrlRecv32));
    MsgRecv32->ControlLength = 64;

    assert(WafexGuestSendMsg32(&Frame, Sockets[0], static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(MsgSend32)), 0) == 1);
    assert(WafexGuestRecvMsg32(&Frame, Sockets[1], static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(MsgRecv32)), 0) == 1);
    assert(*RecvByte32 == 0x5a);
    CompatCmsgHdr RecvCmsg {};
    std::memcpy(&RecvCmsg, CtrlRecv32, sizeof(RecvCmsg));
    assert(RecvCmsg.Level == SOL_SOCKET && RecvCmsg.Type == SCM_RIGHTS);
    std::int32_t PassedFD = -1;
    std::memcpy(&PassedFD, CtrlRecv32 + sizeof(RecvCmsg), sizeof(PassedFD));
    assert(PassedFD >= 0 && PassedFD != PipeFds[0]);
    (void)::close(PassedFD);
    (void)::munmap(LowMem, 4096);
  }

  // Verify EBADF / ENOTSOCK take precedence over EFAULT msghdr even without upfront getsockopt on the hot path.
  assert(WafexGuestSendMsg(&Frame, -1, 0, 0) == static_cast<std::uint64_t>(-EBADF));
  assert(WafexGuestRecvMsg(&Frame, -1, 0, 0) == static_cast<std::uint64_t>(-EBADF));
  assert(WafexGuestSendMMsg64(&Frame, -1, 0, 0, 0) == static_cast<std::uint64_t>(-EBADF));
  assert(WafexGuestSendMsg(&Frame, PipeFds[0], 0, 0) == static_cast<std::uint64_t>(-ENOTSOCK));
  assert(WafexGuestRecvMsg(&Frame, PipeFds[0], 0, 0) == static_cast<std::uint64_t>(-ENOTSOCK));
  assert(WafexGuestSendMMsg64(&Frame, PipeFds[0], 0, 0, 0) == static_cast<std::uint64_t>(-ENOTSOCK));
  assert(WafexGuestSendMMsg64(&Frame, PipeFds[0], 0, 1, 0) == static_cast<std::uint64_t>(-ENOTSOCK));
  assert(WafexGuestRecvMMsg64(&Frame, -1, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EBADF));
  assert(WafexGuestRecvMMsg64(&Frame, -1, 0, 1, 0, 0) == static_cast<std::uint64_t>(-EBADF));
  assert(WafexGuestRecvMMsg64(&Frame, PipeFds[0], 0, 0, 0, 0) == static_cast<std::uint64_t>(-ENOTSOCK));
  assert(WafexGuestRecvMMsg64(&Frame, PipeFds[0], 0, 1, 0, 0) == static_cast<std::uint64_t>(-ENOTSOCK));
  assert(WafexGuestRecvMMsg64(&Frame, Sockets[1], std::numeric_limits<std::uintptr_t>::max() - 8, 1, MSG_DONTWAIT, 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestRecvMMsg64(&Frame, Sockets[1], 0x1000ULL, 0, 0, 0) == 0);

  {
    const std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    const auto ReadText = [&](const char* RelPath) {
      FILE* FP = std::fopen((Root + RelPath).c_str(), "rb");
      assert(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };
    const std::string IoctlSrc = ReadText("Source/Tools/LinuxEmulation/GuestIoctl.cpp");
    assert(IoctlSrc.find("Error != 0 ? Error : EIO") != std::string::npos);
    assert(IoctlSrc.find("GuestArgument == 0 || GuestArgument > UINTPTR_MAX || sizeof(Termio) > UINTPTR_MAX - GuestArgument") !=
           std::string::npos);

    const std::string TermSrc = ReadText("Source/Tools/LinuxEmulation/GuestTerminalControl.cpp");
    assert(TermSrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(TermSrc.find("!ValidateGuestBuffer(GuestArgument, sizeof(Value))") != std::string::npos);

    const std::string MsgSrc = ReadText("Source/Tools/LinuxEmulation/GuestMessage.cpp");
    assert(MsgSrc.find("GuestAddress == 0 || !IsNumericallyValidRange(GuestAddress, Size)") != std::string::npos);

    const std::string MsgCtlSrc = ReadText("Source/Tools/LinuxEmulation/GuestMessageControl.cpp");
    assert(MsgCtlSrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(MsgCtlSrc.find("CopyFromGuest(") != std::string::npos);
    assert(MsgCtlSrc.find("CopyToGuest(") != std::string::npos);
  }

  // Behavioral checks for GzipStream close-result packing/unpacking.
  {
    using namespace Wafex::LibZInternal;
    static_assert(GzipCloseStatus(PackGzipCloseResult(0, true)) == 0);
    static_assert(GzipCloseConsumed(PackGzipCloseResult(0, true)));
    static_assert(GzipCloseStatus(PackGzipCloseResult(-1, false)) == -1);
    static_assert(!GzipCloseConsumed(PackGzipCloseResult(-1, false)));
    static_assert(GzipCloseStatus(PackGzipCloseResult(INT32_MIN, true)) == INT32_MIN);
    static_assert(GzipCloseConsumed(PackGzipCloseResult(INT32_MIN, true)));
    assert(GzipCloseStatus(PackGzipCloseResult(-5, true)) == -5);
    assert(GzipCloseConsumed(PackGzipCloseResult(-5, true)));
  }

  // Source invariants: GuestSignalWait and GuestFutex clear errno before host calls.
  {
    const auto W413Root = std::filesystem::path(__FILE__).parent_path().parent_path();
    auto ReadW413Text = [&W413Root](const char* RelPath) {
      std::ifstream In(W413Root / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string SigWaitSrc = ReadW413Text("Source/Tools/LinuxEmulation/GuestSignalWait.cpp");
    assert(SigWaitSrc.find("errno = 0;\n  const long Result = Wafex::HostSyscall(SYS_rt_sigtimedwait,") !=
           std::string::npos);
    const std::string FutexErrnoSrc = ReadW413Text("Source/Tools/LinuxEmulation/GuestFutex.cpp");
    assert(FutexErrnoSrc.find("errno = 0;\n  if (::clock_gettime(CLOCK_MONOTONIC, &Now) != 0)") !=
           std::string::npos);
  }

  (void)::close(PipeFds[0]);
  (void)::close(PipeFds[1]);
  (void)::close(Sockets[0]);
  (void)::close(Sockets[1]);
  return 0;
}
