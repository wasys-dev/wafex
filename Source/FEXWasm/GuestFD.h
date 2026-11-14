// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestPoll(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFds, std::uint32_t Nfds, std::int32_t Timeout);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPipe(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFds);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPipe2(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFds, std::int32_t Flags);
