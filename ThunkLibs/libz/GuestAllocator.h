// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <zlib.h>

namespace FEXWasm::LibZInternal {

class [[gnu::visibility("hidden")]] GuestZlibAllocator final {
public:
  GuestZlibAllocator(const GuestZlibAllocator&) = delete;
  GuestZlibAllocator& operator=(const GuestZlibAllocator&) = delete;

  static GuestZlibAllocator* Create(std::uint64_t AllocateTarget, std::uint64_t FreeTarget, std::uint64_t Opaque,
                                    std::uint64_t AllocateUnpacker, std::uint64_t FreeUnpacker) noexcept;
  void Retain() noexcept;
  void Release() noexcept;

  void Bind(z_stream& Stream) noexcept;
  bool InCallbackOnThisThread() const noexcept;

private:
  GuestZlibAllocator(std::uint64_t AllocateTarget, std::uint64_t FreeTarget, std::uint64_t Opaque,
                     std::uint64_t AllocateUnpacker, std::uint64_t FreeUnpacker) noexcept;
  ~GuestZlibAllocator() noexcept;

  struct Allocation {
    void* HostAddress {};
    std::uint64_t GuestAddress {};
    Allocation* Next {};
  };

  struct AllocationDeleter {
    void operator()(Allocation* Entry) const noexcept;
  };

  static voidpf Allocate(voidpf Context, uInt Items, uInt Size) noexcept;
  static void Free(voidpf Context, voidpf Address) noexcept;
  void FreeGuest(std::uint64_t Address) noexcept;

  const std::uint64_t AllocateTarget;
  const std::uint64_t FreeTarget;
  const std::uint64_t Opaque;
  const std::uint64_t AllocateUnpacker;
  const std::uint64_t FreeUnpacker;
  std::atomic<std::uint32_t> References {1};
  std::mutex Mutex;
  Allocation* Allocations {};
};

} // namespace FEXWasm::LibZInternal
