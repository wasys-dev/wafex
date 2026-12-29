// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sys/socket.h>
#include <unistd.h>

namespace FEX::HLE::x32 {

inline constexpr std::size_t kCompatCmsghdr32Size = 12;
inline constexpr std::size_t kHostControlSliceAlign = alignof(struct cmsghdr);

[[nodiscard]] constexpr bool AlignHostControlOffset(std::size_t Offset, std::size_t& OutAligned) noexcept {
  constexpr std::size_t Align = kHostControlSliceAlign;
  static_assert(Align != 0 && (Align & (Align - 1)) == 0);
  constexpr std::size_t Mask = Align - 1;
  if (Offset > std::numeric_limits<std::size_t>::max() - Mask) {
    return false;
  }
  OutAligned = (Offset + Mask) & ~Mask;
  return true;
}

[[nodiscard]] constexpr bool ReserveAlignedHostControlSlice(std::size_t& RunningOffset, std::size_t GuestControlLen,
                                                            std::size_t& OutOffset, std::size_t& OutCap) noexcept {
  if (GuestControlLen == 0) {
    OutOffset = RunningOffset;
    OutCap = 0;
    return true;
  }
  if (GuestControlLen > std::numeric_limits<std::size_t>::max() / 2) {
    return false;
  }
  const std::size_t Cap = GuestControlLen * 2;
  std::size_t AlignedOffset {};
  if (!AlignHostControlOffset(RunningOffset, AlignedOffset)) {
    return false;
  }
  if (AlignedOffset > std::numeric_limits<std::size_t>::max() - Cap) {
    return false;
  }
  OutOffset = AlignedOffset;
  OutCap = Cap;
  RunningOffset = AlignedOffset + Cap;
  return true;
}

[[nodiscard]] constexpr int ValidateRecvMsg32GuestOutputs(bool HasName, std::size_t NameLen, bool HasIOVec, std::size_t IOVecLen,
                                                          bool HasControl, std::size_t ControlLen) noexcept {
  if (NameLen != 0 && !HasName) {
    return -EFAULT;
  }
  if (IOVecLen != 0 && !HasIOVec) {
    return -EFAULT;
  }
  if (ControlLen != 0 && !HasControl) {
    return -EFAULT;
  }
  return 0;
}

[[nodiscard]] inline bool IsScmFdControlMessage(const struct cmsghdr* Cmsg) noexcept {
  if (Cmsg == nullptr || Cmsg->cmsg_level != SOL_SOCKET) {
    return false;
  }
  if (Cmsg->cmsg_type == SCM_RIGHTS) {
    return true;
  }
#ifdef SCM_PIDFD
  if (Cmsg->cmsg_type == SCM_PIDFD) {
    return true;
  }
#endif
#ifdef SCM_PIDFD_THREAD
  if (Cmsg->cmsg_type == SCM_PIDFD_THREAD) {
    return true;
  }
#endif
  return false;
}

inline void CloseCmsgDescriptors(const struct cmsghdr* Cmsg, std::size_t HostHeaderLen, std::size_t StartFdIndex) noexcept {
  if (Cmsg == nullptr || Cmsg->cmsg_len < HostHeaderLen) {
    return;
  }
  const int SavedErrno = errno;
  const std::size_t DataLen = Cmsg->cmsg_len - HostHeaderLen;
  const std::size_t TotalFds = DataLen / sizeof(int);
  const auto* DataPtr = reinterpret_cast<const unsigned char*>(CMSG_DATA(const_cast<struct cmsghdr*>(Cmsg)));
  for (std::size_t Index = StartFdIndex; Index < TotalFds; ++Index) {
    int Descriptor {-1};
    std::memcpy(&Descriptor, DataPtr + Index * sizeof(int), sizeof(Descriptor));
    if (Descriptor >= 0) {
      (void)::close(Descriptor);
    }
  }
  errno = SavedErrno;
}

inline void WriteCompatCmsghdr32(std::uint8_t* Dest, std::uint32_t Len, std::int32_t Level, std::int32_t Type) noexcept {
  std::memcpy(Dest + 0, &Len, sizeof(Len));
  std::memcpy(Dest + 4, &Level, sizeof(Level));
  std::memcpy(Dest + 8, &Type, sizeof(Type));
}

// Converts host control messages into a 32-bit guest control buffer.
// Preserves the fitting prefix of SCM_RIGHTS (and SCM_PIDFD) descriptors on
// truncation, sets MSG_CTRUNC, and closes every undisclosed live descriptor
// across the current and all subsequent control messages (including when the
// guest control buffer is null or zero-length).
inline void ConvertHostControlToGuest32(std::uint8_t* GuestControl, std::size_t OrigGuestControlLen,
                                        std::uint32_t& OutGuestControlLen, std::int32_t& OutGuestMsgFlags,
                                        struct msghdr& Host) noexcept {
  if (Host.msg_controllen == 0 || Host.msg_control == nullptr) {
    OutGuestControlLen = 0;
    return;
  }

