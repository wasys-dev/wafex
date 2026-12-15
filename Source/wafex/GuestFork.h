// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>
#include <optional>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
struct clone3_args;

// An engaged result has Linux syscall return semantics, including failures.
// A disengaged result leaves an unsupported profile to the caller.
FEX_DEFAULT_VISIBILITY std::optional<std::uint64_t> TryWasmGuestFork(FEXCore::Core::CpuStateFrame* Frame, const clone3_args& Clone);

#if defined(FEX_WASM_SHARED_GUEST_VFORK) && FEX_WASM_SHARED_GUEST_VFORK
FEX_DEFAULT_VISIBILITY bool IsWasmBorrowedForkFrame(FEXCore::Core::CpuStateFrame* Frame) noexcept;
FEX_DEFAULT_VISIBILITY bool TryStopWasmBorrowedForkOnFault(FEXCore::Core::CpuStateFrame* Frame, int Signal) noexcept;
FEX_DEFAULT_VISIBILITY std::optional<std::uint64_t> TryQueueWasmBorrowedExec(FEXCore::Core::CpuStateFrame* Frame, int DirFD,
                                                                          const char* Path, char* const* Argv,
                                                                          char* const* Envp, int Flags, int InheritedChildFD = -1) noexcept;
FEX_DEFAULT_VISIBILITY std::optional<std::uint64_t> TryWasmBorrowedForkSyscall(FEXCore::Core::CpuStateFrame* Frame,
                                                                          std::uint64_t Number, std::uint64_t Arg0,
                                                                          std::uint64_t Arg1, std::uint64_t Arg2, std::uint64_t Arg3);
#endif
} // namespace FEX::HLE
