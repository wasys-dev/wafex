// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/Core/JIT/CompilePhaseProfile.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/vector.h>
#include <cstddef>

namespace FEXCore::CPU::Wasm64 {
namespace {
void NormalizeWasmIR(IR::IREmitter* IREmit) {
  bool NeedX87 = false;
  bool NeedVec = false;
  // Z2 W560: Collect MemoryEffects worklists during this scan so NormalizeWasmMemoryEffects skips its duplicate full-IR walk.
  thread_local fextl::vector<IR::Ref> LoadNodes;
  thread_local fextl::vector<IR::Ref> VecElemNodes;
  thread_local fextl::vector<IR::Ref> VecBcastNodes;
  LoadNodes.clear();
  VecElemNodes.clear();
  VecBcastNodes.clear();
  if (IREmit != nullptr) {
    const IR::IRListView View = IREmit->ViewIR();
    if (View.PostRA()) {
      return;
    }
    for (auto [BlockNode, BlockHeader] : View.GetBlocks()) {
      (void)BlockHeader;
      for (auto [CodeNode, Op] : View.GetCode(BlockNode)) {
        switch (Op->Op) {
        case IR::OP_STORECONTEXT:
          if (!NeedX87 && Op->Size == IR::OpSize::i16Bit) {
            const auto* Store = View.GetOp<IR::IROp_StoreContext>(CodeNode);
            if (Store->Class == IR::RegClass::GPR &&
                Store->Offset == offsetof(FEXCore::Core::CPUState, FCW)) {
              NeedX87 = true;
            }
          }
          break;
        case IR::OP_VEXTRACTTOGPR:
        case IR::OP_VSRSHR:
          NeedVec = true;
          break;
        case IR::OP_LOADMEM:
        case IR::OP_LOADMEMTSO:
          LoadNodes.push_back(CodeNode);
          break;
        case IR::OP_VLOADVECTORELEMENT:
          VecElemNodes.push_back(CodeNode);
          break;
        case IR::OP_VBROADCASTFROMMEM:
          VecBcastNodes.push_back(CodeNode);
          break;
        default:
          break;
        }
      }
    }
  }
  const bool NeedMemEff = !LoadNodes.empty() || !VecElemNodes.empty() || !VecBcastNodes.empty();
  auto* Prof = ActiveCompilePhaseProfile();
  if (!Prof) {
    if (NeedX87) NormalizeWasmX87ControlWords(IREmit);
    if (NeedVec) NormalizeWasmVectors(IREmit);
    if (NeedMemEff) NormalizeWasmMemoryEffectsCollected(IREmit, LoadNodes, VecElemNodes, VecBcastNodes);
    return;
  }
  uint64_t T0 = PhaseProfileNowNs();
  if (NeedX87) NormalizeWasmX87ControlWords(IREmit);
  uint64_t T1 = PhaseProfileNowNs();
  if (NeedVec) NormalizeWasmVectors(IREmit);
  uint64_t T2 = PhaseProfileNowNs();
  if (NeedMemEff) NormalizeWasmMemoryEffectsCollected(IREmit, LoadNodes, VecElemNodes, VecBcastNodes);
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
    const bool AllowSMC = (!Manager || Manager->IsX86GuestMode());
    bool NeedSMC = false;
    bool NeedDeadFlagALU = false;
    bool NeedLocalCtx = false;
    bool NeedAlg = false;
    bool HasSubForFlagSel = false;
    bool HasSelectOrCondOrSub = false;
    bool HasFormCtxAddr = false;
    if (IREmit != nullptr) {
      const IR::IRListView View = IREmit->ViewIR();
      if (!View.PostRA()) {
        for (auto [BlockNode, BlockHeader] : View.GetBlocks()) {
          (void)BlockHeader;
          for (auto [CodeNode, Op] : View.GetCode(BlockNode)) {
            switch (Op->Op) {
            case IR::OP_CONDJUMP:
              HasSelectOrCondOrSub = true;
              NeedLocalCtx = true;
              if (AllowSMC && !NeedSMC &&
                  View.GetOp<IR::IROp_CondJump>(CodeNode)->FromNZCV) {
                NeedSMC = true;
              }
              break;
            case IR::OP_STORECONTEXT:
            case IR::OP_LOADCONTEXT:
              NeedLocalCtx = true;
              break;
            case IR::OP_ADDWITHFLAGS:
            case IR::OP_ANDWITHFLAGS:
            case IR::OP_ADDNZCV:
            case IR::OP_TESTNZ:
            case IR::OP_TESTZ:
            case IR::OP_CARRYINVERT:
              NeedDeadFlagALU = true;
              break;
            case IR::OP_SUBWITHFLAGS:
            case IR::OP_SUBNZCV:
              NeedDeadFlagALU = true;
              HasSubForFlagSel = true;
              break;
            case IR::OP_SELECT:
              HasSelectOrCondOrSub = true;
              NeedAlg = true;
              break;
            case IR::OP_SUB:
              HasSelectOrCondOrSub = true;
              NeedAlg = true;
              break;
            case IR::OP_AND:
            case IR::OP_XOR:
              NeedLocalCtx = true;
              NeedAlg = true;
              break;
            case IR::OP_ADD:
            case IR::OP_OR:
            case IR::OP_MUL:
            case IR::OP_LSHL:
            case IR::OP_LSHR:
            case IR::OP_ASHR:
            case IR::OP_BFE:
            case IR::OP_SBFE:
            case IR::OP_NEG:
            case IR::OP_NOT:
            case IR::OP_ADDSHIFT:
            case IR::OP_SUBSHIFT:
            case IR::OP_LOADMEM:
            case IR::OP_LOADMEMTSO:
            case IR::OP_STOREMEM:
            case IR::OP_STOREMEMTSO:
            case IR::OP_VFADDSCALARINSERT:
            case IR::OP_VFSUBSCALARINSERT:
            case IR::OP_VFADD:
            case IR::OP_VFSUB:
            case IR::OP_CONSTANT:
            case IR::OP_ENTRYPOINTOFFSET:
            case IR::OP_LOADNZCV:
              NeedAlg = true;
              break;
            case IR::OP_FORMCONTEXTADDRESS:
              HasFormCtxAddr = true;
              break;
            default:
              break;
            }
          }
        }
      } else {
        // Post-RA guard preserves existing behavior.
        NeedDeadFlagALU = true;
        NeedLocalCtx = true;
        NeedAlg = true;
        HasSubForFlagSel = true;
        HasSelectOrCondOrSub = true;
      }
    }
    // NormalizeWasmFlagSelects handles both (SubNZCV/SubWithFlags + NZCVSelect)
    // and (OP_SELECT / OP_CONDJUMP / OP_SUB); DeadFlagALU can also downgrade
    // OP_SUBWITHFLAGS to OP_SUB, so include HasSubForFlagSel.
    const bool NeedFlagSelects = HasSelectOrCondOrSub || HasSubForFlagSel;
    const bool NeedCtxAcc = HasFormCtxAddr;
    auto* Prof = ActiveCompilePhaseProfile();
    if (!Prof) {
      if (NeedSMC) {
        NormalizeWasmSMCBranches(IREmit);
      }
      if (NeedLocalCtx) {
        NormalizeWasmLocalContextForwarding(IREmit);
      }
      if (NeedDeadFlagALU) {
        NormalizeWasmDeadFlagALU(IREmit);
      }
      if (NeedAlg) {
        NormalizeWasmAlgebraic(IREmit);
      }
      if (NeedFlagSelects) {
        NormalizeWasmFlagSelects(IREmit);
      }
      if (NeedCtxAcc) {
        NormalizeWasmContextAccesses(IREmit);
      }
      return;
    }
    uint64_t T0 = PhaseProfileNowNs();
    if (NeedSMC) {
      NormalizeWasmSMCBranches(IREmit);
    }
    uint64_t T1 = PhaseProfileNowNs();
    if (NeedLocalCtx) {
      NormalizeWasmLocalContextForwarding(IREmit);
    }
    uint64_t T2 = PhaseProfileNowNs();
    if (NeedDeadFlagALU) {
      NormalizeWasmDeadFlagALU(IREmit);
    }
    uint64_t T3 = PhaseProfileNowNs();
    if (NeedAlg) {
      NormalizeWasmAlgebraic(IREmit);
    }
    uint64_t T4 = PhaseProfileNowNs();
    if (NeedFlagSelects) {
      NormalizeWasmFlagSelects(IREmit);
    }
    uint64_t T5 = PhaseProfileNowNs();
    if (NeedCtxAcc) {
      NormalizeWasmContextAccesses(IREmit);
    }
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
