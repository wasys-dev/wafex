// SPDX-License-Identifier: MIT
#pragma once

#include "GuestArch.h"
#include "GuestELF.h"
#include "WasmJitCommon.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace Wafex::MultiArch {

// Exact ARMv8 DecodeBitMasks helper (exposed for unit tests).
bool DecodeA64BitMasks(uint32_t RegSize,
                       uint32_t N,
                       uint32_t Imms,
                       uint32_t Immr,
                       bool Immediate,
                       uint64_t& OutWMask,
                       uint64_t& OutTMask) noexcept;

// Compile a single AArch64 basic block starting at EntryPC into a standalone Wasm module.
bool CompileAArch64Block(const uint8_t* GuestMem,
                         size_t GuestMemSize,
                         uint64_t GuestMemBaseVAddr,
                         uint64_t EntryPC,
                         CompiledWasmBlock& OutBlock,
                         const WasmJitOptions& Opts = {},
                         std::string* ErrorOut = nullptr);

// Discover reachable AArch64 basic blocks from EntryPC (and ExtraSeeds) and compile
// them into a single high-performance Wasm module with direct ReturnCall block chaining.
bool CompileAArch64Region(const uint8_t* GuestMem,
                          size_t GuestMemSize,
                          uint64_t GuestMemBaseVAddr,
                          uint64_t EntryPC,
                          const std::vector<uint64_t>& ExtraSeeds,
                          CompiledWasmProgram& OutProgram,
                          const WasmJitOptions& Opts = {},
                          std::string* ErrorOut = nullptr);

} // namespace Wafex::MultiArch
