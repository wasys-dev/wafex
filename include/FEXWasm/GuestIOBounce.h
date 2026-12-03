// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdlib>
#include <memory>

namespace FEX::HLE {

struct FreeGuestIOBounceBuffer {
  void operator()(std::byte* Buffer) const noexcept {
    std::free(Buffer);
  }
};
using GuestIOBounceBuffer = std::unique_ptr<std::byte, FreeGuestIOBounceBuffer>;

template<typename T>
struct FreeGuestIOAlloc {
  void operator()(T* Ptr) const noexcept {
    std::free(Ptr);
  }
};

template<typename T>
using GuestIOHeapAlloc = std::unique_ptr<T, FreeGuestIOAlloc<T>>;

inline constexpr std::size_t kGuestIOStackBounceSize = 4096;
inline constexpr std::size_t kGuestIOVectorStackCount = 16;

/// Selects a stack buffer for <= StackCount elements, falling back to heap
/// allocation for larger vector counts.
template<typename T>
inline T* SelectGuestIOBuffer(std::size_t Count, T* StackBuffer, std::size_t StackCount,
                              GuestIOHeapAlloc<T>& HeapAlloc) noexcept {
  if (StackBuffer != nullptr && Count <= StackCount) {
    return StackBuffer;
  }
  HeapAlloc.reset(static_cast<T*>(std::malloc(Count * sizeof(T))));
  return HeapAlloc.get();
}

/// Selects a stack bounce buffer for small non-direct I/O to avoid per-syscall
/// malloc/free overhead, falling back to heap allocation for larger transfers.
inline std::byte* SelectGuestIOBounceBuffer(std::size_t Amount, std::byte* Dummy,
                                            std::byte* StackBuffer, std::size_t StackCapacity,
                                            GuestIOBounceBuffer& Allocation) noexcept {
  if (Amount == 0) {
    return Dummy;
  }
  if (StackBuffer != nullptr && Amount <= StackCapacity) {
    return StackBuffer;
  }
  Allocation.reset(static_cast<std::byte*>(std::malloc(Amount)));
  return Allocation.get();
}

} // namespace FEX::HLE
