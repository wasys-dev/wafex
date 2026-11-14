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

std::uint64_t WasmRemapGuestMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                   std::uint64_t OldAddress, std::uint64_t OldLength, std::uint64_t NewLength, std::int32_t Flags,
                                   std::uint64_t NewAddress, std::uint64_t GuestAddressLimit);
} // namespace FEX::HLE
