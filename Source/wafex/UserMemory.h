// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Checks the complete linear-memory range without reading or changing its bytes.
extern "C" [[nodiscard]] int FEXWasmValidateUserRange(const void* Pointer, std::size_t Size);

extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] int FEXWasmCopyFromUser(void* Dest, const void* Src, std::size_t Size);
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] int FEXWasmCopyToUser(void* Dest, const void* Src, std::size_t Size);
// Copies the accessible guest prefix and returns the number of bytes not copied.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] std::size_t
FEXWasmCopyToUserPartial(void* Dest, const void* Src, std::size_t Size);

// Internal preflight helper. Returns zero or a positive errno value and does
// not read or modify the guest range.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] int
FEXWasmValidateGuestRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size, uint32_t RequiredProtection);

// Prepares a guest range for an actual I/O copy. Unlike the strict validator,
// this may grow an adjacent MAP_GROWSDOWN mapping when the only failure is an
// unmapped address. It never reads or writes the guest range.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] int
FEXWasmPrepareGuestRangeForIO(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size,
                              uint32_t RequiredProtection) noexcept;

namespace FEXCore::CPU {
// Validate a complete range for an actual copy from guest memory. Unlike the
// pointer-only validator, this accepts explicitly backed auxiliary read spans.
[[nodiscard]] FEX_DEFAULT_VISIBILITY int ValidateWasmCopyFromGuestRange(
  FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size) noexcept;
// Validate a complete range for an actual copy to guest memory. This accepts
// explicitly backed, writable auxiliary spans without exposing them as host pointers.
[[nodiscard]] FEX_DEFAULT_VISIBILITY int ValidateWasmCopyToGuestRange(
  FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size) noexcept;
} // namespace FEXCore::CPU
