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

std::uint64_t WasmAdviseGuestMemory(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                    std::uint64_t Address, std::uint64_t Length, int Advice);
} // namespace FEX::HLE
