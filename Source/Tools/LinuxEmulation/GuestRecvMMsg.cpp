// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMessage.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "GuestMessageInternal.h"

#include <cerrno>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void WafexFlushDeferredHostSignalMask();
}
#endif

namespace Wafex::GuestMessageInternal {
namespace {
  void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
    FEX::HLE::WafexFlushDeferredHostSignalMask();
#endif
  }

  struct X86KernelTimespec64 {
    std::int64_t Seconds;
    std::int64_t Nanoseconds;
  };
  struct X86GuestTimespec32 {
    std::int32_t Seconds;
    std::int32_t Nanoseconds;
  };

  static_assert(sizeof(X86KernelTimespec64) == 16);
  static_assert(offsetof(X86KernelTimespec64, Seconds) == 0);
  static_assert(offsetof(X86KernelTimespec64, Nanoseconds) == 8);
  static_assert(sizeof(X86GuestTimespec32) == 8);
  static_assert(sizeof(void*) == sizeof(std::uint64_t));
  static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));

#if !defined(SYS_recvmmsg)
#error "Wasm64 recvmmsg compatibility requires the Linux recvmmsg syscall"
#endif

  std::uint64_t ErrorResult(int Error) noexcept {
    return static_cast<std::uint64_t>(-Error);
  }

  long HostAddress(const void* Pointer) noexcept {
    return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
  }

  constexpr std::uint32_t kStackReceiveMessageCount = 8;

  class PreparedMessagesBuffer final {
  public:
    bool Allocate(std::uint32_t Capacity) noexcept {
      if (Capacity == 0) {
        return true;
      }
      if (Capacity <= kStackReceiveMessageCount) {
        Data = reinterpret_cast<PreparedReceiveMessage*>(InlineStorage);
        return true;
      }
      if (static_cast<std::size_t>(Capacity) > std::numeric_limits<std::size_t>::max() / sizeof(PreparedReceiveMessage)) {
        return false;
      }
      Storage = std::malloc(static_cast<std::size_t>(Capacity) * sizeof(PreparedReceiveMessage));
      Data = static_cast<PreparedReceiveMessage*>(Storage);
      return Data != nullptr;
    }

    PreparedReceiveMessage& ConstructNext() noexcept {
      auto* Result = new (Data + ConstructedCount) PreparedReceiveMessage;
      ++ConstructedCount;
      return *Result;
    }

    PreparedReceiveMessage* Get() noexcept {
      return Data;
    }

    ~PreparedMessagesBuffer() {
      for (std::uint32_t Index = 0; Index < ConstructedCount; ++Index) {
        Data[Index].~PreparedReceiveMessage();
      }
      std::free(Storage);
    }

    PreparedMessagesBuffer() = default;
    PreparedMessagesBuffer(const PreparedMessagesBuffer&) = delete;
    PreparedMessagesBuffer& operator=(const PreparedMessagesBuffer&) = delete;

  private:
    alignas(PreparedReceiveMessage) std::byte InlineStorage[sizeof(PreparedReceiveMessage) * kStackReceiveMessageCount];
    void* Storage {};
    PreparedReceiveMessage* Data {};
    std::uint32_t ConstructedCount {};
  };

  void SetReceiveErrorSentinel(GuestMMsgHdr64& Message, int Error) noexcept {
    Message = {};
    if (Error == EINVAL || Error == EMSGSIZE) {
      // import_iovec rejects this count before reading the iovec pointer.
      Message.Header.IOVLength = static_cast<std::uint64_t>(GuestIovMax) + 1;
      return;
    }

    // A high, inaccessible host address makes the raw kernel recvmmsg entry
    // fail with EFAULT when it reaches this message. This is only ever passed
    // to SYS_recvmmsg; user-space code never dereferences the sentinel.
    Message.Header.IOV = std::numeric_limits<std::uintptr_t>::max();
    Message.Header.IOVLength = 1;
  }
} // namespace

