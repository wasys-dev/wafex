// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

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
} // namespace FEX::HLE
