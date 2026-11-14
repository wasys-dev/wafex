// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// These are private syscall adapters. The attr itself follows the fixed Linux
// UAPI bpf_attr layout; only its outer pointer width differs for i386 guests.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestBpf64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t GuestAttr,
                  std::uint32_t AttrSize);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestBpf32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint32_t GuestAttr,
                  std::uint32_t AttrSize);