std::uint64_t ReceiveMessages(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestMessages, std::uint32_t VLen,
                              std::int32_t Flags, std::uint64_t GuestTimeout, GuestMessageABI ABI, bool TimeoutIs64) {

  if (Frame == nullptr) {
    return static_cast<std::uint64_t>(-EFAULT);
  }
  if (ABI == GuestMessageABI::X86_64 && (static_cast<std::uint32_t>(Flags) & 0x80000000U) != 0) {
    // x86-64 recvmmsg rejects MSG_CMSG_COMPAT before copying timeout or looking
    // up the descriptor.
    return static_cast<std::uint64_t>(-EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelTimespec64 Timeout {};
  const X86KernelTimespec64* HostTimeout = nullptr;
  if (GuestTimeout != 0) {
    if (ABI == GuestMessageABI::X86_32 && !TimeoutIs64) {
      X86GuestTimespec32 GuestTimeout32 {};
      if (!CopyFromGuest32(&GuestTimeout32, static_cast<std::uint32_t>(GuestTimeout), sizeof(GuestTimeout32))) {
        return ErrorResult(EFAULT);
      }
      Timeout = {GuestTimeout32.Seconds, GuestTimeout32.Nanoseconds};
    } else if (!CopyFromGuestABI(&Timeout, GuestTimeout, sizeof(Timeout), ABI)) {
      return ErrorResult(EFAULT);
    }
    if (Timeout.Seconds < 0 || Timeout.Nanoseconds < 0 || Timeout.Nanoseconds >= 1'000'000'000) {
      return static_cast<std::uint64_t>(-EINVAL);
    }
    HostTimeout = &Timeout;
  }

  // Fast-fail negative descriptors without a host getsockopt syscall; valid and
  // non-socket non-negative descriptors are validated by SYS_recvmmsg (or by
  // ValidateSocketFD on early returns before SYS_recvmmsg).
  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  const auto CopyTimeoutBack = [&]() noexcept {
    if (GuestTimeout == 0) {
      return true;
    }
    if (ABI == GuestMessageABI::X86_32 && !TimeoutIs64) {
      const X86GuestTimespec32 GuestTimeout32 {static_cast<std::int32_t>(Timeout.Seconds), static_cast<std::int32_t>(Timeout.Nanoseconds)};
      return CopyToGuest32(static_cast<std::uint32_t>(GuestTimeout), &GuestTimeout32, sizeof(GuestTimeout32));
    }
    return CopyToGuestABI(GuestTimeout, &Timeout, sizeof(Timeout), ABI);
  };

  using MessageAllocation = std::unique_ptr<GuestMMsgHdr64, FreeAllocation<GuestMMsgHdr64>>;
  GuestMMsgHdr64 StackHostMessages[kStackReceiveMessageCount];
  MessageAllocation HostMessages {nullptr};
  GuestMMsgHdr64* HostMessagesPtr = nullptr;
  PreparedMessagesBuffer PreparedMessages;
  if (VLen != 0) {
    if (static_cast<std::size_t>(VLen) > std::numeric_limits<std::size_t>::max() / sizeof(GuestMMsgHdr64) ||
        static_cast<std::size_t>(VLen) > std::numeric_limits<std::size_t>::max() / sizeof(PreparedReceiveMessage)) {
      const int SocketError = ValidateSocketFD(FD);
      return ErrorResult(SocketError != 0 ? SocketError : ENOMEM);
    }
    if (VLen <= kStackReceiveMessageCount) {
      HostMessagesPtr = StackHostMessages;
    } else {
      const std::size_t HostMessageBytes = static_cast<std::size_t>(VLen) * sizeof(GuestMMsgHdr64);
      HostMessages.reset(static_cast<GuestMMsgHdr64*>(std::malloc(HostMessageBytes)));
      HostMessagesPtr = HostMessages.get();
    }
    if (HostMessagesPtr == nullptr || !PreparedMessages.Allocate(VLen)) {
      const int SocketError = ValidateSocketFD(FD);
      return ErrorResult(SocketError != 0 ? SocketError : ENOMEM);
    }
  }

  std::uint32_t PreparedCount = 0;
  std::uint32_t HostVLen = VLen;
  int PreparationError = 0;
  std::uint32_t ErrorIndex = VLen;
  const std::uint64_t GuestMessageStride = ABI == GuestMessageABI::X86_32 ? sizeof(GuestMMsgHdr32) : sizeof(GuestMMsgHdr64);
  const std::uint64_t GuestMessageLengthOffset =
    ABI == GuestMessageABI::X86_32 ? offsetof(GuestMMsgHdr32, MessageLength) : offsetof(GuestMMsgHdr64, MessageLength);
  for (std::uint32_t Index = 0; Index < VLen; ++Index) {
    const std::uint64_t Offset = static_cast<std::uint64_t>(Index) * GuestMessageStride;
    if (!IsNumericallyValidGuestRange(GuestMessages, Offset + GuestMessageStride, ABI)) {
      PreparationError = EFAULT;
      ErrorIndex = Index;
      break;
    }
    const std::uint64_t MessageAddress = GuestMessages + Offset;

    auto& Prepared = PreparedMessages.ConstructNext();
    PreparationError = PrepareReceiveMessage(Frame, MessageAddress, Prepared, ABI);
    if (PreparationError != 0) {
      ErrorIndex = Index;
      break;
    }

    HostMessagesPtr[Index] = {};
    HostMessagesPtr[Index].Header = Prepared.HostMessage;
    HostMessagesPtr[Index].MessageLength = 0;
    Prepared.GuestMessageLengthAddress = MessageAddress + GuestMessageLengthOffset;
    Prepared.GuestMessageLengthWritable = ValidateGuestWriteRangeABI(Frame, Prepared.GuestMessageLengthAddress, sizeof(std::uint32_t), ABI);
    ++PreparedCount;

    // Header fields and msg_len are written after the datagram is consumed.
    // Stop at a known failing copyout, preserving later queued datagrams.
    // A concurrent protection change can still invalidate a later copyout.
    if (!Prepared.HeaderOutputWritable || !Prepared.GuestMessageLengthWritable) {
      HostVLen = Index + 1;
      break;
    }
  }

  if (PreparationError == ENOMEM) {
    // The adapter needs one stable host buffer set for the single raw syscall.
    // Under allocation pressure it cannot safely fall back to per-message calls.
    const int SocketError = ValidateSocketFD(FD);
    return ErrorResult(SocketError != 0 ? SocketError : ENOMEM);
  }
  if (PreparationError != 0) {
    if (ErrorIndex >= VLen) {
      // The address calculation itself overflowed; append an EFAULT sentinel
      // at the first representable slot if there is one.
      if (PreparedCount >= VLen) {
        const int SocketError = ValidateSocketFD(FD);
        return ErrorResult(SocketError != 0 ? SocketError : EFAULT);
      }
      SetReceiveErrorSentinel(HostMessagesPtr[PreparedCount], EFAULT);
    } else {
      SetReceiveErrorSentinel(HostMessagesPtr[static_cast<std::size_t>(ErrorIndex)], PreparationError);
    }
  }

  const std::uint32_t HostFlags =
    ABI == GuestMessageABI::X86_32 ? static_cast<std::uint32_t>(Flags) & ~0x80000000U : static_cast<std::uint32_t>(Flags);
  if ((HostFlags & MSG_DONTWAIT) == 0) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  const long RawResult =
    Wafex::HostSyscall(static_cast<long>(SYS_recvmmsg), static_cast<long>(FD),
                         HostAddress(HostVLen == 0 ? nullptr : HostMessagesPtr), static_cast<unsigned long>(HostVLen),
                         static_cast<unsigned long>(HostFlags), HostAddress(HostTimeout));
  if (RawResult < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (static_cast<std::uint64_t>(RawResult) > HostVLen || static_cast<std::uint64_t>(RawResult) > PreparedCount) {
    return ErrorResult(EIO);
  }

  const std::uint32_t ReceivedCount = static_cast<std::uint32_t>(RawResult);
  for (std::uint32_t Index = 0; Index < ReceivedCount; ++Index) {
    PreparedReceiveMessage& Prepared = PreparedMessages.Get()[Index];
    Prepared.HostMessage = HostMessagesPtr[Index].Header;
    Prepared.Received = true;
  }

  for (std::uint32_t Index = 0; Index < ReceivedCount; ++Index) {
    auto& Prepared = PreparedMessages.Get()[Index];
    int FinishError = 0;
    if (!FinishReceiveMessage(Frame, Prepared, HostMessagesPtr[Index].MessageLength, Flags, FinishError)) {
      if (Index == 0) {
        return ErrorResult(FinishError);
      }
      if (!CopyTimeoutBack()) {
        return ErrorResult(EFAULT);
      }
      return Index;
    }

    if (!Prepared.GuestMessageLengthWritable ||
        !CopyToGuestABI(Prepared.GuestMessageLengthAddress, &HostMessagesPtr[Index].MessageLength, sizeof(std::uint32_t), ABI)) {
      if (Index == 0) {
        return ErrorResult(EFAULT);
      }
      if (!CopyTimeoutBack()) {
        return ErrorResult(EFAULT);
      }
      return Index;
    }
  }

  // Linux __sys_recvmmsg copies timeout back only when at least one datagram
  // was delivered; unlike ppoll, a timeout copyout failure changes the return
  // to EFAULT after the completed message prefix has already been published.
  if (ReceivedCount != 0 && !CopyTimeoutBack()) {
    return ErrorResult(EFAULT);
  }
  return ReceivedCount;
}
} // namespace Wafex::GuestMessageInternal

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestRecvMMsg64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                       std::uint64_t GuestMessages, std::uint32_t VLen, std::int32_t Flags,
                                                                       std::uint64_t GuestTimeout) {
  return Wafex::GuestMessageInternal::ReceiveMessages(Frame, FD, GuestMessages, VLen, Flags, GuestTimeout,
                                                        Wafex::GuestMessageInternal::GuestMessageABI::X86_64, true);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestRecvMMsg32Time32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                             std::uint32_t GuestMessages, std::uint32_t VLen,
                                                                             std::int32_t Flags, std::uint32_t GuestTimeout) {
  return Wafex::GuestMessageInternal::ReceiveMessages(Frame, FD, GuestMessages, VLen, Flags, GuestTimeout,
                                                        Wafex::GuestMessageInternal::GuestMessageABI::X86_32, false);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestRecvMMsg32Time64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                             std::uint32_t GuestMessages, std::uint32_t VLen,
                                                                             std::int32_t Flags, std::uint32_t GuestTimeout) {
  return Wafex::GuestMessageInternal::ReceiveMessages(Frame, FD, GuestMessages, VLen, Flags, GuestTimeout,
                                                        Wafex::GuestMessageInternal::GuestMessageABI::X86_32, true);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSocketCallRecvMMsg32Time32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestArguments) {
  using namespace Wafex::GuestMessageInternal;
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  std::array<std::uint32_t, 5> Arguments {};
  if (!CopyFromGuest32(Arguments.data(), GuestArguments, sizeof(Arguments))) {
    return ErrorResult(EFAULT);
  }
  return ReceiveMessages(Frame, std::bit_cast<std::int32_t>(Arguments[0]), Arguments[1], Arguments[2],
                         std::bit_cast<std::int32_t>(Arguments[3]), Arguments[4], GuestMessageABI::X86_32, false);
}
