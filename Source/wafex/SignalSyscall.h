// SPDX-License-Identifier: MIT
#pragma once

namespace FEX::HLE::WasmSignals {

inline constexpr unsigned long ValidSyscall = 1;
inline constexpr unsigned long RestartSyscall = 2;

struct SignalSyscallState {
  long Result {};
  unsigned long Flags {};
};
static_assert(sizeof(SignalSyscallState) == 2 * sizeof(long));
static_assert(sizeof(long) == sizeof(void*));

#if defined(__wasm__)
extern "C" __attribute__((import_module("linux_signal_syscall_v1"), import_name("abi")))
int WafexSignalSyscallABI();
extern "C" __attribute__((import_module("linux_signal_syscall_v1"), import_name("frame")))
int WafexSignalSyscallFrame(SignalSyscallState* State);
extern "C" __attribute__((import_module("linux_signal_syscall_v1"), import_name("finish")))
int WafexSignalSyscallFinish(const SignalSyscallState* State);
#else
extern "C" int WafexSignalSyscallABI();
extern "C" int WafexSignalSyscallFrame(SignalSyscallState* State);
extern "C" int WafexSignalSyscallFinish(const SignalSyscallState* State);
#endif

} // namespace FEX::HLE::WasmSignals
