// SPDX-License-Identifier: MIT
#pragma once

#include <linux/filter.h>
#include <linux/seccomp.h>

#include <cstdint>
#include <span>

namespace FEXCore::CPU {

/// Validate a classic seccomp BPF program. Returns 0 on success or -EINVAL.
[[nodiscard]] int ValidateSeccompBPF(std::span<const sock_filter> Filter);

/// Execute a previously validated, immutable seccomp BPF program.
[[nodiscard]] std::uint32_t
ExecuteSeccompBPF(std::span<const sock_filter> Filter,
                  const seccomp_data &Data);

} // namespace FEXCore::CPU
