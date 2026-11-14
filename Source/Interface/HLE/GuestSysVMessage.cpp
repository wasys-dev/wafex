// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestSysVMessage.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/UserMemory.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MSG_COPY
// Linux UAPI value, omitted from some libc sys/msg.h headers.
#define MSG_COPY 040000
#endif

namespace {
static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(struct msginfo) == 32);
static_assert(offsetof(struct msginfo, msgmax) == 2 * sizeof(int));

constexpr std::size_t MessageTypeSize = sizeof(long);
constexpr std::uint64_t Guest32AddressSpaceSize = std::uint64_t {1} << 32;

enum class GuestMessageABI : std::uint8_t {
  X86_64,
  X86_32,
};

constexpr std::size_t GuestMessageTypeSize(GuestMessageABI ABI) noexcept {
  return ABI == GuestMessageABI::X86_32 ? sizeof(std::int32_t) : MessageTypeSize;
}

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

void* MutableGuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address));
}

int QueryMessageLimit(std::size_t* MessageLimit) noexcept {
  struct msginfo Information {};
  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_msgctl), 0L, static_cast<long>(IPC_INFO),
                                static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(&Information)));
  if (Result == -1) {
    return errno != 0 ? errno : EIO;
  }
  if (Information.msgmax < 0) {
    return EIO;
  }
  *MessageLimit = static_cast<std::size_t>(Information.msgmax);
  return 0;
}

std::unique_ptr<std::byte[]> AllocateMessageBuffer(std::size_t Capacity) noexcept {
  if (Capacity > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
    return {};
  }
  return std::unique_ptr<std::byte[]>(new (std::nothrow) std::byte[Capacity]);
}

bool IsValidGuestRange(std::uint64_t Address, std::size_t Size, GuestMessageABI ABI) noexcept {
  if (Size == 0) {
    return true;
  }
  if (Size - 1 > std::numeric_limits<std::uint64_t>::max() - Address) {
    return false;
  }
  if (ABI == GuestMessageABI::X86_32) {
    return Address < Guest32AddressSpaceSize && Size <= Guest32AddressSpaceSize - Address;
  }
  return Address <= UINTPTR_MAX;
}

bool CopyFromGuestMessage(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size, GuestMessageABI ABI) noexcept {
  if (Size == 0) {
    return true;
  }
  if (!IsValidGuestRange(GuestAddress, Size, ABI)) {
    return false;
  }
  return FEXWasmCopyFromUser(HostBuffer, GuestPointer(GuestAddress), Size) == 0;
}

bool CopyToGuestMessage(std::uint64_t GuestAddress, const void* HostBuffer, std::size_t Size, GuestMessageABI ABI) noexcept {
  if (Size == 0) {
    return true;
  }
  if (!IsValidGuestRange(GuestAddress, Size, ABI)) {
    return false;
  }
  return FEXWasmCopyToUser(MutableGuestPointer(GuestAddress), HostBuffer, Size) == 0;
}

bool CopyMessageTypeFromGuest(long* MessageType, std::uint64_t GuestMessage, GuestMessageABI ABI) noexcept {
  if (ABI == GuestMessageABI::X86_32) {
    std::int32_t GuestMessageType {};
    if (!CopyFromGuestMessage(&GuestMessageType, GuestMessage, sizeof(GuestMessageType), ABI)) {
      return false;
    }
    *MessageType = GuestMessageType;
    return true;
  }
  return CopyFromGuestMessage(MessageType, GuestMessage, sizeof(*MessageType), ABI);
}

