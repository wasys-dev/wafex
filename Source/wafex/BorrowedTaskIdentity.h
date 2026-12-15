// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <optional>

namespace FEX::HLE {

// Handles identity and private descriptor-table operations in the borrowed
// child. Returns a raw x86-64 Linux result, or nullopt to continue dispatch.
std::optional<std::uint64_t> TryBorrowedTaskIdentitySyscall(std::uint64_t Number, std::uint64_t Arg0, std::uint64_t Arg1,
                                                          std::uint64_t Arg2) noexcept;

} // namespace FEX::HLE
