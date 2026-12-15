// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Context {
class Context;
}

namespace FEXCore::Core {
struct InternalThreadState;
}

// Restores supported x86-64 XSAVE x87/SSE/YMM init-state semantics after the
// generic signal frame restore has copied the guest state.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] int
FEXWasmRestoreSignalYMM64(FEXCore::Context::Context* Context, FEXCore::Core::InternalThreadState* Thread,
                          uint64_t GuestFPStateAddress) noexcept;

// Restores supported i386 XSAVE x87/SSE/YMM init-state semantics after the
// generic signal frame restore has copied the guest state.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] int
FEXWasmRestoreSignalYMM32(FEXCore::Context::Context* Context, FEXCore::Core::InternalThreadState* Thread,
                          uint64_t GuestFPStateAddress) noexcept;
