// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestPath.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "wafex/GuestPathCopy.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <cerrno>
#include <cstdint>

namespace FEX::HLE {
int WafexCopyGuestPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, char* HostBuffer,
                         std::size_t Capacity) noexcept {
  if (Frame == nullptr || HostBuffer == nullptr || (GuestAddress == 0 && Capacity > 0)) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  return CopyGuestPathChunked(GuestAddress, HostBuffer, Capacity, [](uint64_t Address, char* Dst, std::size_t Size) noexcept {
    return Wasm64CopyFromUser(Dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Size);
  });
}
} // namespace FEX::HLE
