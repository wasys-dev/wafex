// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoSetup(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t NrEvents, std::uint64_t GuestCtxPtr, bool Is32Bit);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoDestroy(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoSubmit(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::int64_t Nr, std::uint64_t GuestIocbPP, bool Is32Bit);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoCancel(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::uint64_t GuestIocb, std::uint64_t GuestResult);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoGetevents(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::int64_t MinNr, std::int64_t Nr,
  std::uint64_t GuestEvents, std::uint64_t GuestTimeout, bool Time64);

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoPgetevents(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::int64_t MinNr, std::int64_t Nr,
  std::uint64_t GuestEvents, std::uint64_t GuestTimeout, std::uint64_t GuestUSig, bool Time64, bool Is32Bit);

extern "C" FEX_DEFAULT_VISIBILITY void WafexResetAIOAfterFork() noexcept;