std::uint64_t SendMessage(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::uint64_t GuestMessage,
                          std::uint64_t MessageSize, std::int32_t Flags, GuestMessageABI ABI = GuestMessageABI::X86_64) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Linux reads mtype before validating msgsz, msqid, or mtype itself.
  long MessageType {};
  if (!CopyMessageTypeFromGuest(&MessageType, GuestMessage, ABI)) {
    return ErrorResult(EFAULT);
  }

  // Values above INT_MAX cannot fit the kernel's int msg_ctlmax. This keeps
  // the kernel's EINVAL result without making an unnecessary IPC_INFO query.
  if (MessageID < 0 || MessageSize > static_cast<std::uint64_t>(INT_MAX)) {
    return ErrorResult(EINVAL);
  }

  std::size_t MessageLimit {};
  const int LimitError = QueryMessageLimit(&MessageLimit);
  if (LimitError != 0) {
    return ErrorResult(LimitError);
  }
  // msgmax is namespace state and can change after IPC_INFO. The real msgsnd
  // syscall below rechecks the current value; a concurrent limit increase can
  // still make this snapshot reject a send that would fit the newer limit.
  if (MessageSize > MessageLimit) {
    return ErrorResult(EINVAL);
  }
  if (MessageType < 1) {
    return ErrorResult(EINVAL);
  }

  const std::size_t PayloadSize = static_cast<std::size_t>(MessageSize);
  const std::size_t BufferSize = MessageTypeSize + PayloadSize;
  auto Buffer = AllocateMessageBuffer(BufferSize);
  if (!Buffer) {
    return ErrorResult(ENOMEM);
  }
  std::memcpy(Buffer.get(), &MessageType, sizeof(MessageType));

  if (PayloadSize != 0) {
    const std::size_t GuestHeaderSize = GuestMessageTypeSize(ABI);
    if (GuestMessage > std::numeric_limits<std::uint64_t>::max() - GuestHeaderSize) {
      return ErrorResult(EFAULT);
    }
    const std::uint64_t GuestText = GuestMessage + GuestHeaderSize;
    if (!CopyFromGuestMessage(Buffer.get() + MessageTypeSize, GuestText, PayloadSize, ABI)) {
      return ErrorResult(EFAULT);
    }
  }

  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_msgsnd), static_cast<long>(MessageID),
                                static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(Buffer.get())),
                                static_cast<unsigned long>(PayloadSize), static_cast<long>(Flags));
  return Result == -1 ? SyscallError() : static_cast<std::uint64_t>(Result);
}

