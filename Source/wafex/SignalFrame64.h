// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
#ifndef WAFEX_SIGNAL_FRAME64_STRUCT_INCLUDED
#define WAFEX_SIGNAL_FRAME64_STRUCT_INCLUDED

struct WasmSignalFrame64Layout {
  uint64_t GuestStackLowerBound;
  uint64_t OriginalGuestSP;
  uint64_t FrameStart;
  uint64_t FrameEnd;
  uint64_t RestorerLocation;
  uint64_t RestorerValue;
  uint64_t UContextLocation;
  uint64_t SigInfoLocation;
  uint64_t FPStateLocation;
  uint64_t HostStackLocation;
};

#endif // WAFEX_SIGNAL_FRAME64_STRUCT_INCLUDED
} // namespace FEX::HLE

extern "C" FEX_DEFAULT_VISIBILITY int FEXWasmCommitSignalFrame64(
  FEXCore::Core::CpuStateFrame* Frame, const FEX::HLE::WasmSignalFrame64Layout* Layout, const void* UContext, std::size_t UContextSize,
  const void* SigInfo, std::size_t SigInfoSize, const void* FPState, std::size_t FPStateSize) noexcept;
