// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Private host function imported by Wasm-generated guest blocks.
extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmTelemetrySetValue(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Value,
                                                                 std::uint32_t Index);