std::uint64_t ReceiveMessage(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::uint64_t GuestMessage, std::uint64_t MessageSize,
                             std::int64_t MessageType, std::int32_t Flags, GuestMessageABI ABI = GuestMessageABI::X86_64) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // This is the kernel's first validation in do_msgrcv.
  if (MessageID < 0 || MessageSize > static_cast<std::uint64_t>(LONG_MAX) ||
      (ABI == GuestMessageABI::X86_32 && MessageSize > static_cast<std::uint64_t>(INT_MAX))) {
    return ErrorResult(EINVAL);
  }

  const bool IsCopy = (Flags & MSG_COPY) != 0;
  if (IsCopy && ((Flags & MSG_EXCEPT) != 0 || (Flags & IPC_NOWAIT) == 0)) {
    return ErrorResult(EINVAL);
  }

  std::size_t CopyInputSize {};
  if (IsCopy) {
    std::size_t MessageLimit {};
    const int LimitError = QueryMessageLimit(&MessageLimit);
    if (LimitError != 0) {
      return ErrorResult(LimitError);
    }
    CopyInputSize = std::min(static_cast<std::size_t>(MessageSize), MessageLimit);
  }

  const std::size_t PayloadCapacity = static_cast<std::size_t>(MessageSize);
  // MessageSize <= LONG_MAX and size_t/long are both 64-bit here, so adding
  // the eight-byte mtype header cannot overflow size_t.
  const std::size_t BufferSize = MessageTypeSize + PayloadCapacity;
  // Stage the full request, not the current msgmax: an existing queued message
  // can be larger after a namespace limit change, and the kernel must decide
  // E2BIG/MSG_NOERROR using its own current queue contents and flags.
  auto Buffer = AllocateMessageBuffer(BufferSize);
  if (!Buffer) {
    return ErrorResult(ENOMEM);
  }

  // MSG_COPY's kernel prepare_copy reads min(msgsz, msg_ctlmax) bytes from the
  // supplied message buffer before it searches the queue. Keep that copyin
  // ordering and byte count while staging the whole caller-requested buffer.
  if (CopyInputSize != 0 && !CopyFromGuestMessage(Buffer.get(), GuestMessage, CopyInputSize, ABI)) {
    // With CONFIG_CHECKPOINT_RESTORE disabled, prepare_copy returns ENOSYS
    // without touching its buffer. Let the kernel decide that before turning
    // a guest copy fault into EFAULT; with the feature enabled, this invalid
    // host pointer reaches the same copy_from_user stage and returns EFAULT.
    errno = 0;
    const long ProbeResult = ::syscall(static_cast<long>(SYS_msgrcv), static_cast<long>(MessageID),
                                       static_cast<unsigned long>(std::numeric_limits<std::uintptr_t>::max()),
                                       static_cast<unsigned long>(PayloadCapacity), static_cast<long>(MessageType), static_cast<long>(Flags));
    if (ProbeResult == -1) {
      return SyscallError();
    }
    return ErrorResult(EIO);
  }

  errno = 0;
  const long Result = ::syscall(static_cast<long>(SYS_msgrcv), static_cast<long>(MessageID),
                                static_cast<unsigned long>(reinterpret_cast<std::uintptr_t>(Buffer.get())),
                                static_cast<unsigned long>(PayloadCapacity), static_cast<long>(MessageType), static_cast<long>(Flags));
  if (Result == -1) {
    return SyscallError();
  }
  if (Result < 0 || static_cast<std::uint64_t>(Result) > MessageSize) {
    return ErrorResult(EIO);
  }

  // The kernel consumes a normal received message before copyout. Match its
  // mtype-then-payload order; an EFAULT here must not restore the queue entry.
  if (ABI == GuestMessageABI::X86_32) {
    long ReceivedMessageType {};
    std::memcpy(&ReceivedMessageType, Buffer.get(), sizeof(ReceivedMessageType));
    const std::int32_t GuestMessageType = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(ReceivedMessageType));
    if (!CopyToGuestMessage(GuestMessage, &GuestMessageType, sizeof(GuestMessageType), ABI)) {
      return ErrorResult(EFAULT);
    }
  } else if (!CopyToGuestMessage(GuestMessage, Buffer.get(), MessageTypeSize, ABI)) {
    return ErrorResult(EFAULT);
  }
  const std::size_t PayloadResult = static_cast<std::size_t>(Result);
  if (PayloadResult != 0) {
    const std::size_t GuestHeaderSize = GuestMessageTypeSize(ABI);
    if (GuestMessage > std::numeric_limits<std::uint64_t>::max() - GuestHeaderSize) {
      return ErrorResult(EFAULT);
    }
    const std::uint64_t GuestText = GuestMessage + GuestHeaderSize;
    if (!CopyToGuestMessage(GuestText, Buffer.get() + MessageTypeSize, PayloadResult, ABI)) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgsnd64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::uint64_t GuestMessage, std::uint64_t MessageSize, std::int32_t Flags) {
  return SendMessage(Frame, MessageID, GuestMessage, MessageSize, Flags);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgrcv64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID,
                                                                     std::uint64_t GuestMessage, std::uint64_t MessageSize,
                                                                     std::int64_t MessageType, std::int32_t Flags) {
  return ReceiveMessage(Frame, MessageID, GuestMessage, MessageSize, MessageType, Flags);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgsnd32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::uint32_t GuestMessage, std::uint32_t MessageSize, std::int32_t Flags) {
  return SendMessage(Frame, MessageID, GuestMessage, MessageSize, Flags, GuestMessageABI::X86_32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMsgrcv32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID,
                                                                     std::uint32_t GuestMessage, std::uint32_t MessageSize,
                                                                     std::int32_t MessageType, std::int32_t Flags) {
  return ReceiveMessage(Frame, MessageID, GuestMessage, MessageSize, MessageType, Flags, GuestMessageABI::X86_32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestIPCMsgRcv32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t MessageID, std::uint32_t MessageSize, std::int32_t Flags,
                        std::uint32_t GuestMessageOrKludge, std::int32_t MessageType, std::uint32_t Version) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::uint32_t GuestMessage = GuestMessageOrKludge;
  std::int32_t SelectedMessageType = MessageType;
  if (Version == 0) {
    // The compat ipc entry validates these scalars and a null kludge before
    // copying the eight-byte {u32 msgp, s32 msgtyp} record.
    if (MessageID < 0 || MessageSize > static_cast<std::uint32_t>(INT_MAX)) {
      return ErrorResult(EINVAL);
    }
    if (GuestMessageOrKludge == 0) {
      return ErrorResult(EINVAL);
    }
    struct CompatIPCMessageKludge {
      std::uint32_t Message;
      std::int32_t MessageType;
    } Kludge {};
    static_assert(sizeof(Kludge) == 8);
    if (!CopyFromGuestMessage(&Kludge, GuestMessageOrKludge, sizeof(Kludge), GuestMessageABI::X86_32)) {
      return ErrorResult(EFAULT);
    }
    GuestMessage = Kludge.Message;
    SelectedMessageType = Kludge.MessageType;
  }

  return ReceiveMessage(Frame, MessageID, GuestMessage, MessageSize, SelectedMessageType, Flags, GuestMessageABI::X86_32);
}
