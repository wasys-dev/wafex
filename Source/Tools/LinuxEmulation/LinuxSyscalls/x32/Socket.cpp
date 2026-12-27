// SPDX-License-Identifier: MIT
/*
$info$
tags: LinuxSyscalls|syscalls-x86-32
$end_info$
*/

#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/x32/Syscalls.h"
#include "LinuxSyscalls/x32/Types.h"
#include "LinuxSyscalls/x64/Syscalls.h"

#if defined(ARCHITECTURE_wasm64)
#include "Tools/LinuxEmulation/GuestMessage.h"
#include "Tools/LinuxEmulation/GuestSocketCall.h"
#include "Tools/LinuxEmulation/GuestSocketOptions.h"
#endif

#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/fextl/vector.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <stddef.h>
#include <sys/socket.h>
#include <unistd.h>

ARG_TO_STR(FEX::HLE::x32::auto_compat_ptr<FEX::HLE::x32::mmsghdr_32>, "%lx")
ARG_TO_STR(FEX::HLE::x32::auto_compat_ptr<void>, "%lx")
ARG_TO_STR(FEX::HLE::x32::auto_compat_ptr<uint32_t>, "%lx")

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE::x32 {

// Some sockopt defines for older build environments
#ifndef SO_RCVTIMEO_OLD
#define SO_RCVTIMEO_OLD 20
#endif
#ifndef SO_SNDTIMEO_OLD
#define SO_SNDTIMEO_OLD 21
#endif
#ifndef SO_TIMESTAMP_OLD
#define SO_TIMESTAMP_OLD 29
#endif
#ifndef SO_TIMESTAMPNS_OLD
#define SO_TIMESTAMPNS_OLD 35
#endif
#ifndef SO_TIMESTAMPING_OLD
#define SO_TIMESTAMPING_OLD 37
#endif
#ifndef SO_MEMINFO
#define SO_MEMINFO 55
#endif
#ifndef SO_INCOMING_NAPI_ID
#define SO_INCOMING_NAPI_ID 56
#endif
#ifndef SO_PEERGROUPS
#define SO_PEERGROUPS 59
#endif
#ifndef SO_ZEROCOPY
#define SO_ZEROCOPY 60
#endif
#ifndef SO_TXTIME
#define SO_TXTIME 61
#endif
#ifndef SO_BINDTOIFINDEX
#define SO_BINDTOIFINDEX 62
#endif
#ifndef SO_TIMESTAMP_NEW
#define SO_TIMESTAMP_NEW 63
#endif
#ifndef SO_TIMESTAMPNS_NEW
#define SO_TIMESTAMPNS_NEW 64
#endif
#ifndef SO_TIMESTAMPING_NEW
#define SO_TIMESTAMPING_NEW 65
#endif
#ifndef SO_RCVTIMEO_NEW
#define SO_RCVTIMEO_NEW 66
#endif
#ifndef SO_SNDTIMEO_NEW
#define SO_SNDTIMEO_NEW 67
#endif
#ifndef SO_DETACH_REUSEPORT_BPF
#define SO_DETACH_REUSEPORT_BPF 68
#endif
#ifndef SO_PREFER_BUSY_POLL
#define SO_PREFER_BUSY_POLL 69
#endif
#ifndef SO_BUSY_POLL_BUDGET
#define SO_BUSY_POLL_BUDGET 70
#endif
#ifndef SO_NETNS_COOKIE
#define SO_NETNS_COOKIE 71
#endif
#ifndef SO_BUF_LOCK
#define SO_BUF_LOCK 72
#endif
#ifndef SO_RESERVE_MEM
#define SO_RESERVE_MEM 73
#endif
#ifndef SO_TXREHASH
#define SO_TXREHASH 74
#endif
#ifndef SO_RCVMARK
#define SO_RCVMARK 75
#endif
#ifndef SO_PASSPIDFD
#define SO_PASSPIDFD 76
#endif
#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD 77
#endif

enum SockOp {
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

static constexpr size_t kMaxIOVec = 1024;
static constexpr uint32_t kMaxMMsgVlen = 1024;

using ControlBuffer = std::unique_ptr<uint8_t, decltype(&std::free)>;

static bool ComputeHostControlCapacity(size_t GuestControlLen, size_t& OutHostControlLen) noexcept {
  if (GuestControlLen > std::numeric_limits<size_t>::max() / 2) {
    return false;
  }
  OutHostControlLen = GuestControlLen * 2;
  return true;
}

static ControlBuffer AllocateControlBuffer(size_t Size) noexcept {
  if (Size == 0) {
    return ControlBuffer {nullptr, &std::free};
  }
  return ControlBuffer {static_cast<uint8_t*>(std::calloc(Size, 1)), &std::free};
}

static int ConvertControlToHost(struct msghdr& HostHeader, const struct msghdr32& Guest, uint8_t* HostControlBuf,
                                size_t HostControlCap) {
  if (Guest.msg_controllen == 0) {
    HostHeader.msg_control = nullptr;
    HostHeader.msg_controllen = 0;
    return 0;
  }
  if (!Guest.msg_control) {
    return -EFAULT;
  }
  if (HostControlBuf == nullptr) {
    return -EINVAL;
  }
  FaultSafeUserMemAccess::VerifyIsReadable(static_cast<void*>(Guest.msg_control), Guest.msg_controllen);

  const uint8_t* GuestBase = reinterpret_cast<const uint8_t*>(static_cast<void*>(Guest.msg_control));
  size_t GuestOffset = 0;
  size_t HostOffset = 0;
  while (GuestOffset + sizeof(cmsghdr32) <= Guest.msg_controllen) {
    const auto* GuestCmsg = reinterpret_cast<const cmsghdr32*>(GuestBase + GuestOffset);
    const size_t GuestLen = GuestCmsg->cmsg_len;
    if (GuestLen < sizeof(cmsghdr32) || GuestLen > Guest.msg_controllen - GuestOffset) {
      return -EINVAL;
    }

    const size_t DataLen = GuestLen - sizeof(cmsghdr32);
    const size_t HostSpace = CMSG_SPACE(DataLen);
    const size_t HostLen = CMSG_LEN(DataLen);
    if (HostSpace > HostControlCap - HostOffset) {
      return -EINVAL;
    }

    auto* HostCmsg = reinterpret_cast<struct cmsghdr*>(HostControlBuf + HostOffset);
    HostCmsg->cmsg_level = GuestCmsg->cmsg_level;
    HostCmsg->cmsg_type = GuestCmsg->cmsg_type;
    HostCmsg->cmsg_len = HostLen;
    if (DataLen != 0) {
      std::memcpy(CMSG_DATA(HostCmsg), GuestCmsg->cmsg_data, DataLen);
    }
    HostOffset += HostSpace;

    const size_t GuestSpace = (GuestLen + 3) & ~size_t {3};
    if (GuestSpace < GuestLen || GuestSpace > Guest.msg_controllen - GuestOffset) {
      break;
    }
    GuestOffset += GuestSpace;
  }

  HostHeader.msg_control = HostOffset != 0 ? HostControlBuf : nullptr;
  HostHeader.msg_controllen = HostOffset;
  return 0;
}

static void ConvertControlToGuest(struct msghdr32& Guest, struct msghdr& Host, size_t OrigGuestControlLen) {
  if (Host.msg_controllen == 0 || !Guest.msg_control || OrigGuestControlLen == 0) {
    Guest.msg_controllen = 0;
    return;
  }

  FaultSafeUserMemAccess::VerifyIsWritable(static_cast<void*>(Guest.msg_control), OrigGuestControlLen);
  uint8_t* GuestBase = reinterpret_cast<uint8_t*>(static_cast<void*>(Guest.msg_control));
  const size_t HostHeaderLen = CMSG_LEN(0);
  size_t GuestOffset = 0;
  bool Truncated = false;

  for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&Host); cmsg != nullptr; cmsg = CMSG_NXTHDR(&Host, cmsg)) {
    if (cmsg->cmsg_len < HostHeaderLen) {
      break;
    }
    if (sizeof(cmsghdr32) > OrigGuestControlLen - GuestOffset) {
      Truncated = true;
      break;
    }
    const size_t DataLen = cmsg->cmsg_len - HostHeaderLen;
    if (DataLen > OrigGuestControlLen - GuestOffset - sizeof(cmsghdr32)) {
      Truncated = true;
      break;
    }

    auto* CurrentGuest = reinterpret_cast<cmsghdr32*>(GuestBase + GuestOffset);
    CurrentGuest->cmsg_level = cmsg->cmsg_level;
    CurrentGuest->cmsg_type = cmsg->cmsg_type;
    CurrentGuest->cmsg_len = static_cast<uint32_t>(sizeof(cmsghdr32) + DataLen);
    if (DataLen != 0) {
      std::memcpy(CurrentGuest->cmsg_data, CMSG_DATA(cmsg), DataLen);
    }

    const size_t GuestLen = sizeof(cmsghdr32) + DataLen;
    const size_t GuestSpace = (GuestLen + 3) & ~size_t {3};
    if (GuestSpace < GuestLen || GuestSpace > OrigGuestControlLen - GuestOffset) {
      GuestOffset = OrigGuestControlLen;
      break;
    }
    GuestOffset += GuestSpace;
  }

  if (Truncated) {
    Guest.msg_flags |= MSG_CTRUNC;
  }
  Guest.msg_controllen = static_cast<uint32_t>(GuestOffset);
}

