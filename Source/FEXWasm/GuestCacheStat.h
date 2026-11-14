// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86-64 cachestat with the range and result records copied through guest
// memory helpers. The host kernel remains responsible for the cache counts
// (in its page units), FD permissions, and cachestat flag validation.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestCachestat64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestRange, std::uint64_t GuestCachestat, std::uint32_t Flags);

// i386 cachestat uses the same fixed-width 16-byte range and 40-byte result
// records, with 32-bit guest pointers copied through software guest memory.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestCachestat32(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint32_t GuestRange, std::uint32_t GuestCachestat, std::uint32_t Flags);
