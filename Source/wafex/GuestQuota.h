// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestQuotactlFD64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command, std::uint32_t ID, std::uint64_t GuestArgument);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestQuotactlFD32(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t FD, std::uint32_t Command, std::uint32_t ID, std::uint32_t GuestArgument);
