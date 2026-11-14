// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Context {
class Context;
}
namespace FEXCore::Core {
struct InternalThreadState;
}
namespace FEX::HLE {
class SyscallHandler;
int EnableWasmGuestMappings(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread);
// Used while initializing generated VDSO code. Before guest permissions are
// enabled, this prepares and publishes a protection update without enabling
// the full software address-space permission model.
std::uint64_t WasmInitializeGuestProtection(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                           FEXCore::Core::InternalThreadState* Thread, std::uint64_t Address,
                                           std::uint64_t Length, int Protection);

// Internal execution backend. These functions serialize VMA changes and only
// publish prepared address-space snapshots after updating FEX's VMA metadata.
std::uint64_t WasmMapGuestAnonymous(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                    std::uint64_t Address, std::uint64_t Length, int Protection, int Flags, std::uint64_t GuestAddressLimit);
std::uint64_t WasmUnmapGuestMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                   std::uint64_t Address, std::uint64_t Length);
std::uint64_t WasmProtectGuestMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                     std::uint64_t Address, std::uint64_t Length, int Protection);
void WasmTrackGuestVirtualPage(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                               std::uint64_t Address, std::uint64_t Length, int Protection);
} // namespace FEX::HLE
