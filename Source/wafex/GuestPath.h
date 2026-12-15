// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
// Copies a NUL-terminated guest path into HostBuffer. Returns zero or a
// positive errno; a path with no terminator in Capacity bytes is too long.
int FEXWasmCopyGuestPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, char* HostBuffer, std::size_t Capacity) noexcept;
} // namespace FEX::HLE
