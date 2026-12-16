// SPDX-License-Identifier: MIT
#pragma once

#include "GuestArch.h"
#include "WasmJitCommon.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Wafex::MultiArch {

bool CompileArm32Block(const uint8_t* GuestMem,
                       size_t GuestMemSize,
                       uint64_t GuestMemBaseVAddr,
                       uint64_t EntryPC,
                       CompiledWasmBlock& OutBlock,
                       const WasmJitOptions& Opts = {},
                       std::string* ErrorOut = nullptr);

bool CompileArm32Region(const uint8_t* GuestMem,
                        size_t GuestMemSize,
                        uint64_t GuestMemBaseVAddr,
                        uint64_t EntryPC,
                        const std::vector<uint64_t>& ExtraSeeds,
                        CompiledWasmProgram& OutProgram,
                        const WasmJitOptions& Opts = {},
                        std::string* ErrorOut = nullptr);

} // namespace Wafex::MultiArch
