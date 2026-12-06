// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestMessageControl.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/HostSyscall.h"
#include "FEXWasm/UserMemory.h"

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
struct X86_64Ipc64Permission {
  std::int32_t Key;
  std::uint32_t UID;
  std::uint32_t GID;
  std::uint32_t CreatorUID;
  std::uint32_t CreatorGID;
  std::uint32_t Mode;
  std::uint16_t Sequence;
  std::uint16_t Pad;
  std::uint64_t Unused1;
  std::uint64_t Unused2;
};

struct X86_64Msqid64DS {
  X86_64Ipc64Permission Permission;
  std::int64_t SendTime;
  std::int64_t ReceiveTime;
  std::int64_t ChangeTime;
  std::uint64_t CurrentBytes;
  std::uint64_t MessageCount;
  std::uint64_t QueueBytes;
  std::int32_t LastSendPID;
  std::int32_t LastReceivePID;
  std::uint64_t Unused4;
  std::uint64_t Unused5;
};

struct X86_64MsgInfo {
  std::int32_t MessagePool;
  std::int32_t MessageMap;
  std::int32_t MessageMax;
  std::int32_t MessageQueueBytes;
  std::int32_t MessageQueueCount;
  std::int32_t SegmentSize;
  std::int32_t MessageTotal;
  std::uint16_t SegmentCount;
  std::uint16_t Padding;
};

struct CompatIpcPermission32 {
  std::int32_t Key;
  std::uint16_t UID;
  std::uint16_t GID;
  std::uint16_t CreatorUID;
  std::uint16_t CreatorGID;
  std::uint16_t Mode;
  std::uint16_t Sequence;
};

struct CompatIpcPermission64 {
  std::uint32_t Key;
  std::uint32_t UID;
  std::uint32_t GID;
  std::uint32_t CreatorUID;
  std::uint32_t CreatorGID;
  std::uint16_t Mode;
  std::uint16_t Pad1;
  std::uint16_t Sequence;
  std::uint16_t Pad2;
  std::uint32_t Unused[2];
};

struct CompatMsqidDS32 {
  CompatIpcPermission32 Permission;
  std::uint32_t FirstMessage;
  std::uint32_t LastMessage;
  std::int32_t SendTime;
  std::int32_t ReceiveTime;
  std::int32_t ChangeTime;
  std::uint32_t LongCurrentBytes;
  std::uint32_t LongQueueBytes;
  std::uint16_t CurrentBytes;
  std::uint16_t MessageCount;
  std::uint16_t QueueBytes;
  std::uint16_t LastSendPID;
  std::uint16_t LastReceivePID;
};

struct CompatMsqidDS64 {
  CompatIpcPermission64 Permission;
  std::uint32_t SendTime;
  std::uint32_t SendTimeHigh;
  std::uint32_t ReceiveTime;
  std::uint32_t ReceiveTimeHigh;
  std::uint32_t ChangeTime;
  std::uint32_t ChangeTimeHigh;
  std::uint32_t CurrentBytes;
  std::uint32_t MessageCount;
  std::uint32_t QueueBytes;
  std::uint32_t LastSendPID;
  std::uint32_t LastReceivePID;
  std::uint32_t Unused[2];
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little);

static_assert(sizeof(X86_64Ipc64Permission) == 48);
static_assert(offsetof(X86_64Ipc64Permission, Key) == 0);
static_assert(offsetof(X86_64Ipc64Permission, UID) == 4);
static_assert(offsetof(X86_64Ipc64Permission, GID) == 8);
static_assert(offsetof(X86_64Ipc64Permission, CreatorUID) == 12);
static_assert(offsetof(X86_64Ipc64Permission, CreatorGID) == 16);
static_assert(offsetof(X86_64Ipc64Permission, Mode) == 20);
static_assert(offsetof(X86_64Ipc64Permission, Sequence) == 24);
static_assert(offsetof(X86_64Ipc64Permission, Pad) == 26);
static_assert(offsetof(X86_64Ipc64Permission, Unused1) == 32);
static_assert(offsetof(X86_64Ipc64Permission, Unused2) == 40);

