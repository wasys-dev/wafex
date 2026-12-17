// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Runtime/GuestAddressSpace.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>

#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

namespace FEX::HLE::Detail {
// Refresh needs only equality. Keep every vector within both ranges,
// including when the final file page ends in a partial vector.
inline bool SharedMappingBytesEqual(const std::byte* Left, const std::byte* Right, std::size_t Size) noexcept {
#if defined(__wasm_simd128__)
  while (Size >= 64) {
    const auto Diff = [&](std::size_t Offset) {
      return wasm_v128_xor(wasm_v128_load(Left + Offset), wasm_v128_load(Right + Offset));
    };
    if (wasm_v128_any_true(wasm_v128_or(wasm_v128_or(Diff(0), Diff(16)), wasm_v128_or(Diff(32), Diff(48))))) {
      return false;
    }
    Left += 64;
    Right += 64;
    Size -= 64;
  }
  while (Size >= 16) {
    if (wasm_v128_any_true(wasm_v128_xor(wasm_v128_load(Left), wasm_v128_load(Right)))) {
      return false;
    }
    Left += 16;
    Right += 16;
    Size -= 16;
  }
#endif
  return Size == 0 || std::memcmp(Left, Right, Size) == 0;
}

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
