// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>

#ifndef WASM64_THUNK_CORE_ABI_DECLARED
#define WASM64_THUNK_CORE_ABI_DECLARED

// These helpers are used by generated wasm64 host-thunk wrappers. Guest
// addresses are checked and copied through the active guest address space;
// a bad guest range is reported as a guest #PF and returns false.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool Wasm64ReadThunkArguments(void* Local, uint64_t GuestAddress, std::size_t Size) noexcept;

extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool
Wasm64WriteThunkResult(uint64_t GuestAddress, const void* Local, std::size_t Size) noexcept;

// Check the eventual result destination without modifying guest memory. The
// output address is written only if the complete range is writable.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool
Wasm64ValidateThunkResultRange(uint64_t GuestBase, std::size_t ResultOffset, std::size_t Size,
                                uint64_t* ResultAddress) noexcept;

#endif // WASM64_THUNK_CORE_ABI_DECLARED

// Reads a guest pointer using the current guest ABI width and zero-extends it
// into the 64-bit host-side representation.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool
WafexReadThunkPointer(uint64_t GuestAddress, uint32_t GuestPointerSize, uint64_t* Pointer) noexcept;

enum class WafexThunkStringReadResult : uint32_t {
  Success,
  GuestFault,
  TooLong,
};

// Reads a NUL-terminated string one byte at a time so a terminator at the end
// of a mapped range does not require the following byte to be readable.
// Capacity includes the space for the terminator.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] WafexThunkStringReadResult
WafexReadThunkString(char* Local, uint64_t GuestAddress, std::size_t Capacity,
                       std::size_t* StringLength) noexcept;

// Records a synchronous guest write page fault for address arithmetic failures
// that occur before a copy helper can be called.
extern "C" FEX_DEFAULT_VISIBILITY void
WafexRecordThunkWriteFault(uint64_t GuestAddress) noexcept;

using WafexDirtySpanCallback = void (*)(std::size_t Offset, std::size_t Size, void* UserData);

// Diffs guest memory [GuestAddress, GuestAddress + Size) in 4KB pages directly
// against HostBase while holding the guest memory guard once. Clean pages are
// never copied; dirty 4KB runs are copied into HostBase and reported via Callback.
extern "C" FEX_DEFAULT_VISIBILITY [[nodiscard]] bool
WafexDiffAndCopyGuestMappedRange(uint64_t GuestAddress, void* HostBase, std::size_t Size,
                                   WafexDirtySpanCallback Callback, void* UserData) noexcept;

// Tracks a host-mapped guest range for per-4KB-page dirty tracking.
extern "C" FEX_DEFAULT_VISIBILITY void
WafexTrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept;

extern "C" FEX_DEFAULT_VISIBILITY void
WafexUntrackGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept;

extern "C" FEX_DEFAULT_VISIBILITY void
WafexMarkGuestDirtyRange(uint64_t GuestBase, uint64_t Size) noexcept;
