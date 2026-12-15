// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSigTimedWait64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestSet, std::uint64_t GuestInfo, std::uint64_t GuestTimeout, std::uint64_t SigSetSize);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSigTimedWait32(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestSet, std::uint64_t GuestInfo, std::uint64_t GuestTimeout, std::uint64_t SigSetSize);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSigTimedWaitTime64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestSet, std::uint64_t GuestInfo, std::uint64_t GuestTimeout, std::uint64_t SigSetSize);
