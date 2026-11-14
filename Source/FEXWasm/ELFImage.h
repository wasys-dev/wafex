// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <elf.h>

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEX::HLE {
class SyscallMmapInterface;

struct WasmELFImage {
  uintptr_t LoadBias {};
  uintptr_t AllocationBase {};
  size_t AllocationSize {};
  uintptr_t BrkBase {};
};

[[nodiscard]] std::optional<WasmELFImage> LoadWasmDynamicELFImage(int FD, std::span<const Elf64_Phdr> Headers, size_t BrkReserve,
                                                                  SyscallMmapInterface* Handler, FEXCore::Core::InternalThreadState* Thread,
                                                                  uint64_t GuestAddressLimit = 0);
} // namespace FEX::HLE
