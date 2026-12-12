// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/GuestAddressSpace.h"

#include <cstdint>
#include <memory>
#include <optional>

namespace FEX::HLE::Detail {
// Reuse only an observation of this exact range and backing. Weak references
// prevent pointer reuse after unmap without keeping file descriptors open.
struct SharedMappingObservation final {
  using Mapping = FEXCore::CPU::WasmGuestAddressSpace::Mapping;

  explicit SharedMappingObservation(const Mapping& Map) noexcept
    : Base {Map.Base}, Length {Map.Length}, FileOffset {Map.FileOffset}, Protection {Map.Protection},
      BackingBase {Map.BackingBase}, Source {Map.FileSource}, Chunk {Map.SharedFileChunk} {}

  [[nodiscard]] bool Matches(const Mapping& Map) const noexcept {
    return Base == Map.Base && Length == Map.Length && FileOffset == Map.FileOffset && Protection == Map.Protection &&
           BackingBase == Map.BackingBase && Map.FileSource && Map.SharedFileChunk &&
           Source.lock() == Map.FileSource && Chunk.lock() == Map.SharedFileChunk;
  }

  std::uint64_t Base, Length, FileOffset;
  std::uint32_t Protection;
  std::optional<std::uint64_t> BackingBase;
  std::weak_ptr<const FEXCore::CPU::WasmGuestFileSource> Source;
  std::weak_ptr<FEXCore::CPU::WasmGuestSharedFileChunk> Chunk;
  // An eligible small-only scan may have skipped other ranges of this file.
  std::uint64_t LastVfsSeq {};
  std::uint64_t LastSmallVfsSeq {};
};
} // namespace FEX::HLE::Detail
