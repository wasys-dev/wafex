// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/AnonymousMapping.h"

#include <cstdint>
#include <optional>

namespace FEX::HLE {
// Prepares a regular file-backed MAP_PRIVATE or MAP_SHARED mapping. Guest pages after the
// page-rounded EOF are represented as bus-error pages. The EOF check uses an
// fstat snapshot; concurrent truncate/growth coherence is not implemented.
// A temporary CLOEXEC descriptor pins the file across fstat/mmap and can fail
// with EMFILE or ENFILE.
std::optional<WasmAnonymousMapping> PrepareWasmPrivateFileMapping(
  FEXCore::CPU::WasmGuestAddressSpace& AddressSpace, std::uint64_t Address, std::uint64_t Length, std::uint32_t Protection, bool Fixed,
  bool NoReplace, std::int32_t FD, std::int64_t Offset, bool Shared = false, std::uint64_t GuestAddressLimit = 0,
  std::span<const std::pair<std::uint64_t, std::uint64_t>> AdditionalOccupiedRanges = {}) noexcept;
} // namespace FEX::HLE
