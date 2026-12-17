// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMessageQueue.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
constexpr std::size_t LinuxPathMax = 4096;

struct alignas(8) X86KernelMQAttr {
  std::uint64_t Fields[8];
};

struct X86KernelMQAttr32 {
  std::int32_t Fields[8];
};

struct alignas(8) X86KernelTimespec64 {
  std::int64_t Seconds;
  std::int64_t Nanoseconds;
};

struct X86KernelTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};

static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(X86KernelMQAttr) == 64);
static_assert(offsetof(X86KernelMQAttr, Fields) == 0);
static_assert(sizeof(X86KernelMQAttr32) == 32);
static_assert(offsetof(X86KernelMQAttr32, Fields) == 0);
static_assert(sizeof(X86KernelTimespec64) == 16);
static_assert(offsetof(X86KernelTimespec64, Nanoseconds) == 8);
static_assert(sizeof(X86KernelTimespec32) == 8);
static_assert(offsetof(X86KernelTimespec32, Seconds) == 0);
static_assert(offsetof(X86KernelTimespec32, Nanoseconds) == 4);

#if !defined(SYS_mq_open) || !defined(SYS_mq_unlink) || !defined(SYS_mq_timedsend) || !defined(SYS_mq_timedreceive)
#error "Wasm64 POSIX message queues require the x86-64 mq syscalls"
#endif

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long HostAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

template<typename T>
T* InvalidHostPointer() noexcept {
  return reinterpret_cast<T*>(std::numeric_limits<std::uintptr_t>::max());
}

bool CopyFromGuest(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Size - 1 > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(GuestAddress)) {
    return false;
  }
  return Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(std::uint64_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Size - 1 > std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(GuestAddress)) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), HostBuffer, Size) == 0;
}

enum class NameCopyResult {
  Terminated,
  Fault,
  TooLong,
};

NameCopyResult CopyGuestName(std::uint64_t GuestAddress, std::array<char, LinuxPathMax>& Name) noexcept {
  if (GuestAddress == 0) {
    return NameCopyResult::Fault;
  }
  for (std::size_t Index = 0; Index < Name.size(); ++Index) {
    if (GuestAddress > std::numeric_limits<std::uint64_t>::max() - Index) {
      return NameCopyResult::Fault;
    }
    if (!CopyFromGuest(&Name[Index], GuestAddress + Index, sizeof(Name[Index]))) {
      return NameCopyResult::Fault;
    }
    if (Name[Index] == '\0') {
      return NameCopyResult::Terminated;
    }
  }
  // Passing a full, unterminated PATH_MAX buffer to getname() preserves the
  // kernel's ENAMETOOLONG path without turning it into a guest-copy EFAULT.
  return NameCopyResult::TooLong;
}

const char* HostNamePointer(NameCopyResult Result, const std::array<char, LinuxPathMax>& Name) noexcept {
  if (Result == NameCopyResult::Fault) {
    return InvalidHostPointer<const char>();
  }
  return Name.data();
}

template<typename T>
const T* CopyOptionalTimespec(std::uint64_t GuestAddress, X86KernelTimespec64& HostTimespec) noexcept {
  if (GuestAddress == 0) {
    return nullptr;
  }
  if (!CopyFromGuest(&HostTimespec, GuestAddress, sizeof(HostTimespec))) {
    return InvalidHostPointer<const T>();
  }
  return reinterpret_cast<const T*>(&HostTimespec);
}

const X86KernelTimespec64* CopyOptionalTimespec32(std::uint64_t GuestAddress, X86KernelTimespec64& HostTimespec) noexcept {
  if (GuestAddress == 0) {
    return nullptr;
  }
  X86KernelTimespec32 GuestTimespec {};
  if (!CopyFromGuest(&GuestTimespec, GuestAddress, sizeof(GuestTimespec))) {
    return InvalidHostPointer<const X86KernelTimespec64>();
  }
  HostTimespec.Seconds = GuestTimespec.Seconds;
  HostTimespec.Nanoseconds = GuestTimespec.Nanoseconds;
  return &HostTimespec;
}

constexpr std::size_t kStackMessageQueueBytes = 512;
using MessageAllocation = std::unique_ptr<std::byte, decltype(&std::free)>;

