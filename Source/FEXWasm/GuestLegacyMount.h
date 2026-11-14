// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}
namespace FEX::HLE {
class FileManager;

// Legacy namespace/mount syscall adapters for the Wasm software guest-memory
// model. These accept guest virtual addresses and stage all strings locally.
std::uint64_t FEXWasmMount(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, std::uint64_t GuestSource,
                           std::uint64_t GuestTarget, std::uint64_t GuestFilesystem, std::uint64_t Flags,
                           std::uint64_t GuestData);
std::uint64_t FEXWasmUmount2(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, std::uint64_t GuestTarget,
                             std::int32_t Flags);
std::uint64_t FEXWasmChroot(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, std::uint64_t GuestPath);
std::uint64_t FEXWasmPivotRoot(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager,
                               std::uint64_t GuestNewRoot, std::uint64_t GuestPutOld);
} // namespace FEX::HLE
