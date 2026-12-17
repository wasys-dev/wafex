// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include "MultiArch/GuestArch.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Wafex::MultiArch::IRFrontend {

// Canonical mapping of MultiArchGuestState onto FEXCore::Core::CPUState without modifying FEXCore headers:
// - GPR[0..15]  -> CPUState::gregs[0..15] (also mapped to GPRFixed[0..15] Wasm locals)
// - GPR[16..31] -> CPUState::private_gdt[0..15] (16 * 8 = 128 bytes)
// - Vec[0..15]  -> CPUState::xmm.avx.data[0..15][0..1] (FPRFixed[0..15] Wasm v128 locals)
// - Vec[16..31] -> CPUState::avx_high[0..15][0..1] (16 * 16 = 256 bytes)
// - PC          -> CPUState::rip
// - NZCV        -> CPUState::flags[X86State::RFLAG_NZCV_LOC] (4 bytes, ARM-native bit layout)
// - Auxiliary   -> CPUState::private_gdt[16..30]

struct CPUStateOffsets {
  static constexpr uint32_t GPR0 = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, gregs[0]));
  static constexpr uint32_t GPRHighBase = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[0]));
  static constexpr uint32_t Vec0 = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, xmm.sse.data[0]));
  static constexpr uint32_t VecHighBase = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, avx_high[0]));
  static constexpr uint32_t RIP = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, rip));
  static constexpr uint32_t NZCV = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, flags[FEXCore::X86State::RFLAG_NZCV_LOC]));

  static constexpr uint32_t TPIDR = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[16]));
  static constexpr uint32_t FPCR = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[17]));
  static constexpr uint32_t FPSR = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[18]));
  static constexpr uint32_t SyscallNr = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[19]));
  static constexpr uint32_t SyscallArgsBase = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[20]));
  static constexpr uint32_t SyscallRet = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[26]));
  static constexpr uint32_t ExclusiveAddr = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[27]));
  static constexpr uint32_t ExclusiveVal = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[28]));
  static constexpr uint32_t ExclusiveValid = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[29]));
  static constexpr uint32_t ExitReason = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[30]));
  static constexpr uint32_t Arch = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, private_gdt[30]) + 4);

  static constexpr uint32_t GPROffset(uint32_t Reg) noexcept {
    return Reg < 16 ? (GPR0 + Reg * 8u) : (GPRHighBase + (Reg - 16u) * 8u);
  }
  static constexpr uint32_t VecOffset(uint32_t Reg) noexcept {
    return Reg < 16 ? (Vec0 + Reg * 16u) : (VecHighBase + (Reg - 16u) * 16u);
  }
  static constexpr uint32_t SyscallArgOffset(uint32_t Idx) noexcept {
    return SyscallArgsBase + Idx * 8u;
  }
};

static_assert(sizeof(FEXCore::Core::CPUState::private_gdt) >= 31 * 8);
static_assert(CPUStateOffsets::GPRHighBase + 16 * 8 <= offsetof(FEXCore::Core::CPUState, private_gdt[16]));
static_assert(CPUStateOffsets::Arch + 4 <= sizeof(FEXCore::Core::CPUState));
static_assert(CPUStateOffsets::VecHighBase + 16 * 16 <= offsetof(FEXCore::Core::CPUState, xmm));

