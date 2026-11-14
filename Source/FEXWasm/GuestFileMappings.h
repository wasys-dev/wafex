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

// Maps an experimental MAP_PRIVATE regular-file backing at a guest address.
// Shared mappings, anonymous mappings, and unsupported mmap flags are rejected.
std::uint64_t WasmMapGuestPrivateFile(FEXCore::Context::Context* Context, SyscallHandler* Handler,
                                      FEXCore::Core::InternalThreadState* Thread, std::uint64_t Address, std::uint64_t Length,
                                      int Protection, int Flags, std::int32_t FD, std::int64_t Offset, std::uint64_t GuestAddressLimit = 0);
} // namespace FEX::HLE
