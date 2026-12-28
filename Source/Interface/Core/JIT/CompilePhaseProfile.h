// SPDX-License-Identifier: MIT
#pragma once

#include <chrono>
#include <cstdint>

namespace FEXCore::CPU {

struct CompilePhaseProfile {
  uint64_t Calls {0};
  uint64_t TotalNs {0};
  uint64_t SetupNs {0};           // 1. EnsureMappedX86Region + guards + SetupDecodeInstructionsAtEntry
  uint64_t BeforePreRAHookNs {0}; // 2+3. FrontendDecoder + FEX Pre-RA passes + wafex IR passes
  uint64_t AfterPreRAHookNs {0};  // 4. FEX RA + Post-RA passes
  uint64_t PostIRChecksNs {0};    // 5. ComputeDecodedSpanBytes + SnapshotLimit + CollectIRTelemetry + FindDirectCall
  uint64_t IrSetupAndScanNs {0};  // 6a. CompileWasm64IR setup/reorder/AllOps/CFG/SCC/locals/MruPlans
  uint64_t IrBlockPrePassNs {0};  // 6b. CompileWasm64IR per-block pre-passes (RMW/DeadFlag/ColdReplay/LiveAfterGpr/ElideExtLoad)
  uint64_t IrEmitLoopNs {0};      // 7. CompileWasm64IR EmitBlockOp lowering loop + FinishAndTake
  uint64_t FinalizeNs {0};        // 8. ModuleBuilder + FinalizeWithGlobals + WasmModuleBytes copy
  // Sub-breakdown of wafex IR passes (included inside BeforePreRAHookNs):
  uint64_t PassX87Ns {0};
  uint64_t PassVecNs {0};
  uint64_t PassMemEffNs {0};
  uint64_t PassSMCNs {0};
  uint64_t PassLocalCtxNs {0};
  uint64_t PassDeadFlagALUNs {0};
  uint64_t PassAlgNs {0};
  uint64_t PassFlagSelNs {0};
  uint64_t PassCtxAccNs {0};

  // Breakdown of 6a (IrSetupAndScanNs) & 6b (IrBlockPrePassNs):
  uint64_t IrBlocksReorderNs {0};
  uint64_t IrAllOpsScanNs {0};
  uint64_t IrCfgSccLocalsNs {0};
  uint64_t IrMruPlansNs {0};
  uint64_t IrFnCtorPrologueNs {0};
  uint64_t IrFnCtorOnlyNs {0};
  uint64_t IrDefUseNs {0};
  uint64_t IrBudgetEmitNs {0};
  uint64_t IrRestoreRestNs {0};
  uint64_t IrFlagsLiveNs {0};
  uint64_t IrDefCondTablesNs {0};
  uint64_t IrTempGprLiveNs {0};
  uint64_t IrDeadFlagRmwNs {0};
  uint64_t IrLiveAfterExtNs {0};
  // Breakdown of 7 (IrEmitLoopNs):
  uint64_t IrEmitOpLoopNs {0};
  uint64_t IrEmitEpilogueNs {0};
  uint64_t IrEmitHelpersNs {0};
  uint64_t IrEmitFinishNs {0};
  // Temporary W530 op_loop sub-profile:
  uint64_t W530ExitFnNs {0}, W530ExitFnCnt {0};
  uint64_t W530TailSeqNs {0}, W530TailSeqCnt {0};
  uint64_t W530CondJmpNs {0}, W530CondJmpCnt {0};
  uint64_t W530JmpNs {0}, W530JmpCnt {0};
  uint64_t W530SelNs {0}, W530SelCnt {0};
  uint64_t W530LoadRegNs {0}, W530LoadRegCnt {0};
  uint64_t W530StoreRegNs {0}, W530StoreRegCnt {0};
  uint64_t W530CopyNs {0}, W530CopyCnt {0};
  uint64_t W530MemNs {0}, W530MemCnt {0};
  uint64_t W530AluNs {0}, W530AluCnt {0};
  uint64_t W530OtherNs {0}, W530OtherCnt {0};
};

CompilePhaseProfile* ActiveCompilePhaseProfile() noexcept;
void SetCompilePhaseProfile(CompilePhaseProfile* Profile) noexcept;

inline uint64_t PhaseProfileNowNs() noexcept {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

} // namespace FEXCore::CPU
