// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetRobustList64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Head, std::uint64_t Length);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetRobustList64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t HeadOut, std::uint64_t LengthOut);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestSetRobustList32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Head, std::uint32_t Length);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestGetRobustList32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint32_t HeadOut, std::uint32_t LengthOut);

namespace FEX::HLE {
FEX_DEFAULT_VISIBILITY void CleanupGuestRobustList(FEXCore::Core::CpuStateFrame* Frame) noexcept;
} // namespace FEX::HLE
