// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
#ifndef WAFEX_SIGNAL_FRAME32_STRUCT_INCLUDED
#define WAFEX_SIGNAL_FRAME32_STRUCT_INCLUDED

inline constexpr std::size_t WasmSignalFrame32ScratchSize = 4096;

struct WasmSignalFrame32Layout {
  uint64_t GuestStackLowerBound;
  uint64_t OriginalGuestSP;
  uint64_t FrameStart;
  uint64_t FrameEnd;
  uint64_t FPStateLocation;
  uint64_t HostStackLocation;
};

#endif // WAFEX_SIGNAL_FRAME32_STRUCT_INCLUDED
} // namespace FEX::HLE

extern "C" FEX_DEFAULT_VISIBILITY int
FEXWasmCommitSignalFrame32(FEXCore::Core::CpuStateFrame* Frame, const FEX::HLE::WasmSignalFrame32Layout* Layout, const void* SignalFrame,
                           std::size_t SignalFrameSize, const void* FPState, std::size_t FPStateSize) noexcept;
