// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"
#include <FEXCore/fextl/memory.h>
#if defined(WAFEX_SNAPSHOT_COMPILER)
#include <ctime>
namespace Z2Prof {
inline uint64_t NowNs() noexcept {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}
extern uint64_t t_p_smc, t_p_lcf, t_p_dfa, t_p_alg, t_p_flg, t_p_ctx;
}
#endif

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
}

class ContextAccessNormalization final : public IR::Pass {
public:
  void Run(IR::IREmitter *IREmit) override {
#if defined(WAFEX_SNAPSHOT_COMPILER)
    uint64_t _a = Z2Prof::NowNs();
    if (!Manager || Manager->IsX86GuestMode()) {
      NormalizeWasmSMCBranches(IREmit);
    }
    uint64_t _b = Z2Prof::NowNs(); Z2Prof::t_p_smc += (_b - _a);
    NormalizeWasmLocalContextForwarding(IREmit);
    uint64_t _c = Z2Prof::NowNs(); Z2Prof::t_p_lcf += (_c - _b);
    NormalizeWasmDeadFlagALU(IREmit);
    uint64_t _d = Z2Prof::NowNs(); Z2Prof::t_p_dfa += (_d - _c);
    NormalizeWasmAlgebraic(IREmit);
    uint64_t _e = Z2Prof::NowNs(); Z2Prof::t_p_alg += (_e - _d);
    NormalizeWasmFlagSelects(IREmit);
    uint64_t _f = Z2Prof::NowNs(); Z2Prof::t_p_flg += (_f - _e);
    NormalizeWasmContextAccesses(IREmit);
    uint64_t _g = Z2Prof::NowNs(); Z2Prof::t_p_ctx += (_g - _f);
#else
    if (!Manager || Manager->IsX86GuestMode()) {
      NormalizeWasmSMCBranches(IREmit);
    }
    NormalizeWasmLocalContextForwarding(IREmit);
    NormalizeWasmDeadFlagALU(IREmit);
    NormalizeWasmAlgebraic(IREmit);
    NormalizeWasmFlagSelects(IREmit);
    NormalizeWasmContextAccesses(IREmit);
#endif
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
