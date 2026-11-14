// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
// Implements the x86-64 fallocate ABI over host-owned regular-file descriptors.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestFallocate64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::int32_t Mode, std::int64_t Offset, std::int64_t Length);
} // namespace FEX::HLE
