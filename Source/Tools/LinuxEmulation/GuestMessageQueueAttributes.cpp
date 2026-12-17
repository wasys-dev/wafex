// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMessageQueueAttributes.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// x86-64 and the host Linux64 mq_attr ABI both use four 64-bit longs followed
// by four reserved longs. Keep an explicit wire structure rather than passing
// a guest pointer or relying on a libc mq_attr declaration.
struct alignas(8) X86KernelMQAttr64 {
  std::int64_t Flags;
  std::int64_t MaxMessageCount;
  std::int64_t MessageSize;
  std::int64_t CurrentMessageCount;
  std::array<std::int64_t, 4> Reserved;
};

struct X86KernelMQAttr32 {
  std::int32_t Fields[8];
};

static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(X86KernelMQAttr64) == 64);
static_assert(offsetof(X86KernelMQAttr64, Flags) == 0);
static_assert(offsetof(X86KernelMQAttr64, MaxMessageCount) == 8);
static_assert(offsetof(X86KernelMQAttr64, MessageSize) == 16);
static_assert(offsetof(X86KernelMQAttr64, CurrentMessageCount) == 24);
static_assert(offsetof(X86KernelMQAttr64, Reserved) == 32);
static_assert(sizeof(X86KernelMQAttr32) == 32);
static_assert(offsetof(X86KernelMQAttr32, Fields) == 0);

static_assert(O_NONBLOCK == 04000);

#if !defined(SYS_mq_getsetattr)
#error "Wasm64 POSIX message queue attributes require SYS_mq_getsetattr"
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
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqGetsetattr64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                            std::uint64_t GuestNewAttr,
                                                                            std::uint64_t GuestOldAttr) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0 && GuestNewAttr == 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelMQAttr64 NewAttr {};
  const X86KernelMQAttr64* HostNewAttr = nullptr;
  if (GuestNewAttr != 0) {
    HostNewAttr = CopyFromGuest(&NewAttr, GuestNewAttr, sizeof(NewAttr)) ? &NewAttr : InvalidHostPointer<const X86KernelMQAttr64>();
  }

  X86KernelMQAttr64 OldAttr {};
  X86KernelMQAttr64* HostOldAttr = GuestOldAttr == 0 ? nullptr : &OldAttr;

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mq_getsetattr, FD, HostAddress(HostNewAttr), HostAddress(HostOldAttr));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  // The kernel has already applied O_NONBLOCK by the time it copies the
  // returned attributes. A guest copyout fault therefore reports EFAULT but
  // must not try to restore the previous descriptor flags.
  if (HostOldAttr != nullptr && !CopyToGuest(GuestOldAttr, &OldAttr, sizeof(OldAttr))) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMqGetsetattr32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD,
                                                                            std::uint64_t GuestNewAttr,
                                                                            std::uint64_t GuestOldAttr) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0 && GuestNewAttr == 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelMQAttr64 NewAttr {};
  const X86KernelMQAttr64* HostNewAttr = nullptr;
  if (GuestNewAttr != 0) {
    X86KernelMQAttr32 GuestNewAttr32 {};
    if (CopyFromGuest(&GuestNewAttr32, GuestNewAttr, sizeof(GuestNewAttr32))) {
      NewAttr.Flags = static_cast<std::int64_t>(GuestNewAttr32.Fields[0]);
      NewAttr.MaxMessageCount = static_cast<std::int64_t>(GuestNewAttr32.Fields[1]);
      NewAttr.MessageSize = static_cast<std::int64_t>(GuestNewAttr32.Fields[2]);
      NewAttr.CurrentMessageCount = static_cast<std::int64_t>(GuestNewAttr32.Fields[3]);
      HostNewAttr = &NewAttr;
    } else {
      HostNewAttr = InvalidHostPointer<const X86KernelMQAttr64>();
    }
  }

  X86KernelMQAttr64 OldAttr {};
  X86KernelMQAttr64* HostOldAttr = GuestOldAttr == 0 ? nullptr : &OldAttr;

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mq_getsetattr, FD, HostAddress(HostNewAttr), HostAddress(HostOldAttr));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }

  if (HostOldAttr != nullptr) {
    X86KernelMQAttr32 GuestOldAttr32 {};
    GuestOldAttr32.Fields[0] = static_cast<std::int32_t>(OldAttr.Flags);
    GuestOldAttr32.Fields[1] = static_cast<std::int32_t>(OldAttr.MaxMessageCount);
    GuestOldAttr32.Fields[2] = static_cast<std::int32_t>(OldAttr.MessageSize);
    GuestOldAttr32.Fields[3] = static_cast<std::int32_t>(OldAttr.CurrentMessageCount);
    if (!CopyToGuest(GuestOldAttr, &GuestOldAttr32, sizeof(GuestOldAttr32))) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}
