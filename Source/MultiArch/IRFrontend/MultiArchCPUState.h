// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include "MultiArch/GuestArch.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Wafex::MultiArch::IRFrontend {

// Canonical mapping of MultiArchGuestState onto FEXCore::Core::CPUState without modifying FEXCore headers:
// - GPR[0..15]    -> CPUState::gregs[0..15] (also mapped to GPRFixed[0..15] Wasm locals)
// - GPR[16..31]   -> CPUState::mm[0..7][0..1] (16 * 8 = 128 bytes)
// - Vec[0..15]    -> CPUState::xmm.sse.data[0..15][0..1] (FPRFixed[0..15] Wasm v128 locals)
// - Vec[16..31]   -> CPUState::avx_high[0..15][0..1] (16 * 16 = 256 bytes)
// - PC            -> CPUState::rip
// - NZCV          -> CPUState::flags[X86State::RFLAG_NZCV_LOC] (4 bytes, ARM-native bit layout)
// - Auxiliary     -> CPUState::gs_cached, fs_cached, FIP, Dr6, Dr[0..3], Dr7, segment_arrays[0..1]

struct CPUStateOffsets {
  static constexpr uint32_t GPR0 = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, gregs[0]));
  static constexpr uint32_t GPRHighBase = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, mm[0][0]));
  static constexpr uint32_t Vec0 = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, xmm.sse.data[0]));
  static constexpr uint32_t VecHighBase = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, avx_high[0]));
  static constexpr uint32_t RIP = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, rip));
  static constexpr uint32_t NZCV = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, flags[FEXCore::X86State::RFLAG_NZCV_LOC]));

  static constexpr uint32_t TPIDR = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, gs_cached));
  static constexpr uint32_t FPCR = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, fs_cached));
  static constexpr uint32_t FPSR = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, FIP));
  static constexpr uint32_t SyscallNr = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, Dr6));
  static constexpr uint32_t SyscallArgsBase = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, Dr[0]));
  static constexpr uint32_t SyscallArg4 = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, Dr7));
  static constexpr uint32_t SyscallArg5 = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, segment_arrays[0]));
  static constexpr uint32_t SyscallRet = static_cast<uint32_t>(offsetof(FEXCore::Core::CPUState, segment_arrays[1]));

  static constexpr uint32_t GPROffset(uint32_t Reg) noexcept {
    return Reg < 16 ? (GPR0 + Reg * 8u) : (GPRHighBase + (Reg - 16u) * 8u);
  }
  static constexpr uint32_t VecOffset(uint32_t Reg) noexcept {
    return Reg < 16 ? (Vec0 + Reg * 16u) : (VecHighBase + (Reg - 16u) * 16u);
  }
  static constexpr uint32_t SyscallArgOffset(uint32_t Idx) noexcept {
    if (Idx < 4) return SyscallArgsBase + Idx * 8u;
    if (Idx == 4) return SyscallArg4;
    return SyscallArg5;
  }
};

static_assert(sizeof(FEXCore::Core::CPUState::mm) == 16 * 8);
static_assert(CPUStateOffsets::GPRHighBase + 16 * 8 <= sizeof(FEXCore::Core::CPUState));
static_assert(CPUStateOffsets::VecHighBase + 16 * 16 <= offsetof(FEXCore::Core::CPUState, xmm));

inline void PackMultiArchToCPUState(const MultiArchGuestState& Src, FEXCore::Core::CpuStateFrame& Dst) noexcept {
  for (uint32_t I = 0; I < 16; ++I) {
    Dst.State.gregs[I] = Src.GPR[I];
    std::memcpy(&Dst.State.mm[I >> 1][I & 1u], &Src.GPR[16 + I], sizeof(uint64_t));
    std::memcpy(Dst.State.xmm.sse.data[I], Src.Vec[I], 16);
    std::memcpy(Dst.State.avx_high[I], Src.Vec[16 + I], 16);
  }
  Dst.State.rip = Src.PC;
  const uint32_t NZCV = static_cast<uint32_t>(Src.Flags);
  std::memcpy(&Dst.State.flags[FEXCore::X86State::RFLAG_NZCV_LOC], &NZCV, sizeof(NZCV));
  Dst.State.gs_cached = Src.TPIDR;
  Dst.State.fs_cached = Src.FPCR;
  Dst.State.FIP = Src.FPSR;
  Dst.State.Dr6 = Src.SyscallNr;
  for (uint32_t I = 0; I < 4; ++I) {
    Dst.State.Dr[I] = Src.SyscallArgs[I];
  }
  Dst.State.Dr7 = Src.SyscallArgs[4];
  std::memcpy(&Dst.State.segment_arrays[0], &Src.SyscallArgs[5], sizeof(uint64_t));
  std::memcpy(&Dst.State.segment_arrays[1], &Src.SyscallRet, sizeof(uint64_t));
}

inline void UnpackCPUStateToMultiArch(const FEXCore::Core::CpuStateFrame& Src, MultiArchGuestState& Dst) noexcept {
  for (uint32_t I = 0; I < 16; ++I) {
    Dst.GPR[I] = Src.State.gregs[I];
    std::memcpy(&Dst.GPR[16 + I], &Src.State.mm[I >> 1][I & 1u], sizeof(uint64_t));
    std::memcpy(Dst.Vec[I], Src.State.xmm.sse.data[I], 16);
    std::memcpy(Dst.Vec[16 + I], Src.State.avx_high[I], 16);
  }
  Dst.PC = Src.State.rip;
  uint32_t NZCV = 0;
  std::memcpy(&NZCV, &Src.State.flags[FEXCore::X86State::RFLAG_NZCV_LOC], sizeof(NZCV));
  Dst.Flags = NZCV;
  Dst.TPIDR = Src.State.gs_cached;
  Dst.FPCR = Src.State.fs_cached;
  Dst.FPSR = Src.State.FIP;
  Dst.SyscallNr = Src.State.Dr6;
  for (uint32_t I = 0; I < 4; ++I) {
    Dst.SyscallArgs[I] = Src.State.Dr[I];
  }
  Dst.SyscallArgs[4] = Src.State.Dr7;
  std::memcpy(&Dst.SyscallArgs[5], &Src.State.segment_arrays[0], sizeof(uint64_t));
  std::memcpy(&Dst.SyscallRet, &Src.State.segment_arrays[1], sizeof(uint64_t));
}

} // namespace Wafex::MultiArch::IRFrontend
