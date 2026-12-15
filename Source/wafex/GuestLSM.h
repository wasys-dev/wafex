// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestLSMGetSelfAttr64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Attr, std::uint64_t GuestContext, std::uint64_t GuestSize, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestLSMSetSelfAttr64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Attr, std::uint64_t GuestContext, std::uint32_t Size, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestLSMListModules64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestIDs, std::uint64_t GuestSize, std::uint32_t Flags);
