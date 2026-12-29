// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"
#include <FEXCore/fextl/memory.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
void NormalizeWasmIR(IR::IREmitter* IREmit) {
  NormalizeWasmX87ControlWords(IREmit);
  NormalizeWasmVectors(IREmit);
  NormalizeWasmMemoryEffects(IREmit);
}

void NormalizeWasmNonX86IR(IR::IREmitter* IREmit) {
  NormalizeWasmVectors(IREmit);
  NormalizeWasmMemoryEffects(IREmit);
  // The FEX dead-flag pass runs immediately after this normalizer. Preserve
  // flags at Stage 2 write exits through that pass, then erase the temporary
  // liveness sinks in ContextAccessNormalization before Wasm code generation.
  PrepareWasmStage2FlagLiveness(IREmit);
}

class ContextAccessNormalization final : public IR::Pass {
public:
  void Run(IR::IREmitter *IREmit) override {
    RemoveWasmStage2FlagLiveness(IREmit);
    if (!Manager || Manager->IsX86GuestMode()) {
      NormalizeWasmSMCBranches(IREmit);
    }
    NormalizeWasmLocalContextForwarding(IREmit);
    NormalizeWasmDeadFlagALU(IREmit);
    NormalizeWasmAlgebraic(IREmit);
    NormalizeWasmFlagSelects(IREmit);
    NormalizeWasmContextAccesses(IREmit);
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
