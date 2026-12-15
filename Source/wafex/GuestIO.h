// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <atomic>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRead(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Buffer, uint64_t Count);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestWrite(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Buffer, uint64_t Count);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestPread(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Buffer,
                                                             uint64_t Count, int64_t Offset);
extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestPwrite(FEXCore::Core::CpuStateFrame* Frame, uint64_t FD, uint64_t Buffer,
                                                              uint64_t Count, int64_t Offset);
extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmInvalidateFdModeCache(int FD) noexcept;
extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmClearFdModeCache() noexcept;
extern "C" FEX_DEFAULT_VISIBILITY uint32_t FEXWasmGetFastNonRegularFdMode(FEXCore::Core::CpuStateFrame* Frame, int FD) noexcept;
FEX_DEFAULT_VISIBILITY std::atomic<uint32_t>* FEXWasmGetFdModeCacheTable() noexcept;