static uint64_t SendMsg(int sockfd, const struct msghdr32* msg, int flags) {
  if (!msg) {
    return -EFAULT;
  }
  FaultSafeUserMemAccess::VerifyIsReadable(msg, sizeof(*msg));
  if (msg->msg_iovlen > kMaxIOVec) {
    return -EMSGSIZE;
  }
  size_t HostControlCap {};
  if (!ComputeHostControlCapacity(msg->msg_controllen, HostControlCap)) {
    return -EINVAL;
  }

  fextl::vector<iovec> Host_iovec(msg->msg_iovlen);
  if (msg->msg_iovlen != 0) {
    if (!msg->msg_iov) {
      return -EFAULT;
    }
    FaultSafeUserMemAccess::VerifyIsReadable(static_cast<void*>(msg->msg_iov), msg->msg_iovlen * sizeof(msg->msg_iov[0]));
    for (size_t i = 0; i < msg->msg_iovlen; ++i) {
      Host_iovec[i] = msg->msg_iov[i];
    }
  }

  ControlBuffer HostControl = AllocateControlBuffer(HostControlCap);
  if (HostControlCap != 0 && !HostControl) {
    return -ENOMEM;
  }

  struct msghdr HostHeader {};
  HostHeader.msg_name = msg->msg_name;
  HostHeader.msg_namelen = msg->msg_namelen;
  HostHeader.msg_iov = msg->msg_iovlen != 0 ? Host_iovec.data() : nullptr;
  HostHeader.msg_iovlen = msg->msg_iovlen;
  HostHeader.msg_flags = msg->msg_flags;

  const int ControlError = ConvertControlToHost(HostHeader, *msg, HostControl.get(), HostControlCap);
  if (ControlError != 0) {
    return ControlError;
  }

  uint64_t Result = ::sendmsg(sockfd, &HostHeader, flags);
  SYSCALL_ERRNO();
}

