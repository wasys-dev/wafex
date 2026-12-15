// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <sys/types.h>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
uint64_t FEXWasmRenamePath(FEXCore::Core::CpuStateFrame* Frame, uint64_t OldPath, uint64_t NewPath);
uint64_t FEXWasmMkdirPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Path, mode_t Mode);
uint64_t FEXWasmRmdirPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Path);
uint64_t FEXWasmLinkPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t OldPath, uint64_t NewPath);
uint64_t FEXWasmUnlinkPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Path);
uint64_t FEXWasmSymlinkPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Target, uint64_t LinkPath);
uint64_t FEXWasmChmodPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t Path, mode_t Mode);
} // namespace FEX::HLE
