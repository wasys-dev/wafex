// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestLegacyMmap.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/UserMemory.h"

#include <cerrno>
#include <cstdint>

namespace {
static_assert(sizeof(FEXWasmLegacyMmapArguments) == 24);
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY int
FEXWasmReadLegacyMmapArguments(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestArguments, FEXWasmLegacyMmapArguments* Arguments) {
  if (Frame == nullptr || Arguments == nullptr) {
    return -EFAULT;
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  FEXWasmLegacyMmapArguments Captured {};
  if (GuestArguments == 0 || sizeof(Captured) - 1 > UINT32_MAX - GuestArguments ||
      FEXWasmCopyFromUser(&Captured, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArguments)), sizeof(Captured)) != 0) {
    return -EFAULT;
  }
  *Arguments = Captured;
  return 0;
}
