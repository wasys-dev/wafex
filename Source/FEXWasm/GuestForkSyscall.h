// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

// Issues the existing raw flags-v2 clone syscall entry and converts its
// Linux -errno result to the libc syscall convention expected by CloneFork.
extern "C" FEX_DEFAULT_VISIBILITY std::int32_t FEXWasmCloneFork(std::uint64_t Flags);
