// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStat(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFstat(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestLstat(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOldStat(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOldFstat(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestOldLstat(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStat32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFstat32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestLstat32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestNewFstatat(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestOutput, std::int32_t Flags);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestStat64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestLstat64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFstat64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestOutput);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestFstatat64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, std::uint64_t GuestPath, std::uint64_t GuestOutput, std::int32_t Flags);
