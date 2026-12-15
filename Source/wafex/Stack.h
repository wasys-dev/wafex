// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

// Switches only the WebAssembly linear C stack for the duration of Func.
// StackTop must point into a valid stack region. A normal return restores the
// caller's stack pointer; this does not switch the JIT/dispatcher engine stack.
// Non-local jumps are handled by the SDK's SjLj support. C++ exception
// unwinding through this pivot is not supported.
extern "C" FEX_DEFAULT_VISIBILITY void* FEXWasmStackPivotAndCall(void* Arg, void* (*Func)(void*), std::uint64_t StackTop);

// Publishes a retired stack and terminates the current thread through a raw Linux syscall.
extern "C" [[noreturn]] FEX_DEFAULT_VISIBILITY void FEXWasmPublishStackAndExit(bool* Ready, int SyscallNr, int Status);
