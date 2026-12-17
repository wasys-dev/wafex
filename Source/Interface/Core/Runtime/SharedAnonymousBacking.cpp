// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/SharedAnonymousBacking.h"

#include "Interface/Core/Runtime/GuestBacking.h"

#include <cerrno>
#include <limits>
#include <new>
#include <utility>

namespace FEXCore::CPU {
namespace {
constexpr std::uint64_t GuestPageSize = 4096;
}

WasmGuestSharedAnonymousSource::WasmGuestSharedAnonymousSource(std::shared_ptr<WasmGuestBacking> Backing,
                                                             std::uint64_t ObjectHostBase,
                                                             std::uint64_t ObjectSize) noexcept
  : Backing {std::move(Backing)}
  , ObjectHostBase {ObjectHostBase}
  , ObjectSize {ObjectSize} {}

std::shared_ptr<const WasmGuestSharedAnonymousSource>
WasmGuestSharedAnonymousSource::Create(std::shared_ptr<WasmGuestBacking> Backing, std::uint64_t ObjectHostBase,
                                       std::uint64_t ObjectSize) noexcept {
  if (!Backing || ObjectSize == 0 || (ObjectHostBase & (GuestPageSize - 1)) != 0 ||
      (ObjectSize & (GuestPageSize - 1)) != 0 || ObjectHostBase < Backing->HostBase()) {
    errno = EINVAL;
    return {};
  }

  const std::uint64_t BackingOffset = ObjectHostBase - Backing->HostBase();
  if (BackingOffset > Backing->Length() || ObjectSize > Backing->Length() - BackingOffset ||
      ObjectSize > std::numeric_limits<std::uint64_t>::max() - ObjectHostBase) {
    errno = EINVAL;
    return {};
  }

  try {
    return std::shared_ptr<const WasmGuestSharedAnonymousSource> {
      new WasmGuestSharedAnonymousSource {std::move(Backing), ObjectHostBase, ObjectSize}
    };
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return {};
  }
}
} // namespace FEXCore::CPU
