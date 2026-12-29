// SPDX-License-Identifier: MIT
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace Wafex {

// Closes every SCM_RIGHTS descriptor across all control messages in Msg while
// guarding against malformed headers (cmsg_len < CMSG_LEN(0)), reading FDs via
// memcpy (strict-aliasing-safe), and preserving errno.
inline void CloseAllZygoteControlFds(struct msghdr& Msg) noexcept {
  if (Msg.msg_control == nullptr || Msg.msg_controllen == 0) {
    return;
  }
  const int SavedErrno = errno;
  const std::size_t HeaderLen = CMSG_LEN(0);
  for (struct cmsghdr* Cmsg = CMSG_FIRSTHDR(&Msg); Cmsg != nullptr; Cmsg = CMSG_NXTHDR(&Msg, Cmsg)) {
    if (Cmsg->cmsg_len < HeaderLen) {
      break;
    }
    if (Cmsg->cmsg_level != SOL_SOCKET || Cmsg->cmsg_type != SCM_RIGHTS) {
      continue;
    }
    const std::size_t PayloadLen = Cmsg->cmsg_len - HeaderLen;
    const std::size_t Count = PayloadLen / sizeof(int);
    const auto* DataPtr = reinterpret_cast<const unsigned char*>(CMSG_DATA(Cmsg));
    for (std::size_t i = 0; i < Count; ++i) {
      int Fd {-1};
      std::memcpy(&Fd, DataPtr + i * sizeof(int), sizeof(Fd));
      if (Fd >= 0) {
        (void)::close(Fd);
      }
    }
  }
  errno = SavedErrno;
}

// Extracts up to MaxFds SCM_RIGHTS descriptors from all control messages in Msg.
// Closes all excess descriptors, malformed-message tails, and all descriptors
// when MSG_CTRUNC is set (returning OutTruncated = true) without leaking any FD.
inline void ExtractAndCloseZygoteControlFds(struct msghdr& Msg, std::size_t MaxFds,
                                            std::vector<int>& OutFds, bool& OutTruncated) noexcept {
  OutFds.clear();
  OutTruncated = (Msg.msg_flags & MSG_CTRUNC) != 0;
  if (Msg.msg_control == nullptr || Msg.msg_controllen == 0) {
    return;
  }
  if (OutTruncated) {
    CloseAllZygoteControlFds(Msg);
    return;
  }

  const int SavedErrno = errno;
  const std::size_t HeaderLen = CMSG_LEN(0);
  for (struct cmsghdr* Cmsg = CMSG_FIRSTHDR(&Msg); Cmsg != nullptr; Cmsg = CMSG_NXTHDR(&Msg, Cmsg)) {
    if (Cmsg->cmsg_len < HeaderLen) {
      OutTruncated = true;
      break;
    }
    if (Cmsg->cmsg_level != SOL_SOCKET || Cmsg->cmsg_type != SCM_RIGHTS) {
      continue;
    }
    const std::size_t PayloadLen = Cmsg->cmsg_len - HeaderLen;
    const std::size_t Count = PayloadLen / sizeof(int);
    const auto* DataPtr = reinterpret_cast<const unsigned char*>(CMSG_DATA(Cmsg));
    for (std::size_t i = 0; i < Count; ++i) {
      int Fd {-1};
      std::memcpy(&Fd, DataPtr + i * sizeof(int), sizeof(Fd));
      if (OutFds.size() < MaxFds) {
        try {
          OutFds.push_back(Fd);
        } catch (...) {
          OutTruncated = true;
          if (Fd >= 0) {
            (void)::close(Fd);
          }
        }
      } else {
        OutTruncated = true;
        if (Fd >= 0) {
          (void)::close(Fd);
        }
      }
    }
  }
  if (OutTruncated && (Msg.msg_flags & MSG_CTRUNC) != 0) {
    for (int Fd : OutFds) {
      if (Fd >= 0) {
        (void)::close(Fd);
      }
    }
    OutFds.clear();
  }
  errno = SavedErrno;
}

// Overflow-safe computation of the serialized zygote request payload length.
[[nodiscard]] inline bool ComputeZygotePayloadSize(std::size_t CwdSize,
                                                   const std::vector<std::string>& Argv,
                                                   const std::vector<std::string>& Envp,
                                                   std::size_t MaxPayloadBytes,
                                                   std::size_t& OutPayloadSize) noexcept {
  if (CwdSize > MaxPayloadBytes) {
    return false;
  }
  std::size_t Total = CwdSize;
  auto AddCString = [&](const std::string& Str) noexcept -> bool {
    const std::size_t Remaining = MaxPayloadBytes - Total;
    if (Remaining == 0 || Str.size() > Remaining - 1) {
      return false;
    }
    Total += Str.size() + 1;
    return true;
  };
  for (const auto& A : Argv) {
    if (!AddCString(A)) {
      return false;
    }
  }
  for (const auto& E : Envp) {
    if (!AddCString(E)) {
      return false;
    }
  }
  OutPayloadSize = Total;
  return true;
}

} // namespace Wafex
