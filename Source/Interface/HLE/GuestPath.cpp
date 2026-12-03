// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestPath.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestPathCopy.h"
#include "FEXWasm/UserMemory.h"

#include <cerrno>
#include <cstdint>

namespace FEX::HLE {
int FEXWasmCopyGuestPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, char* HostBuffer,
                         std::size_t Capacity) noexcept {
  if (Frame == nullptr || HostBuffer == nullptr || (GuestAddress == 0 && Capacity > 0)) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  return CopyGuestPathChunked(GuestAddress, HostBuffer, Capacity, [](uint64_t Address, char* Dst, std::size_t Size) noexcept {
    return FEXWasmCopyFromUser(Dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(Address)), Size);
  });
}
} // namespace FEX::HLE
