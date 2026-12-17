// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestBacking.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <elf.h>

namespace FEX::HLE {
struct WasmFixedELFImage {
  std::shared_ptr<FEXCore::CPU::WasmGuestBacking> Backing;
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  uintptr_t BrkBase {};
};

// LoadBias relocates guest virtual addresses only; file offsets and backing
// offsets remain relative to the unrelocated PT_LOAD image.
[[nodiscard]] std::optional<WasmFixedELFImage>
PrepareWasmFixedELFImage(int FD, std::span<const Elf64_Phdr> Headers, size_t BrkReserve, std::uint64_t LoadBias = 0);
} // namespace FEX::HLE
