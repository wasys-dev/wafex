// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestEpoll.h"
#include "FEXWasm/GuestEpollInternal.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/UserMemory.h"

#include <array>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sys/epoll.h>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm x86-64 epoll ABI requires 64-bit pointers");

namespace {
using FEX::HLE::EpollInternal::LinuxX64EpollEvent;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t CopyErrorResult(int Error) noexcept {
  return Error == 0 ? 0 : ErrorResult(Error);
}

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestEpollCtl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD,
                                                                     std::int32_t Operation, std::int32_t FD, std::uint64_t GuestEvent) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct epoll_event HostEvent {};
  struct epoll_event* HostEventPointer = nullptr;
  if (Operation != EPOLL_CTL_DEL) {
    LinuxX64EpollEvent Guest {};
    const int CopyError = FEXWasmCopyFromUser(&Guest, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestEvent)), sizeof(Guest));
    if (CopyError != 0) {
      return CopyErrorResult(CopyError);
    }
    HostEvent = FEX::HLE::EpollInternal::ToHostEvent(Guest);
    HostEventPointer = &HostEvent;
  }

  // Linux ignores event for DEL, including an invalid guest pointer. Passing
  // nullptr preserves that behavior without touching guest memory.
  if (::epoll_ctl(EpollFD, Operation, FD, HostEventPointer) == -1) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestEpollWait(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD, std::uint64_t GuestEvents, std::int32_t MaxEvents, std::int32_t Timeout) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (MaxEvents <= 0 || MaxEvents > FEX::HLE::EpollInternal::MaxLinuxEpollEvents) {
    return ErrorResult(EINVAL);
  }

  const std::size_t Count = static_cast<std::size_t>(MaxEvents);
  if (Count > std::numeric_limits<std::size_t>::max() / sizeof(struct epoll_event)) {
    return ErrorResult(EINVAL);
  }
  std::array<struct epoll_event, FEX::HLE::EpollInternal::kGuestEpollStackEventCount> StackEvents {};
  FEX::HLE::EpollInternal::GuestEpollHeapAlloc HeapEvents {nullptr, &std::free};
  auto* HostEvents =
    FEX::HLE::EpollInternal::SelectGuestEpollBuffer(Count, StackEvents.data(), StackEvents.size(), HeapEvents);
  if (HostEvents == nullptr) {
    return ErrorResult(ENOMEM);
  }

  // The syscall blocks using an entirely host-owned buffer. No guest-memory
  // lock or translated guest pointer is held across this wait.
  const int Result = ::epoll_wait(EpollFD, HostEvents, MaxEvents, Timeout);
  if (Result == -1) {
    const int Error = errno;
    return ErrorResult(Error);
  }
  if (Result > MaxEvents) {
    return ErrorResult(EIO);
  }
  if (Result == 0) {
    return 0;
  }

  const std::size_t ReturnedCount = static_cast<std::size_t>(Result);
  if (ReturnedCount > std::numeric_limits<std::size_t>::max() / sizeof(LinuxX64EpollEvent)) {
    return ErrorResult(EOVERFLOW);
  }
  const std::size_t GuestBufferSize = ReturnedCount * sizeof(LinuxX64EpollEvent);
  if (GuestBufferSize > std::numeric_limits<std::uint64_t>::max() - GuestEvents) {
    return ErrorResult(EFAULT);
  }

  // Convert forward in place. Each host event is copied to a local before its
  // smaller packed guest record is written, so the write cannot clobber a later
  // host event that has not yet been consumed.
  auto* HostBytes = reinterpret_cast<std::uint8_t*>(HostEvents);
  for (std::size_t Index = 0; Index < ReturnedCount; ++Index) {
    struct epoll_event HostEvent {};
    std::memcpy(&HostEvent, HostBytes + Index * sizeof(struct epoll_event), sizeof(HostEvent));
    const LinuxX64EpollEvent GuestEvent = FEX::HLE::EpollInternal::ToGuestEvent(HostEvent);
    std::memcpy(HostBytes + Index * sizeof(LinuxX64EpollEvent), &GuestEvent, sizeof(GuestEvent));
  }

  const int CopyError = FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestEvents)), HostEvents, GuestBufferSize);
  return CopyError == 0 ? static_cast<std::uint64_t>(Result) : ErrorResult(CopyError);
}
