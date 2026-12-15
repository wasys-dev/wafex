// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFanotifyMark64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Flags,
                           std::uint64_t Mask, std::int32_t DirFD, std::uint64_t GuestPath);
