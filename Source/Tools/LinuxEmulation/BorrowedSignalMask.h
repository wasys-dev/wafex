// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {

// x86-64 rt_sigprocmask for a borrowed child whose host signals must remain
// physically blocked until the owner completes exec or exit handoff.
std::uint64_t WasmBorrowedSignalMask(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t& LogicalMask, int How,
                                   std::uint64_t GuestSet, std::uint64_t GuestOldSet, std::uint64_t SetSize);

} // namespace FEX::HLE
