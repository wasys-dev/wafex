// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>
#include <memory>

namespace FEXCore::CPU {
class WasmGuestBacking;

// Immutable identity and extent for one MAP_SHARED | MAP_ANONYMOUS object.
// The object retains its original backing even when all or part of a VMA is
// moved, shrunk, or temporarily unmapped.
class FEX_DEFAULT_VISIBILITY WasmGuestSharedAnonymousSource final {
public:
  [[nodiscard]] static std::shared_ptr<const WasmGuestSharedAnonymousSource>
  Create(std::shared_ptr<WasmGuestBacking> Backing, std::uint64_t ObjectHostBase, std::uint64_t ObjectSize) noexcept;

  [[nodiscard]] std::uint64_t HostBase() const noexcept {
    return ObjectHostBase;
  }

  [[nodiscard]] std::uint64_t Size() const noexcept {
    return ObjectSize;
  }

  [[nodiscard]] std::shared_ptr<void> BackingOwner() const noexcept {
    return Backing;
  }

  [[nodiscard]] bool OwnsBackingOwner(const std::shared_ptr<void>& Owner) const noexcept {
    const std::shared_ptr<void> ExpectedOwner {Backing};
    return Owner && Owner.get() == Backing.get() && !Owner.owner_before(ExpectedOwner) && !ExpectedOwner.owner_before(Owner);
  }

private:
  WasmGuestSharedAnonymousSource(std::shared_ptr<WasmGuestBacking> Backing, std::uint64_t ObjectHostBase,
                                std::uint64_t ObjectSize) noexcept;

  std::shared_ptr<WasmGuestBacking> Backing;
  std::uint64_t ObjectHostBase {};
  std::uint64_t ObjectSize {};
};
} // namespace FEXCore::CPU