static uint64_t RecvMsg(int sockfd, struct msghdr32* msg, int flags) {
  if (!msg) {
    return -EFAULT;
  }
  FaultSafeUserMemAccess::VerifyIsReadable(msg, sizeof(*msg));
  if (msg->msg_iovlen > kMaxIOVec) {
    return -EMSGSIZE;
  }
  size_t HostControlCap {};
  if (!ComputeHostControlCapacity(msg->msg_controllen, HostControlCap)) {
    return -EINVAL;
  }

  fextl::vector<iovec> Host_iovec(msg->msg_iovlen);
  if (msg->msg_iovlen != 0) {
    if (!msg->msg_iov) {
      return -EFAULT;
    }
    FaultSafeUserMemAccess::VerifyIsReadable(static_cast<void*>(msg->msg_iov), msg->msg_iovlen * sizeof(msg->msg_iov[0]));
    for (size_t i = 0; i < msg->msg_iovlen; ++i) {
      Host_iovec[i] = msg->msg_iov[i];
    }
  }

  ControlBuffer HostControl = AllocateControlBuffer(HostControlCap);
  if (HostControlCap != 0 && !HostControl) {
    return -ENOMEM;
  }

  const size_t OrigControlLen = msg->msg_controllen;
  struct msghdr HostHeader {};
  HostHeader.msg_name = msg->msg_name;
  HostHeader.msg_namelen = msg->msg_namelen;
  HostHeader.msg_iov = msg->msg_iovlen != 0 ? Host_iovec.data() : nullptr;
  HostHeader.msg_iovlen = msg->msg_iovlen;
  HostHeader.msg_control = HostControl.get();
  HostHeader.msg_controllen = HostControlCap;
  HostHeader.msg_flags = msg->msg_flags;

  uint64_t Result = ::recvmsg(sockfd, &HostHeader, flags);
  if (Result != -1) {
    FaultSafeUserMemAccess::VerifyIsWritable(msg, sizeof(*msg));
    if (msg->msg_iovlen != 0) {
      FaultSafeUserMemAccess::VerifyIsWritable(static_cast<void*>(msg->msg_iov), msg->msg_iovlen * sizeof(msg->msg_iov[0]));
      for (size_t i = 0; i < msg->msg_iovlen; ++i) {
        msg->msg_iov[i] = Host_iovec[i];
      }
    }

    msg->msg_namelen = HostHeader.msg_namelen;
    msg->msg_flags = HostHeader.msg_flags;
    ConvertControlToGuest(*msg, HostHeader, OrigControlLen);
  }
  SYSCALL_ERRNO();
}

static void ConvertHeaderToHost(fextl::vector<iovec>& iovec, struct msghdr* Host, const struct msghdr32* Guest,
                                uint8_t* ControlBuf, size_t& ControlLenOffset) {
  const size_t CurrentIOVecSize = iovec.size();
  for (size_t i = 0; i < Guest->msg_iovlen; ++i) {
    iovec.push_back(Guest->msg_iov[i]);
  }

  Host->msg_name = Guest->msg_name;
  Host->msg_namelen = Guest->msg_namelen;

  Host->msg_iov = Guest->msg_iovlen != 0 ? &iovec[CurrentIOVecSize] : nullptr;
  Host->msg_iovlen = Guest->msg_iovlen;

  const size_t HostControlLen = static_cast<size_t>(Guest->msg_controllen) * 2;
  Host->msg_control = HostControlLen != 0 ? (ControlBuf + ControlLenOffset) : nullptr;
  Host->msg_controllen = HostControlLen;
  ControlLenOffset += HostControlLen;

  Host->msg_flags = Guest->msg_flags;
}

static void ConvertHeaderToGuest(struct msghdr32* Guest, struct msghdr* Host, size_t OrigGuestControlLen) {
  if (Guest->msg_iovlen != 0) {
    FaultSafeUserMemAccess::VerifyIsWritable(static_cast<void*>(Guest->msg_iov), Guest->msg_iovlen * sizeof(Guest->msg_iov[0]));
    for (size_t i = 0; i < Guest->msg_iovlen; ++i) {
      Guest->msg_iov[i] = Host->msg_iov[i];
    }
  }

  Guest->msg_namelen = Host->msg_namelen;
  Guest->msg_flags = Host->msg_flags;
  ConvertControlToGuest(*Guest, *Host, OrigGuestControlLen);
}

