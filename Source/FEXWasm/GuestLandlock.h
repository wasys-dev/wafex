// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// x86 Linux Landlock syscall adapters. X32 callers pass zero-extended guest
// pointers to the same fixed-width UAPI records. These expose no restrict_self
// operation; callers receive and manage ordinary ruleset file descriptors.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestLandlockCreateRuleset64(FEXCore::Core::CpuStateFrame* Frame,
                                                                                   std::uint64_t GuestAttr, std::uint64_t Size,
                                                                                   std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestLandlockAddRule64(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t RulesetFD,
                                                                              std::uint32_t RuleType,
                                                                              std::uint64_t GuestRuleAttr,
                                                                              std::uint32_t Flags);
