// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>

namespace FEXCore::CPU {
enum class WasmExitReason : uint64_t {
  Continue = 0,
  Syscall = 1,
  CallbackReturn = 2,
  SignalReturn = 3,
  LegacySignalReturn = 4,
  Stop = 5,
  GuestFault = 6,
  // Unclassified exits retain the original Syscall value for older code.
  DecodedSyscall = 7,
  DecodedInt80 = 8,
};
} // namespace FEXCore::CPU
