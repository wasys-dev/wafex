// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMessageQueueNotify.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <linux/mqueue.h>
#include <limits>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// x86-64 UAPI sigevent: sigval_t at 0, signo at 8, notify at 12, and a
// 48-byte union at 16. The host libc's struct layout is deliberately unused.
struct alignas(8) X86KernelSigevent64 {
  std::uint64_t Value;
  std::int32_t Signal;
  std::int32_t Notify;
  std::array<std::byte, 48> Union;
};

struct X86KernelSigevent32 {
  std::uint32_t Value;
  std::int32_t Signal;
  std::int32_t Notify;
  std::array<std::byte, 52> Union;
};

static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(X86KernelSigevent64) == 64);
static_assert(offsetof(X86KernelSigevent64, Value) == 0);
static_assert(offsetof(X86KernelSigevent64, Signal) == 8);
static_assert(offsetof(X86KernelSigevent64, Notify) == 12);
static_assert(offsetof(X86KernelSigevent64, Union) == 16);
static_assert(sizeof(X86KernelSigevent32) == 64);
static_assert(offsetof(X86KernelSigevent32, Value) == 0);
static_assert(offsetof(X86KernelSigevent32, Signal) == 4);
static_assert(offsetof(X86KernelSigevent32, Notify) == 8);
static_assert(offsetof(X86KernelSigevent32, Union) == 12);

// include/uapi/linux/mqueue.h at the pinned kernel revision.
static_assert(NOTIFY_COOKIE_LEN == 32);
constexpr std::size_t NotifyCookieLength = NOTIFY_COOKIE_LEN;

// SIGEV_THREAD from the Linux UAPI, independent of the host libc's sigevent
// type. Other notification kinds retain their original wire bytes.
constexpr std::int32_t SigevThread = 2;

#if !defined(SYS_mq_notify)
#error "Wasm64 POSIX message queue notification requires SYS_mq_notify"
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

std::uint64_t RunHostMqNotify(std::int32_t FD, const X86KernelSigevent64* HostEvent) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_mq_notify, FD, HostAddress(HostEvent));
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestMqNotify64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestEvent) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0 && GuestEvent == 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelSigevent64 Event {};
  const X86KernelSigevent64* HostEvent = nullptr;
  alignas(8) std::array<std::byte, NotifyCookieLength> ThreadCookie {};
  if (GuestEvent != 0) {
    if (!CopyFromGuest(&Event, GuestEvent, sizeof(Event))) {
      // mq_notify first copies the complete outer structure before inspecting
      // sigev_notify. Preserve that error ordering with a host-invalid pointer.
      HostEvent = InvalidHostPointer<const X86KernelSigevent64>();
    } else {
      if (Event.Notify == SigevThread) {
        const std::uint64_t GuestCookie = Event.Value;
        if (CopyFromGuest(ThreadCookie.data(), GuestCookie, ThreadCookie.size())) {
          // Linux copies the 32-byte cookie before looking up its netlink fd or
          // validating mqdes. This stack-owned snapshot preserves those order
          // semantics while keeping the host kernel away from guest memory.
          Event.Value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ThreadCookie.data()));
        } else {
          // Let the kernel decide whether the inner pointer is relevant (for
          // example, an invalid sigev_notify must win with EINVAL first).
          Event.Value = std::numeric_limits<std::uint64_t>::max();
        }
      }
      // SIGNAL's sigval is an opaque guest payload. NONE is passed through for
      // the kernel to validate and register using its ordinary semantics.
      HostEvent = &Event;
    }
  }

  return RunHostMqNotify(FD, HostEvent);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestMqNotify32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestEventAddress) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0 && GuestEventAddress == 0) {
    return ErrorResult(EBADF);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  X86KernelSigevent64 HostEvent {};
  const X86KernelSigevent64* HostEventPointer = nullptr;
  alignas(8) std::array<std::byte, NotifyCookieLength> ThreadCookie {};

  if (GuestEventAddress != 0) {
    X86KernelSigevent32 GuestEvent {};
    if (!CopyFromGuest(&GuestEvent, GuestEventAddress, sizeof(GuestEvent))) {
      // Copy the entire 64-byte compat event before interpreting sigev_notify.
      // Let mq_notify retain descriptor/pointer validation order.
      HostEventPointer = InvalidHostPointer<const X86KernelSigevent64>();
    } else {
      HostEvent.Value = GuestEvent.Value; // Preserve the opaque 32-bit sigval bits.
      HostEvent.Signal = GuestEvent.Signal;
      HostEvent.Notify = GuestEvent.Notify;
      std::memcpy(HostEvent.Union.data(), GuestEvent.Union.data(), HostEvent.Union.size());

      if (GuestEvent.Notify == SigevThread) {
        if (CopyFromGuest(ThreadCookie.data(), GuestEvent.Value, ThreadCookie.size())) {
          // Linux consumes a 32-byte kernel cookie for SIGEV_THREAD. It does
          // not create or invoke the guest's libc callback function.
          HostEvent.Value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ThreadCookie.data()));
        } else {
          HostEvent.Value = std::numeric_limits<std::uint64_t>::max();
        }
      }
      HostEventPointer = &HostEvent;
    }
  }

  return RunHostMqNotify(FD, HostEventPointer);
}