static_assert(sizeof(X86_64Msqid64DS) == 120);
static_assert(offsetof(X86_64Msqid64DS, Permission) == 0);
static_assert(offsetof(X86_64Msqid64DS, SendTime) == 48);
static_assert(offsetof(X86_64Msqid64DS, ReceiveTime) == 56);
static_assert(offsetof(X86_64Msqid64DS, ChangeTime) == 64);
static_assert(offsetof(X86_64Msqid64DS, CurrentBytes) == 72);
static_assert(offsetof(X86_64Msqid64DS, MessageCount) == 80);
static_assert(offsetof(X86_64Msqid64DS, QueueBytes) == 88);
static_assert(offsetof(X86_64Msqid64DS, LastSendPID) == 96);
static_assert(offsetof(X86_64Msqid64DS, LastReceivePID) == 100);
static_assert(offsetof(X86_64Msqid64DS, Unused4) == 104);
static_assert(offsetof(X86_64Msqid64DS, Unused5) == 112);

static_assert(sizeof(struct ipc_perm) == sizeof(X86_64Ipc64Permission));
static_assert(offsetof(struct ipc_perm, uid) == offsetof(X86_64Ipc64Permission, UID));
static_assert(offsetof(struct ipc_perm, gid) == offsetof(X86_64Ipc64Permission, GID));
static_assert(offsetof(struct ipc_perm, mode) == offsetof(X86_64Ipc64Permission, Mode));
static_assert(sizeof(struct msqid_ds) == sizeof(X86_64Msqid64DS));
static_assert(offsetof(struct msqid_ds, msg_perm) == offsetof(X86_64Msqid64DS, Permission));
static_assert(offsetof(struct msqid_ds, msg_stime) == offsetof(X86_64Msqid64DS, SendTime));
static_assert(offsetof(struct msqid_ds, msg_rtime) == offsetof(X86_64Msqid64DS, ReceiveTime));
static_assert(offsetof(struct msqid_ds, msg_ctime) == offsetof(X86_64Msqid64DS, ChangeTime));
static_assert(offsetof(struct msqid_ds, msg_cbytes) == offsetof(X86_64Msqid64DS, CurrentBytes));
static_assert(offsetof(struct msqid_ds, msg_qnum) == offsetof(X86_64Msqid64DS, MessageCount));
static_assert(offsetof(struct msqid_ds, msg_qbytes) == offsetof(X86_64Msqid64DS, QueueBytes));
static_assert(offsetof(struct msqid_ds, msg_lspid) == offsetof(X86_64Msqid64DS, LastSendPID));
static_assert(offsetof(struct msqid_ds, msg_lrpid) == offsetof(X86_64Msqid64DS, LastReceivePID));
static_assert(offsetof(struct msqid_ds, __unused) == offsetof(X86_64Msqid64DS, Unused4));

static_assert(sizeof(struct msginfo) == sizeof(X86_64MsgInfo));
static_assert(sizeof(X86_64MsgInfo) == 32);
static_assert(offsetof(struct msginfo, msgpool) == offsetof(X86_64MsgInfo, MessagePool));
static_assert(offsetof(struct msginfo, msgmap) == offsetof(X86_64MsgInfo, MessageMap));
static_assert(offsetof(struct msginfo, msgmax) == offsetof(X86_64MsgInfo, MessageMax));
static_assert(offsetof(struct msginfo, msgmnb) == offsetof(X86_64MsgInfo, MessageQueueBytes));
static_assert(offsetof(struct msginfo, msgmni) == offsetof(X86_64MsgInfo, MessageQueueCount));
static_assert(offsetof(struct msginfo, msgssz) == offsetof(X86_64MsgInfo, SegmentSize));
static_assert(offsetof(struct msginfo, msgtql) == offsetof(X86_64MsgInfo, MessageTotal));
static_assert(offsetof(struct msginfo, msgseg) == offsetof(X86_64MsgInfo, SegmentCount));
static_assert(offsetof(X86_64MsgInfo, Padding) == 30);

