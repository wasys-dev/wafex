// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Miscellaneous Wasm64 syscall adapters for VM/pkey/membarrier/mlockall
// registrations that otherwise pass raw guest VAs or host-specific state.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestRemapFilePages64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Size,
  std::int32_t Prot, std::uint64_t Pgoff, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPkeyAlloc64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Flags, std::uint32_t AccessRights);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPkeyFree64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pkey);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMembarrier64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Cmd, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMlockall64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMunlockall64(
  FEXCore::Core::CpuStateFrame* Frame);
