// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMbind(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len, std::int32_t Mode,
  std::uint64_t GuestNodemask, std::uint64_t Maxnode, std::uint32_t Flags, bool Is32Bit);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestSetMempolicy(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Mode, std::uint64_t GuestNodemask,
  std::uint64_t Maxnode, bool Is32Bit);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestGetMempolicy(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestModeOut, std::uint64_t GuestNodemaskOut,
  std::uint64_t Maxnode, std::uint64_t Addr, std::uint64_t Flags, bool Is32Bit);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMigratePages(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t Maxnode,
  std::uint64_t GuestOldNodes, std::uint64_t GuestNewNodes, bool Is32Bit);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmGuestMovePages(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t Count, std::uint64_t GuestPages,
  std::uint64_t GuestNodes, std::uint64_t GuestStatus, std::int32_t Flags, bool Is32Bit);
