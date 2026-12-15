// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
struct InternalThreadState;
}

namespace FEX::HLE {
class SyscallHandler;

#if defined(ARCHITECTURE_wasm64) && FEX_WASM_SOFTWARE_MAPPINGS
// Extends only an adjacent private anonymous MAP_GROWSDOWN VMA after a guest
// MAPERR fault. A true return means the mapping was published and the faulting
// instruction should be retried.
bool WasmTryGrowGuestStack(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler,
                           FEXCore::Core::InternalThreadState* Thread, std::uint64_t FaultAddress,
                           std::uint16_t FaultErrorCode) noexcept;

// LinuxEmulation provider for the optional Core usercopy growth service.
// Resolve an actual usercopy miss through its owning active guest frame,
// after releasing the guest-memory guard and only for an Unmapped result.
FEX_DEFAULT_VISIBILITY bool WasmTryGrowGuestStackForCopy(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t FaultAddress,
                                 bool IsWrite) noexcept;
#endif
} // namespace FEX::HLE
