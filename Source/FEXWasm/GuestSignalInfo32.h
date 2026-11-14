// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <optional>
#include <signal.h>

namespace FEX::HLE::Wasm {
// Convert a complete, already-owned 128-byte i386 compat_siginfo record to
// the target siginfo ABI. A present override matches compat queue syscalls;
// nullopt preserves the user signo for pidfd_send_signal validation.
__attribute__((visibility("hidden"))) void ConvertCompatSigInfo32ToHost(
  const void* GuestWire, siginfo_t& HostInfo, std::optional<std::int32_t> SignoOverride) noexcept;

// Convert host siginfo fields back to the fixed 128-byte i386 compat wire
// format. GuestWire points to an owned writable 128-byte buffer.
__attribute__((visibility("hidden"))) void ConvertHostSigInfoToCompat32(
  const siginfo_t& HostInfo, void* GuestWire) noexcept;
} // namespace FEX::HLE::Wasm
