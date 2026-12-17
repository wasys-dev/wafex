// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SharedFileLeaseTransport.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <limits>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace FEXCore::CPU {
namespace {

constexpr unsigned MaxInterruptedCalls = 8;
constexpr std::size_t MaxReceivedFiles = 253;
using ReceiveControlBuffer = std::array<std::byte, CMSG_SPACE(sizeof(int) * MaxReceivedFiles)>;
using SendControlBuffer = std::array<std::byte, CMSG_SPACE(sizeof(int))>;

struct AncillaryState {
  std::array<int, MaxReceivedFiles> Files {};
  std::size_t FileCount {};
  std::size_t RightsMessageCount {};
  bool HasControl {};
  bool HasUnexpectedControl {};
  bool Malformed {};
  bool Truncated {};
};

struct ReceivedPacket {
  ssize_t Length {};
  bool DataTruncated {};
  AncillaryState Ancillary;
};

void RecordReceivedFile(AncillaryState& State, int File) noexcept {
  if (File < 0) {
    State.Malformed = true;
    return;
  }
  if (State.FileCount == State.Files.size()) {
    (void)::close(File);
    State.Malformed = true;
    return;
  }
  State.Files[State.FileCount++] = File;
}

void CloseReceivedFiles(AncillaryState& State) noexcept {
  for (std::size_t Index = 0; Index < State.FileCount; ++Index) {
    (void)::close(State.Files[Index]);
  }
  State.FileCount = 0;
}

void RetainSingleReceivedFile(AncillaryState& State, int& File) noexcept {
  File = State.Files[0];
  State.FileCount = 0;
}

void ParseAncillary(msghdr& Message, const ReceiveControlBuffer& Control, AncillaryState& State) noexcept {
  State.Truncated = (Message.msg_flags & MSG_CTRUNC) != 0;
  if (Message.msg_controllen > Control.size()) {
    Message.msg_controllen = Control.size();
    State.Malformed = true;
  }
  State.HasControl = Message.msg_controllen != 0;

  std::size_t Position = 0;
  while (Position < Message.msg_controllen) {
    const std::size_t Remaining = Message.msg_controllen - Position;
    if (Remaining < CMSG_LEN(0)) {
      State.Malformed = true;
      break;
    }
    const auto* Header = reinterpret_cast<const cmsghdr*>(Control.data() + Position);
    if (Header->cmsg_len < CMSG_LEN(0)) {
      State.Malformed = true;
      break;
    }

    const auto* Data = Control.data() + Position + CMSG_LEN(0);
    const std::size_t Available = Remaining - CMSG_LEN(0);
    std::size_t DataLength = static_cast<std::size_t>(Header->cmsg_len - CMSG_LEN(0));
    if (DataLength > Available) {
      DataLength = Available;
      State.Malformed = true;
    }
    Position += std::min<std::size_t>(Remaining, CMSG_SPACE(DataLength));

    const bool IsRights = Header->cmsg_level == SOL_SOCKET && Header->cmsg_type == SCM_RIGHTS;
#ifdef SCM_PIDFD
    const bool IsPidFD = Header->cmsg_level == SOL_SOCKET && Header->cmsg_type == SCM_PIDFD;
#else
    constexpr bool IsPidFD = false;
#endif
    if (!IsRights && !IsPidFD) {
      State.HasUnexpectedControl = true;
      continue;
    }

    if (IsRights) ++State.RightsMessageCount;
    if (IsPidFD) State.HasUnexpectedControl = true;
    if (DataLength % sizeof(int) != 0) State.Malformed = true;
    const std::size_t CompleteLength = DataLength - (DataLength % sizeof(int));
    for (std::size_t Offset = 0; Offset < CompleteLength; Offset += sizeof(int)) {
      int File = -1;
      std::memcpy(&File, Data + Offset, sizeof(File));
      RecordReceivedFile(State, File);
    }
  }
}

int ReceivePacket(int Socket, void* Data, std::size_t DataSize, ReceivedPacket& Packet) noexcept {
  Packet = {};
  if (Socket < 0) {
    return -EBADF;
  }
  if (Data == nullptr && DataSize != 0) {
    return -EFAULT;
  }
  for (unsigned Attempt = 0; Attempt < MaxInterruptedCalls; ++Attempt) {
    alignas(cmsghdr) ReceiveControlBuffer Control {};
    iovec Vector {Data, DataSize};
    msghdr Message {};
    Message.msg_iov = &Vector;
    Message.msg_iovlen = 1;
    Message.msg_control = Control.data();
    Message.msg_controllen = Control.size();

    errno = 0;
    const ssize_t Result = ::recvmsg(Socket, &Message, MSG_CMSG_CLOEXEC);
    if (Result < 0) {
      if (errno == EINTR && Attempt + 1 < MaxInterruptedCalls) continue;
      return -(errno ? errno : EIO);
    }

    Packet.Length = Result;
    Packet.DataTruncated = (Message.msg_flags & MSG_TRUNC) != 0;
    ParseAncillary(Message, Control, Packet.Ancillary);
    return 0;
  }
  return -EINTR;
}

int SendPacket(int Socket, const void* Data, std::size_t DataSize, int File) noexcept {
  if (Socket < 0) {
    return -EBADF;
  }
  if (Data == nullptr && DataSize != 0) {
    return -EFAULT;
  }
  iovec Vector {const_cast<void*>(Data), DataSize};
  msghdr Message {};
  Message.msg_iov = &Vector;
  Message.msg_iovlen = 1;

  alignas(cmsghdr) SendControlBuffer Control {};
  if (File >= 0) {
    Message.msg_control = Control.data();
    Message.msg_controllen = Control.size();
    cmsghdr* Header = CMSG_FIRSTHDR(&Message);
    Header->cmsg_level = SOL_SOCKET;
    Header->cmsg_type = SCM_RIGHTS;
    Header->cmsg_len = CMSG_LEN(sizeof(File));
    std::memcpy(CMSG_DATA(Header), &File, sizeof(File));
  }

  for (unsigned Attempt = 0; Attempt < MaxInterruptedCalls; ++Attempt) {
    errno = 0;
    const ssize_t Result = ::sendmsg(Socket, &Message, MSG_NOSIGNAL);
    if (Result < 0) {
      if (errno == EINTR && Attempt + 1 < MaxInterruptedCalls) continue;
      return -(errno ? errno : EIO);
    }
    return static_cast<std::size_t>(Result) == DataSize ? 0 : -EIO;
  }
  return -EINTR;
}

int ValidatePacket(const ReceivedPacket& Packet, std::size_t ExpectedSize) noexcept {
  if (Packet.Ancillary.Truncated || Packet.DataTruncated ||
      Packet.Length != static_cast<ssize_t>(ExpectedSize))
    return -EMSGSIZE;
  if (Packet.Ancillary.Malformed || Packet.Ancillary.HasUnexpectedControl) return -EPROTO;
  return 0;
}

} // namespace

