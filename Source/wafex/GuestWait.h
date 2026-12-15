// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestWait4(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestStatus, std::int32_t Options, std::uint64_t GuestRusage);
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestWait4_32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t GuestStatus, std::int32_t Options, std::uint64_t GuestRusage);
