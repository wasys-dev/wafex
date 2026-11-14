// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <elf.h>

namespace FEXCore::Context {
class Context;
}

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEX::HLE {
class SyscallHandler;

// LoadBias relocates guest image and brk addresses while preserving the source
// ELF's file offsets and backing layout.
[[nodiscard]] std::optional<uintptr_t>
InstallWasmFixedELFImage(FEXCore::Context::Context* Context, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread, int FD,
                         std::span<const Elf64_Phdr> Headers, size_t BrkReserve, std::uint64_t LoadBias = 0, bool RejectOverlap = false);
} // namespace FEX::HLE
