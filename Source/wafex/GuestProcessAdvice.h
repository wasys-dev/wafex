// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestProcessMadvise64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::uint64_t GuestIOV, std::uint64_t VLen, std::int32_t Advice, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestProcessMadvise32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::uint32_t GuestIOV, std::uint32_t VLen, std::int32_t Advice, std::uint32_t Flags);
