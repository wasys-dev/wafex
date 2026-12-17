// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestEpoll.h"
#include "Tools/LinuxEmulation/GuestEpollInternal.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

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

bool ValidateGuestBuffer(std::uint64_t GuestAddress, std::size_t Size) noexcept {
  constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  return GuestAddress != 0 && GuestAddress <= MaxAddress && Size <= MaxAddress - GuestAddress;
}

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestEpollCtl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD,
                                                                     std::int32_t Operation, std::int32_t FD, std::uint64_t GuestEvent) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  struct epoll_event HostEvent {};
  struct epoll_event* HostEventPointer = nullptr;
  if (Operation != EPOLL_CTL_DEL) {
    LinuxX64EpollEvent Guest {};
    if (!ValidateGuestBuffer(GuestEvent, sizeof(Guest))) {
      return ErrorResult(EFAULT);
    }
    const int CopyError = Wasm64CopyFromUser(&Guest, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestEvent)), sizeof(Guest));
    if (CopyError != 0) {
      return CopyErrorResult(CopyError);
    }
    HostEvent = FEX::HLE::EpollInternal::ToHostEvent(Guest);
    HostEventPointer = &HostEvent;
  }

  // Linux ignores event for DEL, including an invalid guest pointer. Passing
  // nullptr preserves that behavior without touching guest memory.
  errno = 0;
  if (::epoll_ctl(EpollFD, Operation, FD, HostEventPointer) == -1) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestEpollWait(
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
  errno = 0;
  const int Result = ::epoll_wait(EpollFD, HostEvents, MaxEvents, Timeout);
  if (Result < 0) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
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
  if (!ValidateGuestBuffer(GuestEvents, GuestBufferSize)) {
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

  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestEvents)), HostEvents, GuestBufferSize);
  return CopyError == 0 ? static_cast<std::uint64_t>(Result) : ErrorResult(CopyError);
}
