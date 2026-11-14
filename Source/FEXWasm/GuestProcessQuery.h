// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestProcessQuery64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Option, std::uint64_t Arg2, std::uint64_t Arg3, std::uint64_t Arg4, std::uint64_t Arg5);
