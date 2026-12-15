// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEXCore::CPU {
bool Wasm64ReadGuestInstructionBytes(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestAddress, void* HostDestination,
                                      size_t Length, uint64_t* FaultAddress) noexcept;

bool Wasm64ReadGuestReadOnlyData(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestAddress, void* HostDestination,
                                  size_t Length) noexcept;

bool Wasm64TranslateGuestReadOnlyPage(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestPage,
                                       uint64_t* HostPageOut) noexcept;
} // namespace FEXCore::CPU
