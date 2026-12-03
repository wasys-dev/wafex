// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
struct ThreadStateObject;
}

namespace FEX::HLE {
// Initializes the flat user GDT for a new guest thread, or binds its copied
// LDT allocation when inheriting a thread. The inherited architectural segment
// state itself is left untouched.
void FEXWasmInitializeThreadSegments(FEXCore::Core::CpuStateFrame* Frame, ThreadStateObject* Thread, bool HasInheritedThread, bool Is64BitMode);
// Selects the Linux user-mode segment selectors for execution of a signal
// handler. FS/GS and their TLS bases are preserved.
void FEXWasmSetSignalEntrySegments(FEXCore::Core::CpuStateFrame* Frame, ThreadStateObject* Thread, bool Is64BitMode);
// Returns true if CodeSelector refers to the Linux x86-64 user 32-bit
// compatibility-mode code segment (GDT index 4, selector 0x23).
bool FEXWasmIsCompat32CodeSelector(std::uint16_t CodeSelector) noexcept;
// Resolves whether Frame is executing 64-bit code (true) or 32-bit WoW64
// compatibility-mode code (false, CS=0x23) given the process ELF bitness.
bool FEXWasmIs64BitCodeSegment(const FEXCore::Core::CpuStateFrame* Frame, bool ProcessIs64Bit) noexcept;
} // namespace FEX::HLE
