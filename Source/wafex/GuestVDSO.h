// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>
#include <span>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
#ifndef WAFEX_GUEST_VDSO_STRUCT_INCLUDED
#define WAFEX_GUEST_VDSO_STRUCT_INCLUDED

struct WafexGuestVDSOSymbols {
  std::uint64_t Sigreturn {};
  std::uint64_t RTSigreturn {};
  std::uint64_t CallbackReturn {};
};

#endif // WAFEX_GUEST_VDSO_STRUCT_INCLUDED

// Parses an owned ELF image and returns guest virtual addresses for the
// recognized entry points. Image is bounded by the original file length;
// symbol values are separately checked against GuestMappingSize.
FEX_DEFAULT_VISIBILITY bool WafexParseGuestVDSOSymbols(std::span<const std::byte> Image, bool Is64Bit, std::uint64_t GuestBase,
                                                         std::uint64_t GuestMappingSize, WafexGuestVDSOSymbols& Out) noexcept;

// Initializes bytes in a published guest mapping before the guest memory
// permissions snapshot is enabled. The mapping must currently allow writes.
FEX_DEFAULT_VISIBILITY bool WafexInitializeGuestBytes(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, const void* Source,
                                                        std::size_t Length) noexcept;
} // namespace FEXCore::CPU
