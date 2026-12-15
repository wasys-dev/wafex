// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

// Miscellaneous Wasm64 syscall adapters for VM/pkey/membarrier/mlockall
// registrations that otherwise pass raw guest VAs or host-specific state.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestRemapFilePages64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Size,
  std::int32_t Prot, std::uint64_t Pgoff, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPkeyAlloc64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Flags, std::uint32_t AccessRights);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPkeyFree64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pkey);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMembarrier64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Cmd, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMlockall64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMunlockall64(
  FEXCore::Core::CpuStateFrame* Frame);
