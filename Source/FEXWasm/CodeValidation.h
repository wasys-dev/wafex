// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmValidateCodeBytes(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t ExpectedLow, std::uint64_t ExpectedHigh, std::uint32_t Length);
