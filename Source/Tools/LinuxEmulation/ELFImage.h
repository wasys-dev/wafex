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

#ifndef WASM64_ELF_IMAGE_STRUCT_INCLUDED
#define WASM64_ELF_IMAGE_STRUCT_INCLUDED

struct WasmELFImage {
  uintptr_t LoadBias {};
  uintptr_t AllocationBase {};
  size_t AllocationSize {};
  uintptr_t BrkBase {};
};

#endif // WASM64_ELF_IMAGE_STRUCT_INCLUDED

[[nodiscard]] std::optional<WasmELFImage> LoadWasmDynamicELFImage(int FD, std::span<const Elf64_Phdr> Headers, size_t BrkReserve,
                                                                  SyscallMmapInterface* Handler, FEXCore::Core::InternalThreadState* Thread,
                                                                  uint64_t GuestAddressLimit = 0);
} // namespace FEX::HLE
