// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerCreate(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestEvent,
                        std::uint64_t GuestTimerID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerCreate32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ClockID, std::uint64_t GuestEvent,
                          std::uint64_t GuestTimerID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerDelete(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerGettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID,
                         std::uint64_t GuestCurrentValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerGettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID,
                           std::uint64_t GuestCurrentValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerSettime(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::int32_t Flags,
                         std::uint64_t GuestNewValue, std::uint64_t GuestOldValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerSettime32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID, std::int32_t Flags,
                           std::uint64_t GuestNewValue, std::uint64_t GuestOldValue);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestTimerGetoverrun(FEXCore::Core::CpuStateFrame* Frame, std::int32_t TimerID);
