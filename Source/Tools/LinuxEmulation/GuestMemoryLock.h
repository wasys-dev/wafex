// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
class WasmGuestAddressSpace;
}

#if !defined(ARCHITECTURE_wasm64)
namespace Wafex {
void SetGuestMemoryLockTestAddressSpace(FEXCore::CPU::WasmGuestAddressSpace* AddressSpace) noexcept;
}
#endif

// x86 Linux memory-lock, home-node policy, accounting, swap, sealing, and pkey
// syscall adapters for Wasm64. X32 callers pass zero-extended addresses/lengths.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMlock64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMunlock64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMlock264(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSetMempolicyHomeNode64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Start, std::uint64_t Len,
  std::uint64_t HomeNode, std::uint64_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestAcct64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFilename);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSwapon64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::int32_t SwapFlags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSwapoff64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMseal64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len, std::uint64_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestPkeyMprotect64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len,
  std::int32_t Prot, std::int32_t Pkey);
