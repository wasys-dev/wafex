// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdlib>
#include <limits>
#include <memory>
#include <sys/stat.h>
#include <sys/uio.h>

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

inline constexpr std::size_t kGuestIOStackBounceSize = 32768;
inline constexpr std::size_t kGuestIOVectorStackCount = 16;

/// Selects a stack buffer for <= StackCount elements, falling back to heap
/// allocation for larger vector counts.
template<typename T>
inline T* SelectGuestIOBuffer(std::size_t Count, T* StackBuffer, std::size_t StackCount,
                              GuestIOHeapAlloc<T>& HeapAlloc) noexcept {
  if (StackBuffer != nullptr && Count <= StackCount) {
    return StackBuffer;
  }
  if (Count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
    HeapAlloc.reset();
    return nullptr;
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

/// Returns true only for file modes where O_DIRECT alignment matters.
inline bool ShouldProbeDirectIOForMode(mode_t Mode) noexcept {
  return S_ISREG(Mode) || S_ISBLK(Mode);
}

/// Returns true for socket/FIFO descriptors that require IPC shared-mapping sync.
inline bool IsGuestIpcMode(mode_t Mode) noexcept {
  return S_ISSOCK(Mode) || S_ISFIFO(Mode);
}

/// Selects a single coalesced iovec when non-direct write payload is contiguous.
inline void SelectCoalescedWriteVectors(bool DirectActive, std::size_t SelectedTotal, iovec* DirectVectors,
                                        iovec* HostVectors, int VectorCount, iovec* CoalescedVector,
                                        iovec*& OutVectors, int& OutCount) noexcept {
  if (DirectActive) {
    OutVectors = DirectVectors;
    OutCount = VectorCount;
  } else if (SelectedTotal != 0 && CoalescedVector != nullptr) {
    OutVectors = CoalescedVector;
    OutCount = 1;
  } else {
    OutVectors = HostVectors;
    OutCount = VectorCount;
  }
}

} // namespace FEX::HLE