static uint64_t RecvMMsg(int sockfd, auto_compat_ptr<mmsghdr_32> msgvec, uint32_t vlen, int flags, struct timespec* timeout_ts) {
  const uint32_t MsgCount = std::min(vlen, kMaxMMsgVlen);
  if (MsgCount != 0) {
    if (!msgvec) {
      return -EFAULT;
    }
    FaultSafeUserMemAccess::VerifyIsReadable(static_cast<void*>(msgvec), static_cast<size_t>(MsgCount) * sizeof(mmsghdr_32));
  }

  fextl::vector<struct mmsghdr> HostMHeader(MsgCount);
  fextl::vector<size_t> OrigControlLens(MsgCount);
  size_t total_iov {};
  size_t total_control_len {};
  for (size_t i = 0; i < MsgCount; ++i) {
    const auto* Guest = &msgvec[i].msg_hdr;
    if (Guest->msg_iovlen > kMaxIOVec) {
      return -EMSGSIZE;
    }
    if (Guest->msg_iovlen != 0) {
      if (!Guest->msg_iov) {
        return -EFAULT;
      }
      FaultSafeUserMemAccess::VerifyIsReadable(static_cast<void*>(Guest->msg_iov), Guest->msg_iovlen * sizeof(Guest->msg_iov[0]));
    }
    if (total_iov > std::numeric_limits<size_t>::max() - Guest->msg_iovlen) {
      return -EINVAL;
    }
    total_iov += Guest->msg_iovlen;

    size_t HostControlCap {};
    if (!ComputeHostControlCapacity(Guest->msg_controllen, HostControlCap) ||
        total_control_len > std::numeric_limits<size_t>::max() - HostControlCap) {
      return -EINVAL;
    }
    OrigControlLens[i] = Guest->msg_controllen;
    total_control_len += HostControlCap;
  }

  ControlBuffer ControlBuf = AllocateControlBuffer(total_control_len);
  if (total_control_len != 0 && !ControlBuf) {
    return -ENOMEM;
  }

  // Reserve up front so HostMHeader[i].msg_hdr.msg_iov pointers remain valid.
  fextl::vector<iovec> Host_iovec;
  Host_iovec.reserve(total_iov);

  size_t CurrentControlLen {};
  for (size_t i = 0; i < MsgCount; ++i) {
    ConvertHeaderToHost(Host_iovec, &HostMHeader[i].msg_hdr, &msgvec[i].msg_hdr, ControlBuf.get(), CurrentControlLen);
    HostMHeader[i].msg_len = msgvec[i].msg_len;
  }
  uint64_t Result = ::recvmmsg(sockfd, HostMHeader.data(), MsgCount, flags, timeout_ts);
  if (Result != -1) {
    FaultSafeUserMemAccess::VerifyIsWritable(static_cast<void*>(msgvec), static_cast<size_t>(Result) * sizeof(mmsghdr_32));
    for (size_t i = 0; i < Result; ++i) {
      ConvertHeaderToGuest(&msgvec[i].msg_hdr, &HostMHeader[i].msg_hdr, OrigControlLens[i]);
      msgvec[i].msg_len = HostMHeader[i].msg_len;
    }
  }
  SYSCALL_ERRNO();
}

static uint64_t SendMMsg(int sockfd, auto_compat_ptr<mmsghdr_32> msgvec, uint32_t vlen, int flags) {
  const uint32_t MsgCount = std::min(vlen, kMaxMMsgVlen);
  if (MsgCount != 0) {
    if (!msgvec) {
      return -EFAULT;
    }
    FaultSafeUserMemAccess::VerifyIsReadable(static_cast<void*>(msgvec), static_cast<size_t>(MsgCount) * sizeof(mmsghdr_32));
  }

  fextl::vector<iovec> Host_iovec;
  fextl::vector<struct mmsghdr> HostMmsg(MsgCount);

  // Walk the iovec and convert them
  // Calculate controllen at the same time
  size_t total_iov {};
  size_t Controllen_size {};
  for (size_t i = 0; i < MsgCount; ++i) {
    const msghdr32& guest = msgvec[i].msg_hdr;
    if (guest.msg_iovlen > kMaxIOVec) {
      return -EMSGSIZE;
    }
    if (total_iov > std::numeric_limits<size_t>::max() - guest.msg_iovlen) {
      return -EINVAL;
    }
    total_iov += guest.msg_iovlen;

    size_t HostControlCap {};
    if (!ComputeHostControlCapacity(guest.msg_controllen, HostControlCap) ||
        Controllen_size > std::numeric_limits<size_t>::max() - HostControlCap) {
      return -EINVAL;
    }
    Controllen_size += HostControlCap;

    if (guest.msg_iovlen != 0) {
      if (!guest.msg_iov) {
        return -EFAULT;
      }
      FaultSafeUserMemAccess::VerifyIsReadable(static_cast<void*>(guest.msg_iov), guest.msg_iovlen * sizeof(guest.msg_iov[0]));
      for (size_t j = 0; j < guest.msg_iovlen; ++j) {
        iovec guest_iov = guest.msg_iov[j];
        Host_iovec.emplace_back(guest_iov);
      }
    }
  }

  ControlBuffer Controllen = AllocateControlBuffer(Controllen_size);
  if (Controllen_size != 0 && !Controllen) {
    return -ENOMEM;
  }

  size_t current_iov {};
  size_t current_controllen_offset {};
  for (size_t i = 0; i < MsgCount; ++i) {
    const msghdr32& guest = msgvec[i].msg_hdr;
    struct msghdr& msg = HostMmsg[i].msg_hdr;
    msg.msg_name = guest.msg_name;
    msg.msg_namelen = guest.msg_namelen;

    msg.msg_iov = guest.msg_iovlen != 0 ? &Host_iovec[current_iov] : nullptr;
    msg.msg_iovlen = guest.msg_iovlen;
    current_iov += msg.msg_iovlen;

    msg.msg_flags = guest.msg_flags;

    const size_t HostControlCap = static_cast<size_t>(guest.msg_controllen) * 2;
    uint8_t* MsgControlBuf = HostControlCap != 0 ? (Controllen.get() + current_controllen_offset) : nullptr;
    current_controllen_offset += HostControlCap;

    const int ControlError = ConvertControlToHost(msg, guest, MsgControlBuf, HostControlCap);
    if (ControlError != 0) {
      return ControlError;
    }

    HostMmsg[i].msg_len = msgvec[i].msg_len;
  }

  uint64_t Result = ::sendmmsg(sockfd, HostMmsg.data(), MsgCount, flags);

  if (Result != -1) {
    FaultSafeUserMemAccess::VerifyIsWritable(static_cast<void*>(msgvec), static_cast<size_t>(Result) * sizeof(mmsghdr_32));
    // Update guest msglen
    for (size_t i = 0; i < Result; ++i) {
      msgvec[i].msg_len = HostMmsg[i].msg_len;
    }
  }
  SYSCALL_ERRNO();
}

