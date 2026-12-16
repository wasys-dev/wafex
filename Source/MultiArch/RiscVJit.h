// SPDX-License-Identifier: MIT
#pragma once

#include "GuestArch.h"
#include "WasmJitCommon.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Wafex::MultiArch {

// Expands a 16-bit compressed RISC-V (RVC) instruction into its 32-bit equivalent.
// Returns 0 if the 16-bit encoding is invalid/unrecognized.
uint32_t ExpandRVC16(uint16_t Insn, bool Is64Bit) noexcept;

// Compile a single RISC-V (RV64GC or RV32GC) basic block into a standalone Wasm module.
bool CompileRiscVBlock(GuestArch Arch,
                       const uint8_t* GuestMem,
                       size_t GuestMemSize,
                       uint64_t GuestMemBaseVAddr,
                       uint64_t EntryPC,
                       CompiledWasmBlock& OutBlock,
                       const WasmJitOptions& Opts = {},
                       std::string* ErrorOut = nullptr);

// Discover reachable RISC-V basic blocks and compile into a single chained Wasm module.
bool CompileRiscVRegion(GuestArch Arch,
                        const uint8_t* GuestMem,
                        size_t GuestMemSize,
                        uint64_t GuestMemBaseVAddr,
                        uint64_t EntryPC,
                        const std::vector<uint64_t>& ExtraSeeds,
                        CompiledWasmProgram& OutProgram,
                        const WasmJitOptions& Opts = {},
                        std::string* ErrorOut = nullptr);

} // namespace Wafex::MultiArch
