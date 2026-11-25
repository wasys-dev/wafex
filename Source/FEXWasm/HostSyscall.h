// SPDX-License-Identifier: MIT
#pragma once

#include <unistd.h>

namespace FEXWasm {
// The Wasm musl syscall implementation reads six variadic machine words,
// even when the selected Linux syscall consumes fewer arguments.
inline long HostSyscall(long Number, long A = 0, long B = 0, long C = 0, long D = 0, long E = 0, long F = 0) noexcept {
  return ::syscall(Number, A, B, C, D, E, F);
}
} // namespace FEXWasm
