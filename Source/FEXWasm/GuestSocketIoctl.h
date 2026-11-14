// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86-64 socket queue/urgent-mark requests with an int output argument.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
FEXWasmGuestSocketIoctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t Command,
                          std::uint64_t GuestArgument);