static_assert(sizeof(CompatIpcPermission32) == 16);
static_assert(offsetof(CompatIpcPermission32, Key) == 0);
static_assert(offsetof(CompatIpcPermission32, UID) == 4);
static_assert(offsetof(CompatIpcPermission32, GID) == 6);
static_assert(offsetof(CompatIpcPermission32, CreatorUID) == 8);
static_assert(offsetof(CompatIpcPermission32, CreatorGID) == 10);
static_assert(offsetof(CompatIpcPermission32, Mode) == 12);
static_assert(offsetof(CompatIpcPermission32, Sequence) == 14);
static_assert(sizeof(CompatIpcPermission64) == 36);
static_assert(offsetof(CompatIpcPermission64, Key) == 0);
static_assert(offsetof(CompatIpcPermission64, UID) == 4);
static_assert(offsetof(CompatIpcPermission64, GID) == 8);
static_assert(offsetof(CompatIpcPermission64, CreatorUID) == 12);
static_assert(offsetof(CompatIpcPermission64, CreatorGID) == 16);
static_assert(offsetof(CompatIpcPermission64, Mode) == 20);
static_assert(offsetof(CompatIpcPermission64, Sequence) == 24);
static_assert(offsetof(CompatIpcPermission64, Unused) == 28);

static_assert(sizeof(CompatMsqidDS32) == 56);
static_assert(offsetof(CompatMsqidDS32, Permission) == 0);
static_assert(offsetof(CompatMsqidDS32, SendTime) == 24);
static_assert(offsetof(CompatMsqidDS32, LongCurrentBytes) == 36);
static_assert(offsetof(CompatMsqidDS32, LongQueueBytes) == 40);
static_assert(offsetof(CompatMsqidDS32, CurrentBytes) == 44);
static_assert(offsetof(CompatMsqidDS32, MessageCount) == 46);
static_assert(offsetof(CompatMsqidDS32, QueueBytes) == 48);
static_assert(offsetof(CompatMsqidDS32, LastSendPID) == 50);
static_assert(offsetof(CompatMsqidDS32, LastReceivePID) == 52);
static_assert(sizeof(CompatMsqidDS64) == 88);
static_assert(offsetof(CompatMsqidDS64, Permission) == 0);
static_assert(offsetof(CompatMsqidDS64, SendTime) == 36);
static_assert(offsetof(CompatMsqidDS64, SendTimeHigh) == 40);
static_assert(offsetof(CompatMsqidDS64, ReceiveTime) == 44);
static_assert(offsetof(CompatMsqidDS64, ReceiveTimeHigh) == 48);
static_assert(offsetof(CompatMsqidDS64, ChangeTime) == 52);
static_assert(offsetof(CompatMsqidDS64, ChangeTimeHigh) == 56);
static_assert(offsetof(CompatMsqidDS64, CurrentBytes) == 60);
static_assert(offsetof(CompatMsqidDS64, MessageCount) == 64);
static_assert(offsetof(CompatMsqidDS64, QueueBytes) == 68);
static_assert(offsetof(CompatMsqidDS64, LastSendPID) == 72);
static_assert(offsetof(CompatMsqidDS64, LastReceivePID) == 76);
static_assert(offsetof(CompatMsqidDS64, Unused) == 80);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t SyscallError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

const void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address));
}

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

bool CopyFromGuest(void* Destination, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (!ValidateGuestBuffer(GuestAddress, Size)) {
    return false;
  }
  return FEXWasmCopyFromUser(Destination, GuestPointer(GuestAddress), Size) == 0;
}

bool CopyToGuest(std::uint64_t GuestAddress, const void* Source, std::size_t Size) noexcept {
  if (!ValidateGuestBuffer(GuestAddress, Size)) {
    return false;
  }
  return FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), Source, Size) == 0;
}

