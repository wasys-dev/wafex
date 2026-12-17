// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerCreate(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestEvent,
                        std::uint64_t GuestTimerID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerCreate32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestEvent,
                          std::uint64_t GuestTimerID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerDelete(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID,
                         std::uint64_t GuestCurrentValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID,
                           std::uint64_t GuestCurrentValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerSettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::int32_t Flags,
                         std::uint64_t GuestNewValue, std::uint64_t GuestOldValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::int32_t Flags,
                           std::uint64_t GuestNewValue, std::uint64_t GuestOldValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestTimerGetoverrun(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID);
