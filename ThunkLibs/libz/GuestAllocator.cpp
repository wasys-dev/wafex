// SPDX-License-Identifier: MIT
#include "GuestAllocator.h"
#include "GuestAllocatorPackets.h"

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>

extern "C" FEX_DEFAULT_VISIBILITY bool FEXWasmInvokeGuestCallbackPacket64(
  std::uint64_t Unpacker, std::uint64_t Target, void* Packet, std::size_t Size, std::size_t Alignment);

namespace FEXWasm::LibZInternal {
namespace {

struct ActiveAllocatorCallback;
constinit thread_local const ActiveAllocatorCallback* CurrentAllocatorCallback {};

struct ActiveAllocatorCallback {
  explicit ActiveAllocatorCallback(const GuestZlibAllocator& Context) noexcept
    : Allocator {&Context}
    , Previous {CurrentAllocatorCallback} {
    CurrentAllocatorCallback = this;
  }

  ~ActiveAllocatorCallback() {
    CurrentAllocatorCallback = Previous;
  }

  const GuestZlibAllocator* Allocator;
  const ActiveAllocatorCallback* Previous;
};

template<typename Packet>
bool InvokeAllocatorCallback(const GuestZlibAllocator& Allocator, std::uint64_t Unpacker,
                             std::uint64_t Target, Packet& Arguments) noexcept {
  const ActiveAllocatorCallback Scope {Allocator};
  return FEXWasmInvokeGuestCallbackPacket64(Unpacker, Target, &Arguments, sizeof(Packet), alignof(Packet));
}

} // namespace

GuestZlibAllocator::GuestZlibAllocator(std::uint64_t AllocateTarget, std::uint64_t FreeTarget, std::uint64_t Opaque,
                                       std::uint64_t AllocateUnpacker, std::uint64_t FreeUnpacker) noexcept
  : AllocateTarget {AllocateTarget}
  , FreeTarget {FreeTarget}
  , Opaque {Opaque}
  , AllocateUnpacker {AllocateUnpacker}
  , FreeUnpacker {FreeUnpacker} {}

GuestZlibAllocator* GuestZlibAllocator::Create(std::uint64_t AllocateTarget, std::uint64_t FreeTarget, std::uint64_t Opaque,
                                               std::uint64_t AllocateUnpacker, std::uint64_t FreeUnpacker) noexcept {
  auto* Storage = std::malloc(sizeof(GuestZlibAllocator));
  if (!Storage) {
    return nullptr;
  }
  return new (Storage) GuestZlibAllocator {AllocateTarget, FreeTarget, Opaque, AllocateUnpacker, FreeUnpacker};
}

void GuestZlibAllocator::Retain() noexcept {
  References.fetch_add(1, std::memory_order_relaxed);
}

void GuestZlibAllocator::Release() noexcept {
  if (References.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    this->~GuestZlibAllocator();
    std::free(this);
  }
}

void GuestZlibAllocator::AllocationDeleter::operator()(Allocation* Entry) const noexcept {
  std::free(Entry->HostAddress);
  std::free(Entry);
}

GuestZlibAllocator::~GuestZlibAllocator() noexcept {
  // Only an active thunk call can invoke guest code. Any remaining host
  // shadows can be reclaimed without a callback context.
  while (Allocations) {
    auto* Entry = Allocations;
    Allocations = Entry->Next;
    AllocationDeleter {}(Entry);
  }
}

void GuestZlibAllocator::Bind(z_stream& Stream) noexcept {
  Stream.zalloc = Allocate;
  Stream.zfree = Free;
  Stream.opaque = this;
}

bool GuestZlibAllocator::InCallbackOnThisThread() const noexcept {
  for (auto* Scope = CurrentAllocatorCallback; Scope; Scope = Scope->Previous) {
    if (Scope->Allocator == this) {
      return true;
    }
  }
  return false;
}

voidpf GuestZlibAllocator::Allocate(voidpf Context, uInt Items, uInt Size) noexcept {
  static_assert(sizeof(uInt) == sizeof(std::uint32_t));
  if (!Context || (Size != 0 && Items > std::numeric_limits<std::size_t>::max() / Size)) {
    return nullptr;
  }
  auto& Allocator = *static_cast<GuestZlibAllocator*>(Context);
  if (!Allocator.AllocateTarget || !Allocator.FreeTarget || !Allocator.AllocateUnpacker || !Allocator.FreeUnpacker) {
    return nullptr;
  }
  // zlib stores native pointers in its internal state. Give it isolated
  // host storage and keep the guest callback result as an opaque token.
  // Reserve both pieces of host storage before executing guest code.
  auto* Storage = std::malloc(sizeof(Allocation));
  if (!Storage) {
    return nullptr;
  }
  std::unique_ptr<Allocation, AllocationDeleter> Entry {new (Storage) Allocation {}};
  const auto ShadowSize = static_cast<std::size_t>(Items) * Size;
  Entry->HostAddress = std::calloc(1, ShadowSize == 0 ? 1 : ShadowSize);
  if (!Entry->HostAddress) {
    return nullptr;
  }

  GuestAllocatePacket Arguments {Allocator.Opaque, Items, Size, 0};
  if (!InvokeAllocatorCallback(Allocator, Allocator.AllocateUnpacker, Allocator.AllocateTarget, Arguments) ||
      Arguments.Result == 0) {
    return nullptr;
  }
  Entry->GuestAddress = Arguments.Result;

  std::lock_guard Lock {Allocator.Mutex};
  for (auto* Active = Allocator.Allocations; Active; Active = Active->Next) {
    if (Active->GuestAddress == Entry->GuestAddress) {
      // Freeing a duplicate token could invalidate the original allocation.
      return nullptr;
    }
  }
  auto* Result = Entry->HostAddress;
  Entry->Next = Allocator.Allocations;
  Allocator.Allocations = Entry.release();
  return Result;
}

void GuestZlibAllocator::Free(voidpf Context, voidpf Address) noexcept {
  if (!Context || !Address) {
    return;
  }
  auto& Allocator = *static_cast<GuestZlibAllocator*>(Context);
  std::unique_ptr<Allocation, AllocationDeleter> Entry;
  {
    std::lock_guard Lock {Allocator.Mutex};
    auto** Link = &Allocator.Allocations;
    while (*Link && (*Link)->HostAddress != Address) {
      Link = &(*Link)->Next;
    }
    if (!*Link) {
      return;
    }
    Entry.reset(*Link);
    *Link = Entry->Next;
  }

  const auto GuestAddress = Entry->GuestAddress;
  Entry.reset();
  // The guest decides when to release its allocation. Keep the callback
  // outside the allocator lock, including when the guest re-enters.
  Allocator.FreeGuest(GuestAddress);
}

void GuestZlibAllocator::FreeGuest(std::uint64_t Address) noexcept {
  if (FreeTarget == 0 || FreeUnpacker == 0) {
    return;
  }
  GuestFreePacket Arguments {Opaque, Address};
  (void)InvokeAllocatorCallback(*this, FreeUnpacker, FreeTarget, Arguments);
}

} // namespace FEXWasm::LibZInternal
