// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSocketCall.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestSocket.h"
#include "Tools/LinuxEmulation/GuestSocketOptions.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/socket.h>
#include <unistd.h>

namespace {
// Linux net/socket.c nargs[]: argument counts for socketcall operations 1..20.
// Values are counts of 32-bit x86 words, independent of the 64-bit host ABI.
constexpr std::array<std::uint8_t, 21> SocketCallArgumentCounts {
  0, // Invalid operation 0
  3, // socket
  3, // bind
  3, // connect
  2, // listen
  3, // accept
  3, // getsockname
  3, // getpeername
  4, // socketpair
  4, // send
  4, // recv
  6, // sendto
  6, // recvfrom
  2, // shutdown
  5, // setsockopt
  5, // getsockopt
  3, // sendmsg
  3, // recvmsg
  4, // accept4
  5, // recvmmsg
  4, // sendmmsg
};

enum SocketCallOperation : std::uint32_t {
  OP_SOCKET = 1,
  OP_BIND = 2,
  OP_CONNECT = 3,
  OP_LISTEN = 4,
  OP_ACCEPT = 5,
  OP_GETSOCKNAME = 6,
  OP_GETPEERNAME = 7,
  OP_SOCKETPAIR = 8,
  OP_SEND = 9,
  OP_RECV = 10,
  OP_SENDTO = 11,
  OP_RECVFROM = 12,
  OP_SHUTDOWN = 13,
  OP_SETSOCKOPT = 14,
  OP_GETSOCKOPT = 15,
  OP_SENDMSG = 16,
  OP_RECVMSG = 17,
  OP_ACCEPT4 = 18,
  OP_RECVMMSG = 19,
  OP_SENDMMSG = 20,
};

static_assert(SocketCallArgumentCounts[OP_SOCKET] == 3);
static_assert(SocketCallArgumentCounts[OP_ACCEPT4] == 4);
static_assert(SocketCallArgumentCounts[OP_RECVMMSG] == 5);
static_assert(SocketCallArgumentCounts[OP_SENDMMSG] == 4);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::int32_t SignedArgument(const std::array<std::uint32_t, 6>& Arguments, std::size_t Index) noexcept {
  return std::bit_cast<std::int32_t>(Arguments[Index]);
}

std::uint64_t ReturnHostResult(int Result) noexcept {
  if (Result < 0) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSocketCall32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Call, std::uint32_t GuestArguments) {
  if (Call == 0 || Call >= SocketCallArgumentCounts.size()) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  const std::size_t ArgumentCount = SocketCallArgumentCounts[Call];
  std::array<std::uint32_t, 6> Arguments {};
  const std::size_t ArgumentBytes = ArgumentCount * sizeof(std::uint32_t);
  if (GuestArguments == 0 || ArgumentBytes > std::numeric_limits<std::uint32_t>::max() - GuestArguments ||
      Wasm64CopyFromUser(Arguments.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArguments)), ArgumentBytes) != 0) {
    return ErrorResult(EFAULT);
  }

  switch (Call) {
  case OP_SOCKET:
    errno = 0;
    return ReturnHostResult(::socket(SignedArgument(Arguments, 0), SignedArgument(Arguments, 1), SignedArgument(Arguments, 2)));
  case OP_BIND: return WafexGuestBind(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2]);
  case OP_CONNECT: return WafexGuestConnect(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2]);
  case OP_LISTEN:
    if (SignedArgument(Arguments, 0) < 0) {
      return ErrorResult(EBADF);
    }
    errno = 0;
    return ReturnHostResult(::listen(SignedArgument(Arguments, 0), SignedArgument(Arguments, 1)));
  case OP_ACCEPT: return WafexGuestAccept4(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2], 0);
  case OP_GETSOCKNAME: return WafexGuestGetSockName(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2]);
  case OP_GETPEERNAME: return WafexGuestGetPeerName(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2]);
  case OP_SOCKETPAIR:
    return WafexGuestSocketPair(Frame, SignedArgument(Arguments, 0), SignedArgument(Arguments, 1), SignedArgument(Arguments, 2), Arguments[3]);
  case OP_SEND:
    return WafexGuestSendTo(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2], SignedArgument(Arguments, 3), 0, 0);
  case OP_RECV:
    return WafexGuestRecvFrom(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2], SignedArgument(Arguments, 3), 0, 0);
  case OP_SENDTO:
    return WafexGuestSendTo(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2], SignedArgument(Arguments, 3), Arguments[4],
                              Arguments[5]);
  case OP_RECVFROM:
    return WafexGuestRecvFrom(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2], SignedArgument(Arguments, 3), Arguments[4],
                                Arguments[5]);
  case OP_SHUTDOWN:
    if (SignedArgument(Arguments, 0) < 0) {
      return ErrorResult(EBADF);
    }
    errno = 0;
    return ReturnHostResult(::shutdown(SignedArgument(Arguments, 0), SignedArgument(Arguments, 1)));
  case OP_SETSOCKOPT:
    return WafexGuestSetSockOpt(Frame, SignedArgument(Arguments, 0), SignedArgument(Arguments, 1), SignedArgument(Arguments, 2),
                                  Arguments[3], Arguments[4]);
  case OP_GETSOCKOPT:
    return WafexGuestGetSockOpt(Frame, SignedArgument(Arguments, 0), SignedArgument(Arguments, 1), SignedArgument(Arguments, 2),
                                  Arguments[3], Arguments[4]);
  case OP_ACCEPT4:
    return WafexGuestAccept4(Frame, SignedArgument(Arguments, 0), Arguments[1], Arguments[2], SignedArgument(Arguments, 3));
  default:
    // The four message calls are dispatched directly to their existing
    // guest-layout adapters at the FEX socketcall entry point.
    return ErrorResult(EINVAL);
  }
}
