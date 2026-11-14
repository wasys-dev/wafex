// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>

// These helpers are used by generated wasm64 host-thunk wrappers. Guest
// addresses are checked and copied through the active guest address space;
// a bad guest range is reported as a guest #PF and returns false.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool FEXWasmReadThunkArguments(void* Local, uint64_t GuestAddress, std::size_t Size) noexcept;

// Reads a guest pointer using the current guest ABI width and zero-extends it
// into the 64-bit host-side representation.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool
FEXWasmReadThunkPointer(uint64_t GuestAddress, uint32_t GuestPointerSize, uint64_t* Pointer) noexcept;

enum class FEXWasmThunkStringReadResult : uint32_t {
  Success,
  GuestFault,
  TooLong,
};

// Reads a NUL-terminated string one byte at a time so a terminator at the end
// of a mapped range does not require the following byte to be readable.
// Capacity includes the space for the terminator.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] FEXWasmThunkStringReadResult
FEXWasmReadThunkString(char* Local, uint64_t GuestAddress, std::size_t Capacity,
                       std::size_t* StringLength) noexcept;

extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool
FEXWasmWriteThunkResult(uint64_t GuestAddress, const void* Local, std::size_t Size) noexcept;

// Records a synchronous guest write page fault for address arithmetic failures
// that occur before a copy helper can be called.
extern "C" FEX_DEFAULT_VISIBILITY void
FEXWasmRecordThunkWriteFault(uint64_t GuestAddress) noexcept;

// Check the eventual result destination without modifying guest memory. The
// output address is written only if the complete range is writable.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool
FEXWasmValidateThunkResultRange(uint64_t GuestBase, std::size_t ResultOffset, std::size_t Size,
                                uint64_t* ResultAddress) noexcept;