std::byte* AllocateMessageBuffer(std::size_t Size, std::byte* StackBuffer, std::size_t StackCapacity,
                                 MessageAllocation& HeapBuffer) noexcept {
  if (Size == 0) {
    return nullptr;
  }
  if (Size <= StackCapacity) {
    return StackBuffer;
  }
  HeapBuffer.reset(static_cast<std::byte*>(std::malloc(Size)));
  return HeapBuffer.get();
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqOpen64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName,
                                                                     std::int32_t Flags, std::uint32_t Mode, std::uint64_t GuestAttr) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Linux mq_open copies any non-NULL attr pointer before resolving the name,
  // even when O_CREAT is not set. Keep the raw x86-64 eight-long layout.
  X86KernelMQAttr Attr {};
  const X86KernelMQAttr* HostAttr = nullptr;
  if (GuestAttr != 0) {
    HostAttr = CopyFromGuest(&Attr, GuestAttr, sizeof(Attr)) ? &Attr : InvalidHostPointer<const X86KernelMQAttr>();
  }

  std::array<char, LinuxPathMax> Name {};
  const NameCopyResult NameResult = CopyGuestName(GuestName, Name);
  const char* HostName = HostNamePointer(NameResult, Name);

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mq_open, HostAddress(HostName), Flags, Mode, HostAddress(HostAttr));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqOpen32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName,
                                                                     std::int32_t Flags, std::uint32_t Mode, std::uint64_t GuestAttr) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // x86 mq_attr has eight 32-bit longs. The Linux64 host syscall receives the
  // corresponding eight-long wire object, with the four caller-visible
  // values widened and the reserved words zeroed.
  X86KernelMQAttr HostAttr {};
  const X86KernelMQAttr* HostAttrPointer = nullptr;
  if ((Flags & O_CREAT) != 0 && GuestAttr != 0) {
    X86KernelMQAttr32 GuestAttr32 {};
    if (CopyFromGuest(&GuestAttr32, GuestAttr, sizeof(GuestAttr32))) {
      for (std::size_t Index = 0; Index < 4; ++Index) {
        HostAttr.Fields[Index] = static_cast<std::uint64_t>(static_cast<std::int64_t>(GuestAttr32.Fields[Index]));
      }
      HostAttrPointer = &HostAttr;
    } else {
      HostAttrPointer = InvalidHostPointer<const X86KernelMQAttr>();
    }
  }

  std::array<char, LinuxPathMax> Name {};
  const NameCopyResult NameResult = CopyGuestName(GuestName, Name);
  const char* HostName = HostNamePointer(NameResult, Name);

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mq_open, HostAddress(HostName), Flags, Mode, HostAddress(HostAttrPointer));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqTimedsend64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                          std::uint64_t GuestMessage, std::uint64_t MessageLength,
                                                                          std::uint32_t Priority, std::uint64_t GuestTimeout) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelTimespec64 Timeout {};
  const auto* HostTimeout = CopyOptionalTimespec<X86KernelTimespec64>(GuestTimeout, Timeout);

  std::byte EmptyMessage {};
  std::byte StackMessage[kStackMessageQueueBytes];
  MessageAllocation HostMessage {nullptr, &std::free};
  const void* HostMessagePointer = &EmptyMessage;
  if (MessageLength != 0) {
    if (MessageLength > std::numeric_limits<std::size_t>::max()) {
      return ErrorResult(ENOMEM);
    }
    std::byte* BufferPtr = AllocateMessageBuffer(static_cast<std::size_t>(MessageLength), StackMessage, sizeof(StackMessage), HostMessage);
    if (BufferPtr == nullptr) {
      return ErrorResult(ENOMEM);
    }
    HostMessagePointer = CopyFromGuest(BufferPtr, GuestMessage, static_cast<std::size_t>(MessageLength)) ?
                           static_cast<const void*>(BufferPtr) :
                           static_cast<const void*>(InvalidHostPointer<const std::byte>());
  }

  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_mq_timedsend, FD, HostAddress(HostMessagePointer), static_cast<long>(MessageLength), Priority, HostAddress(HostTimeout));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqTimedsend32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                          std::uint64_t GuestMessage, std::uint32_t MessageLength,
                                                                          std::uint32_t Priority, std::uint64_t GuestTimeout) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelTimespec64 Timeout {};
  const auto* HostTimeout = CopyOptionalTimespec32(GuestTimeout, Timeout);

  std::byte EmptyMessage {};
  std::byte StackMessage[kStackMessageQueueBytes];
  MessageAllocation HostMessage {nullptr, &std::free};
  const void* HostMessagePointer = &EmptyMessage;
  if (MessageLength != 0) {
    std::byte* BufferPtr = AllocateMessageBuffer(static_cast<std::size_t>(MessageLength), StackMessage, sizeof(StackMessage), HostMessage);
    if (BufferPtr == nullptr) {
      return ErrorResult(ENOMEM);
    }
    HostMessagePointer = CopyFromGuest(BufferPtr, GuestMessage, static_cast<std::size_t>(MessageLength)) ?
                           static_cast<const void*>(BufferPtr) :
                           static_cast<const void*>(InvalidHostPointer<const std::byte>());
  }

  errno = 0;
  const long Result =
    Wafex::HostSyscall(SYS_mq_timedsend, FD, HostAddress(HostMessagePointer), static_cast<long>(MessageLength), Priority, HostAddress(HostTimeout));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqTimedreceive64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                             std::uint64_t GuestMessage, std::uint64_t MessageCapacity,
                                                                             std::uint64_t GuestPriority, std::uint64_t GuestTimeout) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelTimespec64 Timeout {};
  const auto* HostTimeout = CopyOptionalTimespec<X86KernelTimespec64>(GuestTimeout, Timeout);

  std::byte EmptyMessage {};
  std::byte StackMessage[kStackMessageQueueBytes];
  MessageAllocation HostMessage {nullptr, &std::free};
  void* HostMessagePointer = &EmptyMessage;
  std::byte* BufferPtr = nullptr;
  if (MessageCapacity != 0) {
    if (MessageCapacity > std::numeric_limits<std::size_t>::max()) {
      return ErrorResult(ENOMEM);
    }
    BufferPtr = AllocateMessageBuffer(static_cast<std::size_t>(MessageCapacity), StackMessage, sizeof(StackMessage), HostMessage);
    if (BufferPtr == nullptr) {
      return ErrorResult(ENOMEM);
    }
    HostMessagePointer = BufferPtr;
  }

  std::uint32_t Priority {};
  std::uint32_t* HostPriority = GuestPriority == 0 ? nullptr : &Priority;

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mq_timedreceive, FD, HostAddress(HostMessagePointer), static_cast<long>(MessageCapacity),
                                         HostAddress(HostPriority), HostAddress(HostTimeout));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  if (Result < 0 || static_cast<std::uint64_t>(Result) > MessageCapacity) {
    return ErrorResult(EIO);
  }

  // ipc/mqueue.c publishes priority before payload and frees the dequeued
  // message on either copyout fault. Preserve that order after the raw syscall.
  if (HostPriority != nullptr && !CopyToGuest(GuestPriority, &Priority, sizeof(Priority))) {
    return ErrorResult(EFAULT);
  }
  if (Result != 0 && !CopyToGuest(GuestMessage, BufferPtr, static_cast<std::size_t>(Result))) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqTimedreceive32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                             std::uint64_t GuestMessage, std::uint32_t MessageCapacity,
                                                                             std::uint64_t GuestPriority, std::uint64_t GuestTimeout) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelTimespec64 Timeout {};
  const auto* HostTimeout = CopyOptionalTimespec32(GuestTimeout, Timeout);

  std::byte EmptyMessage {};
  std::byte StackMessage[kStackMessageQueueBytes];
  MessageAllocation HostMessage {nullptr, &std::free};
  void* HostMessagePointer = &EmptyMessage;
  std::byte* BufferPtr = nullptr;
  if (MessageCapacity != 0) {
    BufferPtr = AllocateMessageBuffer(static_cast<std::size_t>(MessageCapacity), StackMessage, sizeof(StackMessage), HostMessage);
    if (BufferPtr == nullptr) {
      return ErrorResult(ENOMEM);
    }
    HostMessagePointer = BufferPtr;
  }

  std::uint32_t Priority {};
  std::uint32_t* HostPriority = GuestPriority == 0 ? nullptr : &Priority;

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mq_timedreceive, FD, HostAddress(HostMessagePointer), static_cast<long>(MessageCapacity),
                                         HostAddress(HostPriority), HostAddress(HostTimeout));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  if (Result < 0 || static_cast<std::uint64_t>(Result) > MessageCapacity) {
    return ErrorResult(EIO);
  }

  if (HostPriority != nullptr && !CopyToGuest(GuestPriority, &Priority, sizeof(Priority))) {
    return ErrorResult(EFAULT);
  }
  if (Result != 0 && !CopyToGuest(GuestMessage, BufferPtr, static_cast<std::size_t>(Result))) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqUnlink64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestName) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::array<char, LinuxPathMax> Name {};
  const NameCopyResult NameResult = CopyGuestName(GuestName, Name);
  const char* HostName = HostNamePointer(NameResult, Name);

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mq_unlink, HostAddress(HostName));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}