static uint64_t SetSockOpt(int sockfd, int level, int optname, auto_compat_ptr<void> optval, int optlen) {
  uint64_t Result {};

  if (level == SOL_SOCKET) {
    switch (optname) {
    case SO_ATTACH_FILTER:
    case SO_ATTACH_REUSEPORT_CBPF: {
      struct sock_fprog32 {
        uint16_t len;
        uint32_t filter;
      };
      struct sock_fprog64 {
        uint16_t len;
        uint64_t filter;
      };

      if (optlen != sizeof(sock_fprog32)) {
        return -EINVAL;
      }
      if (!optval.Ptr) {
        return -EFAULT;
      }

      sock_fprog32* prog = reinterpret_cast<sock_fprog32*>(optval.Ptr);
      FaultSafeUserMemAccess::VerifyIsReadable(prog, sizeof(*prog));
      sock_fprog64 prog64 {};
      prog64.len = prog->len;
      prog64.filter = prog->filter;

      Result = ::syscall(SYSCALL_DEF(setsockopt), sockfd, level, optname, &prog64, sizeof(sock_fprog64));
      break;
    }
    case SO_RCVTIMEO_OLD: {
      // _OLD uses old_timeval32. Needs to be converted
      if (optlen < static_cast<int>(sizeof(timeval32))) {
        return -EINVAL;
      }
      if (!optval.Ptr) {
        return -EFAULT;
      }
      FaultSafeUserMemAccess::VerifyIsReadable(reinterpret_cast<const void*>(optval.Ptr), sizeof(timeval32));
      struct timeval tv64 = *reinterpret_cast<timeval32*>(optval.Ptr);
      Result = ::syscall(SYSCALL_DEF(setsockopt), sockfd, level, SO_RCVTIMEO_NEW, &tv64, sizeof(tv64));
      break;
    }
    case SO_SNDTIMEO_OLD: {
      // _OLD uses old_timeval32. Needs to be converted
      if (optlen < static_cast<int>(sizeof(timeval32))) {
        return -EINVAL;
      }
      if (!optval.Ptr) {
        return -EFAULT;
      }
      FaultSafeUserMemAccess::VerifyIsReadable(reinterpret_cast<const void*>(optval.Ptr), sizeof(timeval32));
      struct timeval tv64 = *reinterpret_cast<timeval32*>(optval.Ptr);
      Result = ::syscall(SYSCALL_DEF(setsockopt), sockfd, level, SO_SNDTIMEO_NEW, &tv64, sizeof(tv64));
      break;
    }
    // Each optname as a reminder which setting has been manually checked
    case SO_DEBUG:
    case SO_REUSEADDR:
    case SO_TYPE:
    case SO_ERROR:
    case SO_DONTROUTE:
    case SO_BROADCAST:
    case SO_SNDBUF:
    case SO_RCVBUF:
    case SO_SNDBUFFORCE:
    case SO_RCVBUFFORCE:
    case SO_KEEPALIVE:
    case SO_OOBINLINE:
    case SO_NO_CHECK:
    case SO_PRIORITY:
    case SO_LINGER:
    case SO_BSDCOMPAT:
    case SO_REUSEPORT:
    /**
     * @name These end up differing between {x86,arm} and {powerpc, alpha, sparc, mips, parisc}
     * @{ */
    case SO_PASSCRED:
    case SO_PEERCRED:
    case SO_RCVLOWAT:
    case SO_SNDLOWAT:
    /**  @} */
    case SO_SECURITY_AUTHENTICATION:
    case SO_SECURITY_ENCRYPTION_TRANSPORT:
    case SO_SECURITY_ENCRYPTION_NETWORK:
    case SO_DETACH_FILTER:
    case SO_PEERNAME:
    case SO_TIMESTAMP_OLD: // Returns int32_t boolean
    case SO_ACCEPTCONN:
    case SO_PEERSEC:
    // Gap 32, 33
    case SO_PASSSEC:
    case SO_TIMESTAMPNS_OLD: // Returns int32_t boolean
    case SO_MARK:
    case SO_TIMESTAMPING_OLD: // Returns so_timestamping
    case SO_PROTOCOL:
    case SO_DOMAIN:
    case SO_RXQ_OVFL:
    case SO_WIFI_STATUS:
    case SO_PEEK_OFF:
    case SO_NOFCS:
    case SO_LOCK_FILTER:
    case SO_SELECT_ERR_QUEUE:
    case SO_BUSY_POLL:
    case SO_MAX_PACING_RATE:
    case SO_BPF_EXTENSIONS:
    case SO_INCOMING_CPU:
    case SO_ATTACH_BPF:
    case SO_ATTACH_REUSEPORT_EBPF:
    case SO_CNX_ADVICE:
    // Gap 54 (SCM_TIMESTAMPING_OPT_STATS)
    case SO_MEMINFO:
    case SO_INCOMING_NAPI_ID:
    case SO_COOKIE: // Cookie always returns 64-bit even on 32-bit
    // Gap 58 (SCM_TIMESTAMPING_PKTINFO)
    case SO_PEERGROUPS:
    case SO_ZEROCOPY:
    case SO_TXTIME:
    case SO_BINDTOIFINDEX:
    case SO_TIMESTAMP_NEW:
    case SO_TIMESTAMPNS_NEW:
    case SO_TIMESTAMPING_NEW:
    case SO_RCVTIMEO_NEW:
    case SO_SNDTIMEO_NEW:
    case SO_DETACH_REUSEPORT_BPF:
    case SO_PREFER_BUSY_POLL:
    case SO_BUSY_POLL_BUDGET:
    case SO_NETNS_COOKIE: // Cookie always returns 64-bit even on 32-bit
    case SO_BUF_LOCK:
    case SO_RESERVE_MEM:
    case SO_TXREHASH:
    case SO_RCVMARK:
    case SO_PASSPIDFD:
    case SO_PEERPIDFD:
    default: Result = ::syscall(SYSCALL_DEF(setsockopt), sockfd, level, optname, reinterpret_cast<const void*>(optval.Ptr), optlen); break;
    }
  } else {
    Result = ::syscall(SYSCALL_DEF(setsockopt), sockfd, level, optname, reinterpret_cast<const void*>(optval.Ptr), optlen);
  }

  SYSCALL_ERRNO();
}

