// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestExecve64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath,
                                                                     std::uint64_t GuestArgv, std::uint64_t GuestEnvp, std::int32_t DirFD,
                                                                     std::int32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestExecve32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath,
                                                                     std::uint64_t GuestArgv, std::uint64_t GuestEnvp, std::int32_t DirFD,
                                                                     std::int32_t Flags);

#if defined(ARCHITECTURE_wasm64)
FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmExecNamedELF(FEXCore::Core::CpuStateFrame* Frame, const char* ResolvedPath,
                                                        const char* GuestPath, char* const* Argv, char* const* Envp, int Flags);
#endif
