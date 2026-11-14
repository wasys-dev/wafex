// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestPath.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/UserMemory.h"

#include <cerrno>
#include <cstdint>
#include <limits>

namespace FEX::HLE {
int FEXWasmCopyGuestPath(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, char* HostBuffer,
                         std::size_t Capacity) noexcept {
  if (Frame == nullptr || HostBuffer == nullptr) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  for (std::size_t Offset = 0; Offset < Capacity; ++Offset) {
    if (Offset > std::numeric_limits<uint64_t>::max() - GuestAddress) {
      return EFAULT;
    }
    const uint64_t CurrentAddress = GuestAddress + Offset;
    if (CurrentAddress > std::numeric_limits<uintptr_t>::max()) {
      return EFAULT;
    }

    char Value {};
    const int CopyError = FEXWasmCopyFromUser(&Value, reinterpret_cast<const void*>(static_cast<uintptr_t>(CurrentAddress)), sizeof(Value));
    if (CopyError != 0) {
      return CopyError;
    }
    HostBuffer[Offset] = Value;
    if (Value == '\0') {
      return 0;
    }
  }

  return ENAMETOOLONG;
}
} // namespace FEX::HLE