std::uint64_t RunRawMessageControl(std::int32_t MessageID, std::int32_t Command, const void* Buffer) noexcept {
  // x86-64 has IPC_64 == 0; msgctl's syscall entry supplies IPC_64 as the
  // version argument. The command itself is matched exactly, so do not mask or
  // add 0x100 here.
  errno = 0;
  const long Result = FEXWasm::HostSyscall(SYS_msgctl, MessageID, Command, static_cast<long>(reinterpret_cast<std::uintptr_t>(Buffer)));
  return Result == -1 ? SyscallError() : static_cast<std::uint64_t>(Result);
}

std::uint64_t MessageControl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::int32_t Command,
                             std::uint64_t GuestBuffer) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // ksys_msgctl checks these before interpreting the command or touching buf.
  if (MessageID < 0 || Command < 0) {
    return ErrorResult(EINVAL);
  }

  switch (Command) {
  case IPC_STAT:
  case MSG_STAT:
  case MSG_STAT_ANY: {
    struct msqid_ds Information {};
    const std::uint64_t Result = RunRawMessageControl(MessageID, Command, &Information);
    if (static_cast<std::int64_t>(Result) < 0) {
      return Result;
    }
    if (!CopyToGuest(GuestBuffer, &Information, sizeof(Information))) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }
  case IPC_INFO:
  case MSG_INFO: {
    struct msginfo Information {};
    const std::uint64_t Result = RunRawMessageControl(MessageID, Command, &Information);
    if (static_cast<std::int64_t>(Result) < 0) {
      return Result;
    }
    if (!CopyToGuest(GuestBuffer, &Information, sizeof(Information))) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }
  case IPC_SET: {
    struct msqid_ds GuestInformation {};
    if (!CopyFromGuest(&GuestInformation, GuestBuffer, sizeof(GuestInformation))) {
      return ErrorResult(EFAULT);
    }

    // Linux copies the full 120-byte x86-64 object, then consumes only these
    // fields in msgctl_down. Pass a zeroed wire object containing those fields.
    struct msqid_ds Information {};
    Information.msg_perm.uid = GuestInformation.msg_perm.uid;
    Information.msg_perm.gid = GuestInformation.msg_perm.gid;
    Information.msg_perm.mode = GuestInformation.msg_perm.mode;
    Information.msg_qbytes = GuestInformation.msg_qbytes;
    return RunRawMessageControl(MessageID, Command, &Information);
  }
  default:
    // IPC_RMID and unknown commands do not access buf in ksys_msgctl. Passing
    // null keeps the guest numeric address out of the host syscall entirely.
    return RunRawMessageControl(MessageID, Command, nullptr);
  }
}

bool AddCompatGuestOffset(std::uint32_t Base, std::size_t Offset, std::uint32_t& Result) noexcept {
  if (Offset > UINT32_MAX - Base) {
    return false;
  }
  Result = Base + static_cast<std::uint32_t>(Offset);
  return true;
}

