// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
#if defined(ARCHITECTURE_wasm64) && FEX_WASM_SOFTWARE_MAPPINGS
using WasmUserCopyStackGrowthFunction = bool (*)(Core::CpuStateFrame*, uint64_t, bool) noexcept;

// Optional private execution service. Install/clear only with the Linux
// syscall-manager lifetime; no active x86 threads may outlive that manager.
// Core-only consumers leave this unset and cannot grow a guest VMA.
FEX_DEFAULT_VISIBILITY void SetWasmUserCopyStackGrowthFunction(WasmUserCopyStackGrowthFunction Function) noexcept;
FEX_DEFAULT_VISIBILITY bool TryGrowWasmUserCopyStack(Core::CpuStateFrame* Frame, uint64_t FaultAddress, bool IsWrite) noexcept;
#endif
} // namespace FEXCore::CPU