  const std::size_t HostHeaderLen = CMSG_LEN(0);
  std::size_t GuestOffset = 0;
  bool OutputStopped = (GuestControl == nullptr || OrigGuestControlLen == 0);
  bool Truncated = false;

  for (struct cmsghdr* Cmsg = CMSG_FIRSTHDR(&Host); Cmsg != nullptr; Cmsg = CMSG_NXTHDR(&Host, Cmsg)) {
    if (Cmsg->cmsg_len < HostHeaderLen) {
      Truncated = true;
      break;
    }

    const std::size_t DataLen = Cmsg->cmsg_len - HostHeaderLen;
    const bool IsFdCmsg = IsScmFdControlMessage(Cmsg);
    const std::size_t TotalFds = IsFdCmsg ? (DataLen / sizeof(int)) : 0;

    if (OutputStopped) {
      Truncated = true;
      if (IsFdCmsg) {
        CloseCmsgDescriptors(Cmsg, HostHeaderLen, 0);
      }
      continue;
    }

    const std::size_t GuestRemaining = OrigGuestControlLen - GuestOffset;
    if (IsFdCmsg) {
      if (GuestRemaining < kCompatCmsghdr32Size) {
        OutputStopped = true;
        Truncated = true;
        CloseCmsgDescriptors(Cmsg, HostHeaderLen, 0);
        continue;
      }

      const std::size_t MaxFitFds = (GuestRemaining - kCompatCmsghdr32Size) / sizeof(int);
      const std::size_t FitFds = std::min(TotalFds, MaxFitFds);
      if (FitFds > 0 || TotalFds == 0) {
        const std::size_t PublishedDataLen = FitFds * sizeof(int);
        const std::size_t GuestLen = kCompatCmsghdr32Size + PublishedDataLen;
        std::uint8_t* Dest = GuestControl + GuestOffset;
        WriteCompatCmsghdr32(Dest, static_cast<std::uint32_t>(GuestLen), Cmsg->cmsg_level, Cmsg->cmsg_type);
        if (PublishedDataLen != 0) {
          std::memcpy(Dest + kCompatCmsghdr32Size, CMSG_DATA(Cmsg), PublishedDataLen);
        }

        const std::size_t GuestSpace = (GuestLen + 3) & ~std::size_t {3};
        if (GuestSpace < GuestLen || GuestSpace > GuestRemaining) {
          GuestOffset = OrigGuestControlLen;
          OutputStopped = true;
        } else {
          GuestOffset += GuestSpace;
        }
      }

      if (FitFds < TotalFds) {
        OutputStopped = true;
        Truncated = true;
        CloseCmsgDescriptors(Cmsg, HostHeaderLen, FitFds);
      }
      continue;
    }

    if (GuestRemaining < kCompatCmsghdr32Size || DataLen > GuestRemaining - kCompatCmsghdr32Size) {
      OutputStopped = true;
      Truncated = true;
      continue;
    }

    const std::size_t GuestLen = kCompatCmsghdr32Size + DataLen;
    std::uint8_t* Dest = GuestControl + GuestOffset;
    WriteCompatCmsghdr32(Dest, static_cast<std::uint32_t>(GuestLen), Cmsg->cmsg_level, Cmsg->cmsg_type);
    if (DataLen != 0) {
      std::memcpy(Dest + kCompatCmsghdr32Size, CMSG_DATA(Cmsg), DataLen);
    }

    const std::size_t GuestSpace = (GuestLen + 3) & ~std::size_t {3};
    if (GuestSpace < GuestLen || GuestSpace > GuestRemaining) {
      GuestOffset = OrigGuestControlLen;
      OutputStopped = true;
    } else {
      GuestOffset += GuestSpace;
    }
  }

  if (Truncated) {
    OutGuestMsgFlags |= MSG_CTRUNC;
  }
  OutGuestControlLen = static_cast<std::uint32_t>(GuestOffset);
}

} // namespace FEX::HLE::x32