int SendSharedFileRequest(int Socket, const SharedFileRequest& Request, int File) noexcept {
  const bool IsAcquire = Request.Operation == SharedFileAcquire || Request.Operation == SharedFileAcquireWritable;
  const bool IsDescriptorFree = Request.Operation == SharedFileRelease || Request.Operation == SharedFileFlush ||
                                Request.Operation == SharedFileEndFileWrite;
  const bool IsFileFlush = Request.Operation == SharedFileFlushFile;
  const bool IsBeginWrite = Request.Operation == SharedFileBeginFileWrite;
  const bool IsBeginShrink = Request.Operation == SharedFileBeginFileShrink;
  if (Request.Reserved != 0 || (!IsAcquire && !IsDescriptorFree && !IsFileFlush && !IsBeginWrite && !IsBeginShrink) ||
      ((IsFileFlush || IsBeginWrite || Request.Operation == SharedFileEndFileWrite) && Request.Value != 0))
    return -EINVAL;
  if (IsBeginShrink && (Request.Value == 0 || Request.Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
    return -EINVAL;
  if (((IsAcquire || IsFileFlush || IsBeginWrite || IsBeginShrink) && File < 0) || (IsDescriptorFree && File != -1))
    return -EINVAL;
  return SendPacket(Socket, &Request, sizeof(Request), File);
}

int ReceiveSharedFileRequest(int Socket, SharedFileRequest& Request, int& File) noexcept {
  Request = {};
  File = -1;
  ReceivedPacket Packet;
  const int ReceiveResult = ReceivePacket(Socket, &Request, sizeof(Request), Packet);
  if (ReceiveResult < 0) return ReceiveResult;

  if (Packet.Length == 0 && !Packet.DataTruncated && !Packet.Ancillary.HasControl &&
      !Packet.Ancillary.Truncated)
    return 0;

  int Validation = ValidatePacket(Packet, sizeof(Request));
  const bool IsAcquire = Request.Operation == SharedFileAcquire || Request.Operation == SharedFileAcquireWritable;
  const bool IsDescriptorFree = Request.Operation == SharedFileRelease || Request.Operation == SharedFileFlush ||
                                Request.Operation == SharedFileEndFileWrite;
  const bool IsFileFlush = Request.Operation == SharedFileFlushFile;
  const bool IsBeginWrite = Request.Operation == SharedFileBeginFileWrite;
  const bool IsBeginShrink = Request.Operation == SharedFileBeginFileShrink;
  if (!Validation && (Request.Reserved != 0 || (!IsAcquire && !IsDescriptorFree && !IsFileFlush && !IsBeginWrite && !IsBeginShrink) ||
                      ((IsFileFlush || IsBeginWrite || Request.Operation == SharedFileEndFileWrite) && Request.Value != 0)))
    Validation = -EPROTO;
  if (!Validation && IsBeginShrink &&
      (Request.Value == 0 || Request.Value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
    Validation = -EPROTO;
  if (!Validation) {
    const auto& Ancillary = Packet.Ancillary;
    const bool HasExpectedRights = (IsAcquire || IsFileFlush || IsBeginWrite || IsBeginShrink) && Ancillary.RightsMessageCount == 1 &&
                                   Ancillary.FileCount == 1;
    const bool HasNoRights = IsDescriptorFree && !Ancillary.HasControl && Ancillary.FileCount == 0;
    if ((!HasExpectedRights && !HasNoRights) || Ancillary.HasUnexpectedControl) Validation = -EPROTO;
  }

  if (Validation) {
    CloseReceivedFiles(Packet.Ancillary);
    Request = {};
    return Validation;
  }

  if (IsAcquire || IsFileFlush || IsBeginWrite || IsBeginShrink) RetainSingleReceivedFile(Packet.Ancillary, File);
  return 1;
}

int SendSharedFileReply(int Socket, const SharedFileReply& Reply) noexcept {
  if (Reply.Status > 0) return -EINVAL;
  return SendPacket(Socket, &Reply, sizeof(Reply), -1);
}

int ReceiveSharedFileReply(int Socket, SharedFileReply& Reply) noexcept {
  Reply = {};
  ReceivedPacket Packet;
  const int ReceiveResult = ReceivePacket(Socket, &Reply, sizeof(Reply), Packet);
  if (ReceiveResult < 0) return ReceiveResult;

  if (Packet.Length == 0 && !Packet.DataTruncated && !Packet.Ancillary.HasControl &&
      !Packet.Ancillary.Truncated)
    return 0;

  int Validation = ValidatePacket(Packet, sizeof(Reply));
  if (!Validation && Reply.Status > 0) Validation = -EPROTO;
  if (!Validation && Packet.Ancillary.HasControl) Validation = -EPROTO;
  if (Validation) {
    CloseReceivedFiles(Packet.Ancillary);
    Reply = {};
    return Validation;
  }
  return 1;
}

} // namespace FEXCore::CPU
