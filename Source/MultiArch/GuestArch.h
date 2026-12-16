// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace Wafex::MultiArch {

enum class GuestArch : uint8_t {
  Unknown = 0,
  X86_64 = 1,
  X86_32 = 2,
  ARM64 = 3,
  ARM32 = 4,
  RISCV64 = 5,
  RISCV32 = 6,
};

enum class MultiArchExitReason : uint32_t {
  None = 0,
  Branch = 1,
  Syscall = 2,
  Halt = 3,
  Trap = 4,
  IndirectBranch = 5,
  Unimplemented = 6,
};

inline const char* GuestArchName(GuestArch Arch) noexcept {
  switch (Arch) {
    case GuestArch::X86_64: return "x86_64";
    case GuestArch::X86_32: return "x86_32";
    case GuestArch::ARM64: return "arm64";
    case GuestArch::ARM32: return "arm32";
    case GuestArch::RISCV64: return "riscv64";
    case GuestArch::RISCV32: return "riscv32";
    default: return "unknown";
  }
}

struct alignas(16) MultiArchGuestState {
  uint64_t GPR[32] {};
  uint64_t PC {0};
  uint64_t Flags {0};
  uint64_t TPIDR {0};
  uint64_t FPCR {0};
  uint64_t FPSR {0};
  uint64_t SyscallNr {0};
  uint64_t SyscallArgs[6] {};
  uint64_t SyscallRet {0};
  uint32_t ExitReason {0};
  uint32_t Arch {0};
  uint64_t ExclusiveAddr {0};
  uint64_t ExclusiveVal {0};
  uint32_t ExclusiveValid {0};
  uint32_t Reserved0 {0};
  uint64_t TrapPC {0};
  uint32_t TrapInsn {0};
  uint32_t Reserved1 {0};
  uint64_t MemBase {0};
  uint64_t MemSize {0};
  uint64_t StepBudget {0};
  uint64_t InsnCount {0};
  alignas(16) uint8_t Vec[32][16] {};
  uint32_t FastSyscallEnabled {0};
  uint32_t Reserved2 {0};
  uint64_t Pid {1000};
  uint64_t Ppid {1};
  uint64_t Tid {1000};
  uint64_t Uid {0};
  uint64_t Euid {0};
  uint64_t Gid {0};
  uint64_t Egid {0};
};

static_assert(offsetof(MultiArchGuestState, GPR) == 0);
static_assert(offsetof(MultiArchGuestState, PC) == 256);
static_assert(offsetof(MultiArchGuestState, Flags) == 264);
static_assert(offsetof(MultiArchGuestState, TPIDR) == 272);
static_assert(offsetof(MultiArchGuestState, FPCR) == 280);
static_assert(offsetof(MultiArchGuestState, FPSR) == 288);
static_assert(offsetof(MultiArchGuestState, SyscallNr) == 296);
static_assert(offsetof(MultiArchGuestState, SyscallArgs) == 304);
static_assert(offsetof(MultiArchGuestState, SyscallRet) == 352);
static_assert(offsetof(MultiArchGuestState, ExitReason) == 360);
static_assert(offsetof(MultiArchGuestState, Arch) == 364);
static_assert(offsetof(MultiArchGuestState, ExclusiveAddr) == 368);
static_assert(offsetof(MultiArchGuestState, ExclusiveVal) == 376);
static_assert(offsetof(MultiArchGuestState, ExclusiveValid) == 384);
static_assert(offsetof(MultiArchGuestState, TrapPC) == 392);
static_assert(offsetof(MultiArchGuestState, TrapInsn) == 400);
static_assert(offsetof(MultiArchGuestState, MemBase) == 408);
static_assert(offsetof(MultiArchGuestState, MemSize) == 416);
static_assert(offsetof(MultiArchGuestState, StepBudget) == 424);
static_assert(offsetof(MultiArchGuestState, InsnCount) == 432);
static_assert(offsetof(MultiArchGuestState, Vec) == 448);
static_assert(offsetof(MultiArchGuestState, FastSyscallEnabled) == 960);
static_assert(offsetof(MultiArchGuestState, Pid) == 968);
static_assert(offsetof(MultiArchGuestState, Ppid) == 976);
static_assert(offsetof(MultiArchGuestState, Tid) == 984);
static_assert(sizeof(MultiArchGuestState) == 1024);

GuestArch DetectELFArch(const uint8_t* Data, size_t Size) noexcept;

} // namespace Wafex::MultiArch