std::uint64_t MessageControl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID,
                               std::int32_t GuestCommand, std::uint32_t GuestBuffer, bool Direct = false) {
  // compat_ksys_msgctl rejects negative IDs/commands before command decode or
  // any attempt to copy a guest buffer.
  if (MessageID < 0 || GuestCommand < 0) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  constexpr std::int32_t IPC64CommandBit = 0x100;
  const bool IPC64 = Direct || (GuestCommand & IPC64CommandBit) != 0;
  const std::int32_t Command = GuestCommand & ~IPC64CommandBit;
  const std::int32_t RawCommand = Direct ? GuestCommand : Command;
  const void* GuestReadPointer = GuestPointer(GuestBuffer);
  void* GuestWritePointer = reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer));

  switch (Command) {
  case IPC_STAT:
  case MSG_STAT:
  case MSG_STAT_ANY: {
    X86_64Msqid64DS Information {};
    // Direct compat msgctl dispatches using cmd & ~IPC_64, but passes the
    // unmodified command into msgctl_stat. With IPC_64 set, that changes the
    // lookup from index-based MSG_STAT to ID-based IPC_STAT and returns the
    // full queue ID. The native 64-bit host syscall cannot express this
    // compat-specific combination, so issue the equivalent IPC_STAT query.
    const bool DirectIPC64 = Direct && (GuestCommand & IPC64CommandBit) != 0;
    const std::int32_t HostCommand = DirectIPC64 ? IPC_STAT : Command;
    const std::uint64_t Result = RunRawMessageControl(MessageID, HostCommand, &Information);
    if (std::bit_cast<std::int64_t>(Result) < 0) {
      return Result;
    }

    if (IPC64) {
      CompatMsqidDS64 GuestInformation {};
      std::memset(&GuestInformation, 0, sizeof(GuestInformation));
      GuestInformation.Permission = {
        std::bit_cast<std::uint32_t>(Information.Permission.Key),
        Information.Permission.UID,
        Information.Permission.GID,
        Information.Permission.CreatorUID,
        Information.Permission.CreatorGID,
        static_cast<std::uint16_t>(Information.Permission.Mode),
        0,
        Information.Permission.Sequence,
        0,
        {0, 0},
      };
      const std::uint64_t SendTime = std::bit_cast<std::uint64_t>(Information.SendTime);
      const std::uint64_t ReceiveTime = std::bit_cast<std::uint64_t>(Information.ReceiveTime);
      const std::uint64_t ChangeTime = std::bit_cast<std::uint64_t>(Information.ChangeTime);
      GuestInformation.SendTime = static_cast<std::uint32_t>(SendTime);
      GuestInformation.SendTimeHigh = static_cast<std::uint32_t>(SendTime >> 32);
      GuestInformation.ReceiveTime = static_cast<std::uint32_t>(ReceiveTime);
      GuestInformation.ReceiveTimeHigh = static_cast<std::uint32_t>(ReceiveTime >> 32);
      GuestInformation.ChangeTime = static_cast<std::uint32_t>(ChangeTime);
      GuestInformation.ChangeTimeHigh = static_cast<std::uint32_t>(ChangeTime >> 32);
      GuestInformation.CurrentBytes = static_cast<std::uint32_t>(Information.CurrentBytes);
      GuestInformation.MessageCount = static_cast<std::uint32_t>(Information.MessageCount);
      GuestInformation.QueueBytes = static_cast<std::uint32_t>(Information.QueueBytes);
      GuestInformation.LastSendPID = std::bit_cast<std::uint32_t>(Information.LastSendPID);
      GuestInformation.LastReceivePID = std::bit_cast<std::uint32_t>(Information.LastReceivePID);
      if (!CopyToGuest(GuestBuffer, &GuestInformation, sizeof(GuestInformation))) {
        return ErrorResult(EFAULT);
      }
    } else {
      CompatMsqidDS32 GuestInformation {};
      // The old compat record ends with two bytes of structure padding;
      // initialize the complete wire object like the kernel's memset path.
      std::memset(&GuestInformation, 0, sizeof(GuestInformation));
      GuestInformation.Permission = {
        Information.Permission.Key,
        static_cast<std::uint16_t>(Information.Permission.UID),
        static_cast<std::uint16_t>(Information.Permission.GID),
        static_cast<std::uint16_t>(Information.Permission.CreatorUID),
        static_cast<std::uint16_t>(Information.Permission.CreatorGID),
        static_cast<std::uint16_t>(Information.Permission.Mode),
        Information.Permission.Sequence,
      };
      GuestInformation.SendTime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Information.SendTime));
      GuestInformation.ReceiveTime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Information.ReceiveTime));
      GuestInformation.ChangeTime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Information.ChangeTime));
      // The compat kernel assigns these u64 values to 16-bit fields. Its
      // long-byte fields and pointer placeholders remain zero-initialized.
      GuestInformation.CurrentBytes = static_cast<std::uint16_t>(Information.CurrentBytes);
      GuestInformation.MessageCount = static_cast<std::uint16_t>(Information.MessageCount);
      GuestInformation.QueueBytes = static_cast<std::uint16_t>(Information.QueueBytes);
      GuestInformation.LastSendPID = static_cast<std::uint16_t>(Information.LastSendPID);
      GuestInformation.LastReceivePID = static_cast<std::uint16_t>(Information.LastReceivePID);
      if (!CopyToGuest(GuestBuffer, &GuestInformation, sizeof(GuestInformation))) {
        return ErrorResult(EFAULT);
      }
    }
    return DirectIPC64 ? static_cast<std::uint64_t>(MessageID) : Result;
  }
  case IPC_INFO:
  case MSG_INFO: {
    X86_64MsgInfo Information {};
    // compat msgctl_info treats only the exact MSG_INFO command specially.
    // A direct command carrying IPC_64 therefore follows IPC_INFO semantics.
    const std::int32_t HostCommand = Direct && (GuestCommand & IPC64CommandBit) != 0 ? IPC_INFO : Command;
    const std::uint64_t Result = RunRawMessageControl(MessageID, HostCommand, &Information);
    if (std::bit_cast<std::int64_t>(Result) < 0) {
      return Result;
    }
    // struct msginfo has the same fixed-width 32-byte layout for compat and
    // native Linux ABIs; the zeroed tail padding must not leak host bytes.
    if (!CopyToGuest(GuestBuffer, &Information, sizeof(Information))) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }
  case IPC_SET: {
    X86_64Msqid64DS Information {};
    if (IPC64) {
      CompatIpcPermission64 GuestPermission {};
      if (!CopyFromGuest(&GuestPermission, GuestBuffer, sizeof(GuestPermission))) {
        return ErrorResult(EFAULT);
      }
      std::uint32_t QueueBytesAddress {};
      if (!AddCompatGuestOffset(GuestBuffer, offsetof(CompatMsqidDS64, QueueBytes), QueueBytesAddress)) {
        return ErrorResult(EFAULT);
      }
      std::uint32_t QueueBytes {};
      if (!CopyFromGuest(&QueueBytes, QueueBytesAddress, sizeof(QueueBytes))) {
        return ErrorResult(EFAULT);
      }
      Information.Permission.UID = GuestPermission.UID;
      Information.Permission.GID = GuestPermission.GID;
      Information.Permission.Mode = GuestPermission.Mode;
      Information.QueueBytes = QueueBytes;
    } else {
      CompatIpcPermission32 GuestPermission {};
      if (!CopyFromGuest(&GuestPermission, GuestBuffer, sizeof(GuestPermission))) {
        return ErrorResult(EFAULT);
      }
      std::uint32_t QueueBytesAddress {};
      if (!AddCompatGuestOffset(GuestBuffer, offsetof(CompatMsqidDS32, QueueBytes), QueueBytesAddress)) {
        return ErrorResult(EFAULT);
      }
      std::uint16_t QueueBytes {};
      if (!CopyFromGuest(&QueueBytes, QueueBytesAddress, sizeof(QueueBytes))) {
        return ErrorResult(EFAULT);
      }
      Information.Permission.UID = GuestPermission.UID;
      Information.Permission.GID = GuestPermission.GID;
      Information.Permission.Mode = GuestPermission.Mode;
      Information.QueueBytes = QueueBytes;
    }

    // The compat kernel reads only ipc_perm and msg_qbytes before checking the
    // queue ID/permissions. All other input fields are intentionally ignored.
    return RunRawMessageControl(MessageID, RawCommand, &Information);
  }
  default:
    // The old ipc multiplexer parses and removes IPC_64 before the compat
    // helper. A direct syscall keeps the raw command: in particular
    // IPC_RMID|IPC_64 is invalid and must not remove the queue.
    return RunRawMessageControl(MessageID, RawCommand, nullptr);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID,
                                                                        std::int32_t Command, std::uint64_t GuestBuffer) {
  return MessageControl(Frame, MessageID, Command, GuestBuffer);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID,
                                                                        std::int32_t GuestCommand, std::uint32_t GuestBuffer) {
  return MessageControl32(Frame, MessageID, GuestCommand, GuestBuffer);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgctlDirect32(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t MessageID,
                                                                              std::int32_t Command,
                                                                              std::uint32_t GuestBuffer) {
  // The direct compat msgctl entry fixes the structure version to IPC_64.
  // Preserve the raw command for operation-specific compat behavior.
  return MessageControl32(Frame, MessageID, Command, GuestBuffer, true);
}
