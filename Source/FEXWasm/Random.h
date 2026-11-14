// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Returning a vector keeps the random value and validity bit in the Wasm v128
// ABI instead of splitting the result across host scalar return registers.
using FEXWasmRandomVector = std::uint64_t __attribute__((vector_size(16)));
static_assert(sizeof(FEXWasmRandomVector) == 16);

extern "C" FEX_DEFAULT_VISIBILITY FEXWasmRandomVector FEXWasmRandom(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Reseed);
