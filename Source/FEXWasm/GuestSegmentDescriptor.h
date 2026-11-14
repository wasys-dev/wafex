// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmLoadSegmentDescriptor(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Selector, std::uint32_t SegmentReg);
