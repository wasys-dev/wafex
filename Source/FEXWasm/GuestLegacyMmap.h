// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

struct FEXWasmLegacyMmapArguments {
  std::uint32_t Address;
  std::uint32_t Length;
  std::uint32_t Protection;
  std::uint32_t Flags;
  std::uint32_t FD;
  std::uint32_t Offset;
};

extern "C" FEX_DEFAULT_VISIBILITY int
FEXWasmReadLegacyMmapArguments(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestArguments, FEXWasmLegacyMmapArguments* Arguments);
