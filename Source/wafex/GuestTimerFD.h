// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerfdGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestCurrentValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerfdSettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Flags,
                           std::uint64_t GuestNewValue, std::uint64_t GuestOldValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerfdGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestCurrentValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerfdSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Flags,
                             std::uint64_t GuestNewValue, std::uint64_t GuestOldValue);