static uint64_t GetSockOpt(int sockfd, int level, int optname, auto_compat_ptr<void> optval, auto_compat_ptr<socklen_t> optlen) {
  uint64_t Result {};
  // Resolve the guest compat pointers through their typed conversions before
  // passing host pointers through the wasm64 syscall ABI, whose arguments are
  // machine-word integers.
  void* OptValuePointer = static_cast<void*>(optval);
  socklen_t* OptLengthPointer = static_cast<socklen_t*>(optlen);
  const long OptValueArg = static_cast<long>(reinterpret_cast<uintptr_t>(OptValuePointer));
  const long OptLengthArg = static_cast<long>(reinterpret_cast<uintptr_t>(OptLengthPointer));

  if (level == SOL_SOCKET) {
    switch (optname) {
    case SO_RCVTIMEO_OLD:
    case SO_SNDTIMEO_OLD: {
      // _OLD uses old_timeval32. Needs to be converted
      if (OptLengthPointer == nullptr) {
        return -EFAULT;
      }
      FaultSafeUserMemAccess::VerifyIsReadable(OptLengthPointer, sizeof(*OptLengthPointer));
      const int32_t GuestOptLen = static_cast<int32_t>(*OptLengthPointer);
      if (GuestOptLen < 0) {
        return -EINVAL;
      }
      struct timeval tv64 {};
      socklen_t tv64size = sizeof(tv64);
      const int HostOptName = optname == SO_RCVTIMEO_OLD ? SO_RCVTIMEO_NEW : SO_SNDTIMEO_NEW;
      Result = ::syscall(SYSCALL_DEF(getsockopt), sockfd, level, HostOptName, &tv64, &tv64size);
      if (Result != static_cast<uint64_t>(-1)) {
        timeval32 tv32 {};
        tv32 = tv64;
        const size_t CopyLen = std::min(static_cast<size_t>(GuestOptLen), sizeof(tv32));
        if (CopyLen != 0) {
          if (OptValuePointer == nullptr) {
            return -EFAULT;
          }
          FaultSafeUserMemAccess::VerifyIsWritable(OptValuePointer, CopyLen);
          std::memcpy(OptValuePointer, &tv32, CopyLen);
        }
        FaultSafeUserMemAccess::VerifyIsWritable(OptLengthPointer, sizeof(*OptLengthPointer));
        *OptLengthPointer = static_cast<socklen_t>(CopyLen);
      }
      break;
    }
    // Each optname as a reminder which setting has been manually checked
    case SO_DEBUG:
    case SO_REUSEADDR:
    case SO_TYPE:
    case SO_ERROR:
    case SO_DONTROUTE:
    case SO_BROADCAST:
    case SO_SNDBUF:
    case SO_RCVBUF:
    case SO_SNDBUFFORCE:
    case SO_RCVBUFFORCE:
    case SO_KEEPALIVE:
    case SO_OOBINLINE:
    case SO_NO_CHECK:
    case SO_PRIORITY:
    case SO_LINGER:
    case SO_BSDCOMPAT:
    case SO_REUSEPORT:
    /**
     * @name These end up differing between {x86,arm} and {powerpc, alpha, sparc, mips, parisc}
     * @{ */
    case SO_PASSCRED:
    case SO_PEERCRED:
    case SO_RCVLOWAT:
    case SO_SNDLOWAT:
    /**  @} */
    case SO_SECURITY_AUTHENTICATION:
    case SO_SECURITY_ENCRYPTION_TRANSPORT:
    case SO_SECURITY_ENCRYPTION_NETWORK:
    case SO_ATTACH_FILTER: // Renamed to SO_GET_FILTER on get. Same between 32-bit and 64-bit
    case SO_DETACH_FILTER:
    case SO_PEERNAME:
    case SO_TIMESTAMP_OLD: // Returns int32_t boolean
    case SO_ACCEPTCONN:
    case SO_PEERSEC:
    // Gap 32, 33
    case SO_PASSSEC:
    case SO_TIMESTAMPNS_OLD: // Returns int32_t boolean
    case SO_MARK:
    case SO_TIMESTAMPING_OLD: // Returns so_timestamping
    case SO_PROTOCOL:
    case SO_DOMAIN:
    case SO_RXQ_OVFL:
    case SO_WIFI_STATUS:
    case SO_PEEK_OFF:
    case SO_NOFCS:
    case SO_LOCK_FILTER:
    case SO_SELECT_ERR_QUEUE:
    case SO_BUSY_POLL:
    case SO_MAX_PACING_RATE:
    case SO_BPF_EXTENSIONS:
    case SO_INCOMING_CPU:
    case SO_ATTACH_BPF:
    case SO_ATTACH_REUSEPORT_CBPF: // Doesn't do anything in get
    case SO_ATTACH_REUSEPORT_EBPF:
    case SO_CNX_ADVICE:
    // Gap 54 (SCM_TIMESTAMPING_OPT_STATS)
    case SO_MEMINFO:
    case SO_INCOMING_NAPI_ID:
    case SO_COOKIE: // Cookie always returns 64-bit even on 32-bit
    // Gap 58 (SCM_TIMESTAMPING_PKTINFO)
    case SO_PEERGROUPS:
    case SO_ZEROCOPY:
    case SO_TXTIME:
    case SO_BINDTOIFINDEX:
    case SO_TIMESTAMP_NEW:
    case SO_TIMESTAMPNS_NEW:
    case SO_TIMESTAMPING_NEW:
    case SO_RCVTIMEO_NEW:
    case SO_SNDTIMEO_NEW:
    case SO_DETACH_REUSEPORT_BPF:
    case SO_PREFER_BUSY_POLL:
    case SO_BUSY_POLL_BUDGET:
    case SO_NETNS_COOKIE: // Cookie always returns 64-bit even on 32-bit
    case SO_BUF_LOCK:
    case SO_RESERVE_MEM:
    default: Result = ::syscall(SYSCALL_DEF(getsockopt), sockfd, level, optname, OptValueArg, OptLengthArg); break;
    }
  } else {
    Result = ::syscall(SYSCALL_DEF(getsockopt), sockfd, level, optname, OptValueArg, OptLengthArg);
  }
  SYSCALL_ERRNO();
}

