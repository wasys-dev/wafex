// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEXCore::CPU {
bool FEXWasmReadGuestInstructionBytes(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestAddress, void* HostDestination,
                                      size_t Length, uint64_t* FaultAddress) noexcept;

bool FEXWasmReadGuestReadOnlyData(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestAddress, void* HostDestination,
                                  size_t Length) noexcept;

bool FEXWasmTranslateGuestReadOnlyPage(FEXCore::Core::InternalThreadState* Thread, uint64_t GuestPage,
                                       uint64_t* HostPageOut) noexcept;
} // namespace FEXCore::CPU
