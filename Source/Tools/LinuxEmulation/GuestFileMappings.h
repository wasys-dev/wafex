// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Context {
class Context;
}
namespace FEXCore::Core {
struct InternalThreadState;
}
namespace FEX::HLE {
class SyscallHandler;
struct WasmAuxiliaryFileMappingSession;

// Maps a file-backed private or shared guest VMA. A trusted caller can supply
// an immutable-file lease session whose owner covers every user of the
// resulting mappings, including any children that inherit them.
std::uint64_t WasmMapGuestPrivateFile(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                      FEXCore::Core::InternalThreadState* Thread, std::uint64_t Address, std::uint64_t Length,
                                      int Protection, int Flags, std::int32_t FD, std::int64_t Offset, std::uint64_t GuestAddressLimit = 0,
                                      const WasmAuxiliaryFileMappingSession* Auxiliary = nullptr);
} // namespace FEX::HLE
