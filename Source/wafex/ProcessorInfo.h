// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Private host function imported by Wasm-generated guest blocks.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmProcessorID(FEXCore::Core::CpuStateFrame* Frame);
