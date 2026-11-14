// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
// Handles the supported current-process/current-thread maps aliases using the
// current guest address space. Returns false for paths or flags that should
// continue through the ordinary file open path; a handled failure is returned
// as Linux -errno in Result.
bool FEXWasmTryOpenGuestProcMaps(FEXCore::Core::CpuStateFrame* Frame, const char* OwnedHostPath, std::uint64_t Flags,
                                 std::uint64_t& Result) noexcept;

// Also recognizes the exact relative name "maps" when DirFD is a verified
// descriptor for the current process or thread's proc directory.
bool FEXWasmTryOpenGuestProcMapsAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, const char* OwnedHostPath,
                                   std::uint64_t Flags, std::uint64_t& Result) noexcept;
} // namespace FEX::HLE
