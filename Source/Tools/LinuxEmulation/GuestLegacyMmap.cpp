// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestLegacyMmap.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstdint>

namespace {
static_assert(sizeof(WafexLegacyMmapArguments) == 24);
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY int
WafexReadLegacyMmapArguments(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestArguments, WafexLegacyMmapArguments* Arguments) {
  if (Frame == nullptr || Arguments == nullptr) {
    return -EFAULT;
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  WafexLegacyMmapArguments Captured {};
  if (GuestArguments == 0 || sizeof(Captured) - 1 > UINT32_MAX - GuestArguments ||
      Wasm64CopyFromUser(&Captured, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestArguments)), sizeof(Captured)) != 0) {
    return -EFAULT;
  }
  *Arguments = Captured;
  return 0;
}