inline void PackMultiArchToCPUState(const MultiArchGuestState& Src, FEXCore::Core::CpuStateFrame& Dst) noexcept {
  for (uint32_t I = 0; I < 16; ++I) {
    Dst.State.gregs[I] = Src.GPR[I];
    std::memcpy(&Dst.State.private_gdt[I], &Src.GPR[16 + I], sizeof(uint64_t));
    std::memcpy(Dst.State.xmm.sse.data[I], Src.Vec[I], 16);
    std::memcpy(Dst.State.avx_high[I], Src.Vec[16 + I], 16);
  }
  Dst.State.rip = Src.PC;
  const uint32_t NZCV = static_cast<uint32_t>(Src.Flags);
  std::memcpy(&Dst.State.flags[FEXCore::X86State::RFLAG_NZCV_LOC], &NZCV, sizeof(NZCV));
  std::memcpy(&Dst.State.private_gdt[16], &Src.TPIDR, sizeof(uint64_t));
  std::memcpy(&Dst.State.private_gdt[17], &Src.FPCR, sizeof(uint64_t));
  std::memcpy(&Dst.State.private_gdt[18], &Src.FPSR, sizeof(uint64_t));
  std::memcpy(&Dst.State.private_gdt[19], &Src.SyscallNr, sizeof(uint64_t));
  for (uint32_t I = 0; I < 6; ++I) {
    std::memcpy(&Dst.State.private_gdt[20 + I], &Src.SyscallArgs[I], sizeof(uint64_t));
  }
  std::memcpy(&Dst.State.private_gdt[26], &Src.SyscallRet, sizeof(uint64_t));
  std::memcpy(&Dst.State.private_gdt[27], &Src.ExclusiveAddr, sizeof(uint64_t));
  std::memcpy(&Dst.State.private_gdt[28], &Src.ExclusiveVal, sizeof(uint64_t));
  const uint64_t ExclV = Src.ExclusiveValid;
  std::memcpy(&Dst.State.private_gdt[29], &ExclV, sizeof(uint64_t));
  const uint64_t ReasonArch = static_cast<uint64_t>(Src.ExitReason) | (static_cast<uint64_t>(Src.Arch) << 32);
  std::memcpy(&Dst.State.private_gdt[30], &ReasonArch, sizeof(uint64_t));
}

inline void UnpackCPUStateToMultiArch(const FEXCore::Core::CpuStateFrame& Src, MultiArchGuestState& Dst) noexcept {
  for (uint32_t I = 0; I < 16; ++I) {
    Dst.GPR[I] = Src.State.gregs[I];
    std::memcpy(&Dst.GPR[16 + I], &Src.State.private_gdt[I], sizeof(uint64_t));
    std::memcpy(Dst.Vec[I], Src.State.xmm.sse.data[I], 16);
    std::memcpy(Dst.Vec[16 + I], Src.State.avx_high[I], 16);
  }
  Dst.PC = Src.State.rip;
  uint32_t NZCV = 0;
  std::memcpy(&NZCV, &Src.State.flags[FEXCore::X86State::RFLAG_NZCV_LOC], sizeof(NZCV));
  Dst.Flags = NZCV;
  std::memcpy(&Dst.TPIDR, &Src.State.private_gdt[16], sizeof(uint64_t));
  std::memcpy(&Dst.FPCR, &Src.State.private_gdt[17], sizeof(uint64_t));
  std::memcpy(&Dst.FPSR, &Src.State.private_gdt[18], sizeof(uint64_t));
  std::memcpy(&Dst.SyscallNr, &Src.State.private_gdt[19], sizeof(uint64_t));
  for (uint32_t I = 0; I < 6; ++I) {
    std::memcpy(&Dst.SyscallArgs[I], &Src.State.private_gdt[20 + I], sizeof(uint64_t));
  }
  std::memcpy(&Dst.SyscallRet, &Src.State.private_gdt[26], sizeof(uint64_t));
  std::memcpy(&Dst.ExclusiveAddr, &Src.State.private_gdt[27], sizeof(uint64_t));
  std::memcpy(&Dst.ExclusiveVal, &Src.State.private_gdt[28], sizeof(uint64_t));
  uint64_t ExclV = 0;
  std::memcpy(&ExclV, &Src.State.private_gdt[29], sizeof(uint64_t));
  Dst.ExclusiveValid = static_cast<uint32_t>(ExclV);
  uint64_t ReasonArch = 0;
  std::memcpy(&ReasonArch, &Src.State.private_gdt[30], sizeof(uint64_t));
  Dst.ExitReason = static_cast<uint32_t>(ReasonArch & 0xffffffffu);
  Dst.Arch = static_cast<uint32_t>(ReasonArch >> 32);
}

} // namespace Wafex::MultiArch::IRFrontend
