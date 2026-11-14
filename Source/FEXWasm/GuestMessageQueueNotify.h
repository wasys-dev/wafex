// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Adapts the x86-64 kernel sigevent ABI without exposing guest pointers to the
// host mq_notify syscall.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMqNotify64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestEvent);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestMqNotify32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestEvent);
