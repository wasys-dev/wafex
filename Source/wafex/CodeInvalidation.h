// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmInvalidateCode(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Entry);

namespace FEXCore::CPU {
void FEXWasmInvalidateCodeRange(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Base, std::uint64_t Length) noexcept;
} // namespace FEXCore::CPU