void RegisterSocket(FEX::HLE::SyscallHandler* Handler) {
  REGISTER_SYSCALL_IMPL_X32(socketcall, [](FEXCore::Core::CpuStateFrame* Frame, uint32_t call, uint32_t* Arguments) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    const uint32_t GuestArguments = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(Arguments));
    switch (call) {
    case OP_SENDMSG: return WafexGuestSocketCallSendMsg32(Frame, GuestArguments);
    case OP_RECVMSG: return WafexGuestSocketCallRecvMsg32(Frame, GuestArguments);
    case OP_RECVMMSG: return WafexGuestSocketCallRecvMMsg32Time32(Frame, GuestArguments);
    case OP_SENDMMSG: return WafexGuestSocketCallSendMMsg32(Frame, GuestArguments);
    default: return WafexGuestSocketCall32(Frame, call, GuestArguments);
    }
#else
    uint64_t Result {};

    switch (call) {
    case OP_SOCKET: {
      Result = ::socket(Arguments[0], Arguments[1], Arguments[2]);
      break;
    }
    case OP_BIND: {
      Result = ::bind(Arguments[0], reinterpret_cast<const struct sockaddr*>(Arguments[1]), Arguments[2]);
      break;
    }
    case OP_CONNECT: {
      Result = ::connect(Arguments[0], reinterpret_cast<const struct sockaddr*>(Arguments[1]), Arguments[2]);
      break;
    }
    case OP_LISTEN: {
      Result = ::listen(Arguments[0], Arguments[1]);
      break;
    }
    case OP_ACCEPT: {
      Result = ::accept(Arguments[0], reinterpret_cast<struct sockaddr*>(Arguments[1]), reinterpret_cast<socklen_t*>(Arguments[2]));
      break;
    }
    case OP_GETSOCKNAME: {
      Result = ::getsockname(Arguments[0], reinterpret_cast<struct sockaddr*>(Arguments[1]), reinterpret_cast<socklen_t*>(Arguments[2]));
      break;
    }
    case OP_GETPEERNAME: {
      Result = ::getpeername(Arguments[0], reinterpret_cast<struct sockaddr*>(Arguments[1]), reinterpret_cast<socklen_t*>(Arguments[2]));
      break;
    }
    case OP_SOCKETPAIR: {
      Result = ::socketpair(Arguments[0], Arguments[1], Arguments[2], reinterpret_cast<int32_t*>(Arguments[3]));
      break;
    }
    case OP_SEND: {
      Result = ::send(Arguments[0], reinterpret_cast<const void*>(Arguments[1]), Arguments[2], Arguments[3]);
      break;
    }
    case OP_RECV: {
      Result = ::recv(Arguments[0], reinterpret_cast<void*>(Arguments[1]), Arguments[2], Arguments[3]);
      break;
    }
    case OP_SENDTO: {
      Result = ::sendto(Arguments[0], reinterpret_cast<const void*>(Arguments[1]), Arguments[2], Arguments[3],
                        reinterpret_cast<struct sockaddr*>(Arguments[4]), reinterpret_cast<socklen_t>(Arguments[5]));
      break;
    }
    case OP_RECVFROM: {
      Result = ::recvfrom(Arguments[0], reinterpret_cast<void*>(Arguments[1]), Arguments[2], Arguments[3],
                          reinterpret_cast<struct sockaddr*>(Arguments[4]), reinterpret_cast<socklen_t*>(Arguments[5]));
      break;
    }
    case OP_SHUTDOWN: {
      Result = ::shutdown(Arguments[0], Arguments[1]);
      break;
    }
    case OP_SETSOCKOPT: {
      return SetSockOpt(Arguments[0], Arguments[1], Arguments[2], Arguments[3], reinterpret_cast<socklen_t>(Arguments[4]));
      break;
    }
    case OP_GETSOCKOPT: {
      return GetSockOpt(Arguments[0], Arguments[1], Arguments[2], reinterpret_cast<void*>(Arguments[3]),
                        reinterpret_cast<socklen_t*>(Arguments[4]));
      break;
    }
    case OP_SENDMSG: {
      return SendMsg(Arguments[0], reinterpret_cast<const struct msghdr32*>(Arguments[1]), Arguments[2]);
      break;
    }
    case OP_RECVMSG: {
      return RecvMsg(Arguments[0], reinterpret_cast<struct msghdr32*>(Arguments[1]), Arguments[2]);
      break;
    }
    case OP_ACCEPT4: {
      return ::accept4(Arguments[0], reinterpret_cast<struct sockaddr*>(Arguments[1]), reinterpret_cast<socklen_t*>(Arguments[2]), Arguments[3]);
      break;
    }
    case OP_RECVMMSG: {
      timespec32* timeout_ts = reinterpret_cast<timespec32*>(Arguments[4]);
      struct timespec tp64 {};
      struct timespec* timed_ptr {};
      if (timeout_ts) {
        FaultSafeUserMemAccess::VerifyIsReadable(timeout_ts, sizeof(*timeout_ts));
        tp64 = *timeout_ts;
        timed_ptr = &tp64;
      }

      uint64_t Result = RecvMMsg(Arguments[0], Arguments[1], Arguments[2], Arguments[3], timed_ptr);

      if (timeout_ts && Result != static_cast<uint64_t>(-1)) {
        FaultSafeUserMemAccess::VerifyIsWritable(timeout_ts, sizeof(*timeout_ts));
        *timeout_ts = tp64;
      }

      return Result;
      break;
    }
    case OP_SENDMMSG: {
      return SendMMsg(Arguments[0], reinterpret_cast<mmsghdr_32*>(Arguments[1]), Arguments[2], Arguments[3]);
      break;
    }
    default: LOGMAN_MSG_A_FMT("Unsupported socketcall op: {}", call); break;
    }
    SYSCALL_ERRNO();
#endif
  });

  REGISTER_SYSCALL_IMPL_X32(sendmsg, [](FEXCore::Core::CpuStateFrame* Frame, int sockfd, const struct msghdr32* msg, int flags) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestSendMsg32(Frame, sockfd, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(msg)), flags);
