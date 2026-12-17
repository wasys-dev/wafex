// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Frontends/MultiArchCPUState.h"
#include "MultiArch/GuestArch.h"

#include <FEXCore/Core/CoreState.h>

#include <cstdint>
#include <cstring>

namespace Wafex::MultiArch::IRFrontend {

using CPUStateOffsets = FEXCore::Frontend::CPUStateOffsets;

inline void PackMultiArchToCPUState(const MultiArchGuestState& Src, FEXCore::Core::CpuStateFrame& Dst) noexcept {
  for (uint32_t I = 0; I < 16; ++I) {
    Dst.State.gregs[I] = Src.GPR[I];
    Dst.State.MultiArch.ExtGPR[I] = Src.GPR[16 + I];
    std::memcpy(Dst.State.xmm.sse.data[I], Src.Vec[I], 16);
    std::memcpy(Dst.State.MultiArch.ExtVec[I], Src.Vec[16 + I], 16);
  }
  Dst.State.rip = Src.PC;
  const uint32_t NZCV = static_cast<uint32_t>(Src.Flags);
  std::memcpy(&Dst.State.flags[FEXCore::X86State::RFLAG_NZCV_LOC], &NZCV, sizeof(NZCV));
  Dst.State.MultiArch.TPIDR = Src.TPIDR;
  Dst.State.MultiArch.FPCR = Src.FPCR;
  Dst.State.MultiArch.FPSR = Src.FPSR;
  Dst.State.MultiArch.SyscallNr = Src.SyscallNr;
  for (uint32_t I = 0; I < 6; ++I) {
    Dst.State.MultiArch.SyscallArgs[I] = Src.SyscallArgs[I];
  }
  Dst.State.MultiArch.SyscallRet = Src.SyscallRet;
}

inline void UnpackCPUStateToMultiArch(const FEXCore::Core::CpuStateFrame& Src, MultiArchGuestState& Dst) noexcept {
  for (uint32_t I = 0; I < 16; ++I) {
    Dst.GPR[I] = Src.State.gregs[I];
    Dst.GPR[16 + I] = Src.State.MultiArch.ExtGPR[I];
    std::memcpy(Dst.Vec[I], Src.State.xmm.sse.data[I], 16);
    std::memcpy(Dst.Vec[16 + I], Src.State.MultiArch.ExtVec[I], 16);
  }
  Dst.PC = Src.State.rip;
  uint32_t NZCV = 0;
  std::memcpy(&NZCV, &Src.State.flags[FEXCore::X86State::RFLAG_NZCV_LOC], sizeof(NZCV));
  Dst.Flags = NZCV;
  Dst.TPIDR = Src.State.MultiArch.TPIDR;
  Dst.FPCR = Src.State.MultiArch.FPCR;
  Dst.FPSR = Src.State.MultiArch.FPSR;
  Dst.SyscallNr = Src.State.MultiArch.SyscallNr;
  for (uint32_t I = 0; I < 6; ++I) {
    Dst.SyscallArgs[I] = Src.State.MultiArch.SyscallArgs[I];
  }
  Dst.SyscallRet = Src.State.MultiArch.SyscallRet;
}

} // namespace Wafex::MultiArch::IRFrontend
