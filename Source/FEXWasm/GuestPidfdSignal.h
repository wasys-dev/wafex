// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPidfdSendSignal64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::int32_t Signal, std::uint64_t GuestInfo, std::uint32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPidfdSendSignal32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t PidFD, std::int32_t Signal, std::uint64_t GuestInfo, std::uint32_t Flags);
