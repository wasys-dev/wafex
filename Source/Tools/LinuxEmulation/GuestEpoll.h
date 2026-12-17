// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestEpollCtl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD,
                                                                     std::int32_t Operation, std::int32_t FD, std::uint64_t GuestEvent);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestEpollWait(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD, std::uint64_t GuestEvents, std::int32_t MaxEvents, std::int32_t Timeout);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestEpollPwait64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD, std::uint64_t GuestEvents, std::int32_t MaxEvents,
                         std::int32_t Timeout, std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestEpollPwait2(FEXCore::Core::CpuStateFrame* Frame, std::int32_t EpollFD, std::uint64_t GuestEvents, std::int32_t MaxEvents,
                        std::uint64_t GuestTimeout, std::uint64_t GuestSignalMask, std::uint64_t SignalSetSize);
