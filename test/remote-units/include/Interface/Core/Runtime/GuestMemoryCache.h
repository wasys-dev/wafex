// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
namespace FEXCore::CPU::Wasm64 {
inline constexpr uint32_t WasmMemoryPageShift = 12u;
inline constexpr uint32_t WasmMemoryPageSize = 1u << WasmMemoryPageShift;
inline constexpr uint32_t WasmMemoryPageMask = WasmMemoryPageSize - 1u;
inline constexpr uint32_t WasmMemoryPageCacheSize = 256u;
struct WasmMemoryPageCacheEntry {
  uint64_t GuestPage {0};
  int64_t HostDelta {0};
  uint32_t Perms {0};
  uint32_t EntryEpoch {0};
  uint64_t Pad {0};
};
static_assert(sizeof(WasmMemoryPageCacheEntry) == 32u);
struct WasmMemoryPageCache {
  static constexpr uint32_t MixShift = 8u;
  uint64_t Epoch {0};
  WasmMemoryPageCacheEntry Entries[WasmMemoryPageCacheSize] {};
};
} // namespace FEXCore::CPU::Wasm64
