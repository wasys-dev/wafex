// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestMappingSync.h"
#include "FEXWasm/GuestMessage.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <string>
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

void FEXWasmSyncSharedMappingsForIpcSend(FEXCore::Core::CpuStateFrame* /*Frame*/) noexcept {}
void FEXWasmRefreshSharedMappingsAfterIpcRecv(FEXCore::Core::CpuStateFrame* /*Frame*/) noexcept {}

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmValidateGuestRange(
  FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size, uint32_t /*RequiredProtection*/) {
  return (Frame != nullptr && (Size == 0 || Address != 0)) ? 0 : -EFAULT;
}

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCopyToUser(void* Dest, const void* Src, std::size_t Size) {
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

  assert(FEXWasmGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&SendMsg), 0) == SendPayload.size());

  std::array<std::byte, 64> RecvPayload {};
  struct iovec RecvIov {RecvPayload.data(), RecvPayload.size()};
  alignas(struct cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(int))> RecvControl {};
  struct msghdr RecvMsg {};
  RecvMsg.msg_iov = &RecvIov;
  RecvMsg.msg_iovlen = 1;
  RecvMsg.msg_control = RecvControl.data();
  RecvMsg.msg_controllen = RecvControl.size();

  assert(FEXWasmGuestRecvMsg(&Frame, Sockets[1], reinterpret_cast<std::uintptr_t>(&RecvMsg), 0) == RecvPayload.size());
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
  assert(FEXWasmGuestSendMsg(nullptr, Sockets[0], reinterpret_cast<std::uintptr_t>(&SendMsg), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestRecvMsg(nullptr, Sockets[1], reinterpret_cast<std::uintptr_t>(&RecvMsg), 0) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestSendMsg(&Frame, Sockets[0], 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestRecvMsg(&Frame, Sockets[1], 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  assert(FEXWasmGuestRecvMsg(&Frame, Sockets[1], reinterpret_cast<std::uintptr_t>(&RecvMsg), MSG_DONTWAIT) ==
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
    const std::string ControlSrc = ReadFileStr(Root + "Source/Interface/HLE/GuestMessageControl.cpp");
    assert(ControlSrc.find("std::malloc") == std::string::npos);
    assert(ControlSrc.find("std::vector") == std::string::npos);

    const std::string RecvMMsgSrc = ReadFileStr(Root + "Source/Interface/HLE/GuestRecvMMsg.cpp");
    assert(RecvMMsgSrc.find("constexpr std::uint32_t kStackReceiveMessageCount = 8;") != std::string::npos);
    assert(RecvMMsgSrc.find("GuestMMsgHdr64 StackHostMessages[kStackReceiveMessageCount];") != std::string::npos);
  }

  // Additional cmsg/iovec/bounds/overflow safety checks on GuestMessage.cpp.
  {
    assert(FEXWasmGuestSendMsg32(nullptr, Sockets[0], 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestRecvMsg32(nullptr, Sockets[1], 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSendMMsg64(nullptr, Sockets[0], 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));

    msghdr BadIovLen {};
    BadIovLen.msg_iovlen = 1025;
    assert(FEXWasmGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&BadIovLen), 0) ==
           static_cast<std::uint64_t>(-EINVAL));

    msghdr BadCtrlLen {};
    BadCtrlLen.msg_controllen = static_cast<std::size_t>(INT_MAX) + 1ULL;
    assert(FEXWasmGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&BadCtrlLen), 0) ==
           static_cast<std::uint64_t>(-ENOBUFS));

    iovec NegIov {};
    NegIov.iov_base = SendPayload.data();
    NegIov.iov_len = static_cast<std::size_t>(-1);
    msghdr BadNegIovMsg {};
    BadNegIovMsg.msg_iov = &NegIov;
    BadNegIovMsg.msg_iovlen = 1;
    assert(FEXWasmGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&BadNegIovMsg), 0) ==
           static_cast<std::uint64_t>(-EINVAL));

    iovec WrapIov {};
    WrapIov.iov_base = reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max() - 4);
    WrapIov.iov_len = 16;
    msghdr WrapIovMsg {};
    WrapIovMsg.msg_iov = &WrapIov;
    WrapIovMsg.msg_iovlen = 1;
    assert(FEXWasmGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&WrapIovMsg), 0) ==
           static_cast<std::uint64_t>(-EFAULT));

    // UINTPTR_MAX wraparound on msghdr, msg_control, and sendmmsg GuestMessages.
    assert(FEXWasmGuestSendMsg(&Frame, Sockets[0], std::numeric_limits<std::uintptr_t>::max() - 8, 0) ==
           static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestRecvMsg(&Frame, Sockets[1], std::numeric_limits<std::uintptr_t>::max() - 8, 0) ==
           static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSendMMsg64(&Frame, Sockets[0], std::numeric_limits<std::uintptr_t>::max() - 8, 1, 0) ==
           static_cast<std::uint64_t>(-EFAULT));
    assert(FEXWasmGuestSendMMsg64(&Frame, Sockets[0], 0x1000ULL, 0, 0) == 0);
    assert(FEXWasmGuestSendMMsg64(&Frame, Sockets[0], 0x1000ULL, 1, static_cast<std::int32_t>(0x80000000U)) ==
           static_cast<std::uint64_t>(-EINVAL));

    msghdr WrapCtrlMsg {};
    WrapCtrlMsg.msg_control = reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max() - 4);
    WrapCtrlMsg.msg_controllen = 16;
    assert(FEXWasmGuestSendMsg(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(&WrapCtrlMsg), 0) ==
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
    assert(FEXWasmGuestSendMMsg64(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(BatchMsgs.data()), 2, 0) == 2);
    assert(BatchMsgs[0].msg_len == 1 && BatchMsgs[1].msg_len == 1);
    std::array<std::uint8_t, 2> SmallRecv {};
    assert(::recv(Sockets[1], &SmallRecv[0], 1, 0) == 1 && SmallRecv[0] == 'a');
    assert(::recv(Sockets[1], &SmallRecv[1], 1, 0) == 1 && SmallRecv[1] == 'b');
    BatchMsgs[0].msg_len = 0;
    BatchMsgs[1].msg_len = 0;

    assert(FEXWasmGuestSendMMsg64(&Frame, Sockets[0], reinterpret_cast<std::uintptr_t>(BatchMsgs.data()), 10, 0) == 10);
    for (std::size_t i = 0; i < 10; ++i) {
      assert(BatchMsgs[i].msg_len == 1);
    }
    std::array<std::uint8_t, 10> RecvBuf {};
    for (std::size_t i = 0; i < 10; ++i) {
      assert(::recv(Sockets[1], &RecvBuf[i], 1, 0) == 1);
      assert(RecvBuf[i] == Bytes[i]);
    }
  }

  (void)::close(PipeFds[0]);
  (void)::close(PipeFds[1]);
  (void)::close(Sockets[0]);
  (void)::close(Sockets[1]);
  return 0;
}
