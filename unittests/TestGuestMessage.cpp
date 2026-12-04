// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestMappingSync.h"
#include "FEXWasm/GuestMessage.h"
#include "FEXWasm/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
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
  (void)::close(PipeFds[0]);
  (void)::close(PipeFds[1]);
  (void)::close(Sockets[0]);
  (void)::close(Sockets[1]);
  return 0;
}
