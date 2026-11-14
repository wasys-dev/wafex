// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Dispatches non-message i386 socketcalls using the guest's 32-bit
// argument-vector ABI. The FEX entry routes message operations to their
// dedicated adapters. Each operation copies exactly its Linux argument count.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSocketCall32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Call, std::uint32_t GuestArguments);