#else
    return SendMsg(sockfd, msg, flags);
#endif
  });

  REGISTER_SYSCALL_IMPL_X32(
    sendmmsg, [](FEXCore::Core::CpuStateFrame* Frame, int sockfd, auto_compat_ptr<mmsghdr_32> msgvec, uint32_t vlen, int flags) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
      return WafexGuestSendMMsg32(Frame, sockfd, static_cast<uint32_t>(static_cast<uintptr_t>(msgvec)), vlen, flags);
#else
      return SendMMsg(sockfd, msgvec, vlen, flags);
#endif
    });

  REGISTER_SYSCALL_IMPL_X32(recvmmsg,
                            [](FEXCore::Core::CpuStateFrame* Frame, int sockfd, auto_compat_ptr<mmsghdr_32> msgvec, uint32_t vlen,
                               int flags, timespec32* timeout_ts) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
                              return WafexGuestRecvMMsg32Time32(Frame, sockfd, static_cast<uint32_t>(static_cast<uintptr_t>(msgvec)), vlen,
                                                                  flags, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(timeout_ts)));
#else
                              struct timespec tp64 {};
                              struct timespec* timed_ptr {};
                              if (timeout_ts) {
                                FaultSafeUserMemAccess::VerifyIsReadable(timeout_ts, sizeof(*timeout_ts));
                                tp64 = *timeout_ts;
                                timed_ptr = &tp64;
                              }

                              uint64_t Result = RecvMMsg(sockfd, msgvec, vlen, flags, timed_ptr);

                              if (timeout_ts && Result != static_cast<uint64_t>(-1)) {
                                FaultSafeUserMemAccess::VerifyIsWritable(timeout_ts, sizeof(*timeout_ts));
                                *timeout_ts = tp64;
                              }

                              return Result;
#endif
                            });

  REGISTER_SYSCALL_IMPL_X32(recvmmsg_time64,
                            [](FEXCore::Core::CpuStateFrame* Frame, int sockfd, auto_compat_ptr<mmsghdr_32> msgvec, uint32_t vlen,
                               int flags, struct timespec* timeout_ts) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
                              return WafexGuestRecvMMsg32Time64(Frame, sockfd, static_cast<uint32_t>(static_cast<uintptr_t>(msgvec)), vlen,
                                                                  flags, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(timeout_ts)));
#else
                              return RecvMMsg(sockfd, msgvec, vlen, flags, timeout_ts);
#endif
                            });

  REGISTER_SYSCALL_IMPL_X32(recvmsg, [](FEXCore::Core::CpuStateFrame* Frame, int sockfd, struct msghdr32* msg, int flags) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
    return WafexGuestRecvMsg32(Frame, sockfd, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(msg)), flags);
#else
    return RecvMsg(sockfd, msg, flags);
#endif
  });

  REGISTER_SYSCALL_IMPL_X32(setsockopt,
                            [](FEXCore::Core::CpuStateFrame* Frame, int sockfd, int level, int optname, auto_compat_ptr<void> optval,
                               socklen_t optlen) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
                              return WafexGuestSetSockOpt(Frame, sockfd, level, optname,
                                                            static_cast<uint32_t>(static_cast<uintptr_t>(optval)), optlen);
#else
                              return SetSockOpt(sockfd, level, optname, optval, optlen);
#endif
                            });

  REGISTER_SYSCALL_IMPL_X32(getsockopt,
                            [](FEXCore::Core::CpuStateFrame* Frame, int sockfd, int level, int optname, auto_compat_ptr<void> optval,
                               auto_compat_ptr<socklen_t> optlen) -> uint64_t {
#if defined(ARCHITECTURE_wasm64)
                              return WafexGuestGetSockOpt(Frame, sockfd, level, optname,
                                                            static_cast<uint32_t>(static_cast<uintptr_t>(optval)),
                                                            static_cast<uint32_t>(static_cast<uintptr_t>(optlen)));
#else
                              return GetSockOpt(sockfd, level, optname, optval, optlen);
#endif
                            });
}
} // namespace FEX::HLE::x32
