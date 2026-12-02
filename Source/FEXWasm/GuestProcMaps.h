// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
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

// Read-only non-blocking lookup of the guest RIP's mapping name and offset.
bool TryResolveGuestRIPMapping(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRIP,
                               char* OutName, std::size_t OutNameSize,
                               std::uint64_t* OutOffset,
                               std::uint64_t* OutMapBase = nullptr,
                               std::uint64_t* OutFileOffset = nullptr) noexcept;
} // namespace FEX::HLE
