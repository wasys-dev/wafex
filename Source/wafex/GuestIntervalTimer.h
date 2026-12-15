// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetitimer(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which, std::uint64_t GuestCurrentValue);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetitimer32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which, std::uint64_t GuestCurrentValue);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetitimer(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which, std::uint64_t GuestNewValue,
                      std::uint64_t GuestOldValue);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetitimer32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Which, std::uint64_t GuestNewValue,
                        std::uint64_t GuestOldValue);
