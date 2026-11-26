// SPDX-License-Identifier: MIT
#pragma once

namespace FEX::HLE {

// Call in the borrowed child after translated state is torn down, with its
// independent sighand and host signals still blocked.
[[noreturn]] void TerminateWasmBorrowedFault(int Signal) noexcept;

} // namespace FEX::HLE
