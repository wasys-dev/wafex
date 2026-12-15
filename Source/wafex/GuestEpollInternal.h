// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <climits>
#include <limits>
#include <memory>
#include <sys/epoll.h>

namespace FEX::HLE::EpollInternal {
// Linux x86-64's userspace event record is packed to 12 bytes, while the host
// epoll_event may use a different stride.
struct __attribute__((packed)) LinuxX64EpollEvent {
  std::uint32_t Events;
  std::uint64_t Data;
};

static_assert(sizeof(LinuxX64EpollEvent) == 12);
static_assert(offsetof(LinuxX64EpollEvent, Events) == 0);
static_assert(offsetof(LinuxX64EpollEvent, Data) == 4);
static_assert(sizeof(struct epoll_event) >= sizeof(LinuxX64EpollEvent));

constexpr std::size_t LinuxKernelEpollEventSize = sizeof(LinuxX64EpollEvent);
constexpr int MaxLinuxEpollEvents = INT_MAX / LinuxKernelEpollEventSize;

inline struct epoll_event ToHostEvent(const LinuxX64EpollEvent& Guest) noexcept {
  struct epoll_event Host {};
  Host.events = Guest.Events;
  Host.data.u64 = Guest.Data;
  return Host;
}

inline LinuxX64EpollEvent ToGuestEvent(const struct epoll_event& Host) noexcept {
  return {Host.events, Host.data.u64};
}

inline constexpr std::size_t kGuestEpollStackEventCount = 64;
using GuestEpollHeapAlloc = std::unique_ptr<struct epoll_event, decltype(&std::free)>;

[[nodiscard]] inline struct epoll_event* SelectGuestEpollBuffer(std::size_t Count, struct epoll_event* StackBuffer,
                                                                std::size_t StackCapacity, GuestEpollHeapAlloc& HeapBuffer) noexcept {
  if (Count <= StackCapacity) {
    return StackBuffer;
  }
  if (Count > std::numeric_limits<std::size_t>::max() / sizeof(struct epoll_event)) {
    return nullptr;
  }
  HeapBuffer.reset(static_cast<struct epoll_event*>(std::malloc(Count * sizeof(struct epoll_event))));
  return HeapBuffer.get();
}
} // namespace FEX::HLE::EpollInternal
