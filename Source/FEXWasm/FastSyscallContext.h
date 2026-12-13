// SPDX-License-Identifier: MIT
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU {
struct WasmMemoryPageCache;

struct WasmFastSyscallContext {
  static constexpr uint32_t FlagSingleThreadedNoCustomSig = 1u << 0;
  static constexpr uint32_t FlagSingleThreadedNoSharedMap = 1u << 1;

  const std::atomic<uint32_t>* SudEnabledPtr {};        // offset 0
  const std::atomic<uint32_t>* ActiveThreadCountPtr {}; // offset 8
  const std::atomic<bool>* HasSharedMappingsPtr {};     // offset 16
  std::atomic<uint32_t>* FdModeTable {};                // offset 24
  WasmMemoryPageCache* PageCache {};                    // offset 32
  const std::atomic<uint64_t>* MemorySeqPtr {};         // offset 40
  const std::atomic<uint32_t>* WriterStatePtr {};       // offset 48
  uint64_t AddressSpaceIdentity {};                     // offset 56
  uint64_t ExpectedCsIdx {};                            // offset 64
  const std::atomic<uint32_t>* HasCustomSignalHandlerPtr {}; // offset 72
  uint32_t FastFlags {};                                // offset 80
};
static_assert(sizeof(std::atomic<uint32_t>) == 4);
static_assert(sizeof(std::atomic<bool>) == 1);
} // namespace FEXCore::CPU

extern "C" const std::atomic<uint32_t>* FEXWasmGetHasCustomGuestSignalHandlerPtr() noexcept;
