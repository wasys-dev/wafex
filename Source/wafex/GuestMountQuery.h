// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestStatmount64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Request, std::uint64_t Buffer, std::uint64_t BufferSize, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestListmount64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Request, std::uint64_t MountIDs, std::uint64_t MountIDCount, std::uint32_t Flags);
