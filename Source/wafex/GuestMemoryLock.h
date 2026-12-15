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
namespace FEXWasm {
void SetGuestMemoryLockTestAddressSpace(FEXCore::CPU::WasmGuestAddressSpace* AddressSpace) noexcept;
}
#endif

// x86 Linux memory-lock, home-node policy, accounting, swap, sealing, and pkey
// syscall adapters for Wasm64. X32 callers pass zero-extended addresses/lengths.
extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMlock64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMunlock64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMlock264(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len, std::uint32_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSetMempolicyHomeNode64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Start, std::uint64_t Len,
  std::uint64_t HomeNode, std::uint64_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestAcct64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestFilename);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSwapon64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::int32_t SwapFlags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSwapoff64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMseal64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len, std::uint64_t Flags);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestPkeyMprotect64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len,
  std::int32_t Prot, std::int32_t Pkey);
