// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/Core/JIT/CompilePhaseProfile.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"
#include <FEXCore/fextl/memory.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
void NormalizeWasmIR(IR::IREmitter* IREmit) {
  auto* Prof = ActiveCompilePhaseProfile();
  if (!Prof) {
    NormalizeWasmX87ControlWords(IREmit);
    NormalizeWasmVectors(IREmit);
    NormalizeWasmMemoryEffects(IREmit);
    return;
  }
  uint64_t T0 = PhaseProfileNowNs();
  NormalizeWasmX87ControlWords(IREmit);
  uint64_t T1 = PhaseProfileNowNs();
  NormalizeWasmVectors(IREmit);
  uint64_t T2 = PhaseProfileNowNs();
  NormalizeWasmMemoryEffects(IREmit);
  uint64_t T3 = PhaseProfileNowNs();
  Prof->PassX87Ns += T1 - T0;
  Prof->PassVecNs += T2 - T1;
  Prof->PassMemEffNs += T3 - T2;
}

void NormalizeWasmNonX86IR(IR::IREmitter* IREmit) {
  NormalizeWasmVectors(IREmit);
  NormalizeWasmMemoryEffects(IREmit);
}

class ContextAccessNormalization final : public IR::Pass {
public:
  void Run(IR::IREmitter *IREmit) override {
    auto* Prof = ActiveCompilePhaseProfile();
    if (!Prof) {
      if (!Manager || Manager->IsX86GuestMode()) {
        NormalizeWasmSMCBranches(IREmit);
      }
      NormalizeWasmLocalContextForwarding(IREmit);
      NormalizeWasmDeadFlagALU(IREmit);
      NormalizeWasmAlgebraic(IREmit);
      NormalizeWasmFlagSelects(IREmit);
      NormalizeWasmContextAccesses(IREmit);
      return;
    }
    uint64_t T0 = PhaseProfileNowNs();
    if (!Manager || Manager->IsX86GuestMode()) {
      NormalizeWasmSMCBranches(IREmit);
    }
    uint64_t T1 = PhaseProfileNowNs();
    NormalizeWasmLocalContextForwarding(IREmit);
    uint64_t T2 = PhaseProfileNowNs();
    NormalizeWasmDeadFlagALU(IREmit);
    uint64_t T3 = PhaseProfileNowNs();
    NormalizeWasmAlgebraic(IREmit);
    uint64_t T4 = PhaseProfileNowNs();
    NormalizeWasmFlagSelects(IREmit);
    uint64_t T5 = PhaseProfileNowNs();
    NormalizeWasmContextAccesses(IREmit);
    uint64_t T6 = PhaseProfileNowNs();
    Prof->PassSMCNs += T1 - T0;
    Prof->PassLocalCtxNs += T2 - T1;
    Prof->PassDeadFlagALUNs += T3 - T2;
    Prof->PassAlgNs += T4 - T3;
    Prof->PassFlagSelNs += T5 - T4;
    Prof->PassCtxAccNs += T6 - T5;
  }
};
} // namespace

void ConfigureWasmPasses(IR::PassManager &PassManager) {
  PassManager.SetDeadFlagBranchFolder(FoldDeadCompareBranch);
  PassManager.SetIRNormalizer(NormalizeWasmIR);
  PassManager.SetNonX86IRNormalizer(NormalizeWasmNonX86IR);
  Require(PassManager.InsertPassBefore(
              fextl::make_unique<ContextAccessNormalization>(), "RA") !=
              nullptr,
          "Wasm context normalization requires the register-allocation pass");

  // The shared RA represents allocated registers with a 32-bit mask; keep each
  // set within bits 0..30.
  static_assert(Wasm64AllocatedGPRCount > 0 && Wasm64AllocatedGPRCount <= 31);
  static_assert(Wasm64AllocatedFPRCount > 0 && Wasm64AllocatedFPRCount <= 31);

  auto *RegisterAllocation =
      PassManager.GetPass<IR::RegisterAllocationPass>("RA");
  RegisterAllocation->AddRegisters(IR::RegClass::GPR, Wasm64AllocatedGPRCount);
  RegisterAllocation->AddRegisters(IR::RegClass::GPRFixed, Wasm64FixedGPRCount);
  RegisterAllocation->AddRegisters(IR::RegClass::FPR, Wasm64AllocatedFPRCount);
  RegisterAllocation->AddRegisters(IR::RegClass::FPRFixed, Wasm64FixedFPRCount);
  RegisterAllocation->SetNumPairRegs(0);
}
} // namespace FEXCore::CPU::Wasm64
