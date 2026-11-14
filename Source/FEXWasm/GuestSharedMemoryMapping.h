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

// Software-mapped SysV shared-memory attachment adapters. Guest addresses are
// tracked separately from the host shmat address used as the shared backing.
// A zero GuestAddressLimit keeps the 64-bit guest range; nonzero limits are exclusive.
std::uint64_t WasmAttachGuestSharedMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                         FEXCore::Core::InternalThreadState* Thread, std::int32_t ShmID,
                                         std::uint64_t GuestAddress, std::int32_t Flags,
                                         std::uint64_t GuestAddressLimit = 0);
std::uint64_t WasmDetachGuestSharedMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                         FEXCore::Core::InternalThreadState* Thread, std::uint64_t GuestAddress);
} // namespace FEX::HLE
