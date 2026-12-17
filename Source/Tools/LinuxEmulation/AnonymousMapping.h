// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestBacking.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace FEX::HLE {
struct WasmAnonymousMapping {
  std::uint64_t GuestBase {};
  std::uint64_t Length {};
  std::shared_ptr<FEXCore::CPU::WasmGuestBacking> Backing {};
  std::shared_ptr<const FEXCore::CPU::WasmGuestSharedAnonymousSource> SharedAnonymousSource {};
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared {};
  std::uint32_t MaximumProtection {FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write |
                                   FEXCore::CPU::WasmGuestAddressSpace::Execute};
};

// Selects a free guest range below Limit. The caller serializes VMA changes
// and supplies VMATracking ranges; this helper also considers AS mappings.
std::optional<std::uint64_t>
FindFreeWasmGuestRange(FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, std::uint64_t RequestedAddress, std::uint64_t Length,
                       std::uint64_t Limit, std::span<const std::pair<std::uint64_t, std::uint64_t>> AdditionalOccupiedRanges = {}) noexcept;

std::optional<WasmAnonymousMapping>
PrepareWasmAnonymousMapping(FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, std::uint64_t RequestedAddress, std::uint64_t Length,
                            std::uint32_t Protection, bool Fixed, bool NoReplace, bool Shared = false, std::uint64_t GuestAddressLimit = 0,
                            std::span<const std::pair<std::uint64_t, std::uint64_t>> AdditionalOccupiedRanges = {},
                            std::uint32_t MaximumProtection = FEXCore::CPU::WasmGuestAddressSpace::Read |
                                                              FEXCore::CPU::WasmGuestAddressSpace::Write |
                                                              FEXCore::CPU::WasmGuestAddressSpace::Execute,
                            bool GrowDown = false) noexcept;
} // namespace FEX::HLE
