// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/vector.h>
#include <cstddef>

namespace FEXCore::CPU::Wasm64 {
namespace {
constexpr size_t kNormVecCapLimit = 65536U;

void TrimNormVec(fextl::vector<IR::Ref>& V) {
  if (V.capacity() > kNormVecCapLimit) {
    fextl::vector<IR::Ref>().swap(V);
  } else {
    V.clear();
  }
}

void NormalizeWasmIR(IR::IREmitter* IREmit) {
  if (IREmit == nullptr) {
    return;
  }
  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  // Single fused scan replacing 4 separate full-IR GetBlocks/GetCode walks
  // (FCW stores, VExtractToGPR, VSRSHR, LoadMem/VecElem/VecBroadcast).
  // Preserves the exact original rewrite order and skips empty sub-passes.
  thread_local fextl::vector<IR::Ref> FCWStores;
  thread_local fextl::vector<IR::Ref> ExtractNodes;
  thread_local fextl::vector<IR::Ref> ShiftRightNodes;
  thread_local fextl::vector<IR::Ref> LoadNodes;
  thread_local fextl::vector<IR::Ref> VecElemNodes;
  thread_local fextl::vector<IR::Ref> VecBcastNodes;
  TrimNormVec(FCWStores);
  TrimNormVec(ExtractNodes);
  TrimNormVec(ShiftRightNodes);
  TrimNormVec(LoadNodes);
  TrimNormVec(VecElemNodes);
  TrimNormVec(VecBcastNodes);

  bool SawFormCtx = false;
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : CurrentIR.GetCode(BlockNode)) {
      switch (Op->Op) {
      case IR::OP_STORECONTEXT: {
        if (Op->Size == IR::OpSize::i16Bit) {
          const auto* Store = CurrentIR.GetOp<IR::IROp_StoreContext>(CodeNode);
          if (Store->Class == IR::RegClass::GPR &&
              Store->Offset == offsetof(FEXCore::Core::CPUState, FCW)) {
            FCWStores.push_back(CodeNode);
          }
        }
        break;
      }
      case IR::OP_VEXTRACTTOGPR: ExtractNodes.push_back(CodeNode); break;
      case IR::OP_VSRSHR: ShiftRightNodes.push_back(CodeNode); break;
      case IR::OP_LOADMEM:
      case IR::OP_LOADMEMTSO: LoadNodes.push_back(CodeNode); break;
      case IR::OP_VLOADVECTORELEMENT: VecElemNodes.push_back(CodeNode); break;
      case IR::OP_VBROADCASTFROMMEM: VecBcastNodes.push_back(CodeNode); break;
      case IR::OP_FORMCONTEXTADDRESS: SawFormCtx = true; break;
      default: break;
      }
    }
  }

  if (!FCWStores.empty()) {
    NormalizeWasmX87ControlWordsFromSpan(IREmit, FCWStores.data(), FCWStores.size());
  }
  if (!ExtractNodes.empty()) {
    NormalizeWasmVectorExtractsFromSpan(IREmit, ExtractNodes.data(), ExtractNodes.size());
  }
  if (!ShiftRightNodes.empty()) {
    NormalizeWasmVectorSignControlFromSpan(IREmit, ShiftRightNodes.data(), ShiftRightNodes.size());
  }
  if (!LoadNodes.empty() || !VecElemNodes.empty() || !VecBcastNodes.empty()) {
    NormalizeWasmMemoryEffectsFromSpans(IREmit,
                                        LoadNodes.data(), LoadNodes.size(),
                                        VecElemNodes.data(), VecElemNodes.size(),
                                        VecBcastNodes.data(), VecBcastNodes.size(),
                                        SawFormCtx);
  }
}

void NormalizeWasmNonX86IR(IR::IREmitter* IREmit) {
  if (IREmit == nullptr) {
    return;
  }
  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  thread_local fextl::vector<IR::Ref> ExtractNodes;
  thread_local fextl::vector<IR::Ref> ShiftRightNodes;
  thread_local fextl::vector<IR::Ref> LoadNodes;
  thread_local fextl::vector<IR::Ref> VecElemNodes;
  thread_local fextl::vector<IR::Ref> VecBcastNodes;
  TrimNormVec(ExtractNodes);
  TrimNormVec(ShiftRightNodes);
  TrimNormVec(LoadNodes);
  TrimNormVec(VecElemNodes);
  TrimNormVec(VecBcastNodes);

  bool SawFormCtx = false;
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : CurrentIR.GetCode(BlockNode)) {
      switch (Op->Op) {
      case IR::OP_VEXTRACTTOGPR: ExtractNodes.push_back(CodeNode); break;
      case IR::OP_VSRSHR: ShiftRightNodes.push_back(CodeNode); break;
      case IR::OP_LOADMEM:
      case IR::OP_LOADMEMTSO: LoadNodes.push_back(CodeNode); break;
      case IR::OP_VLOADVECTORELEMENT: VecElemNodes.push_back(CodeNode); break;
      case IR::OP_VBROADCASTFROMMEM: VecBcastNodes.push_back(CodeNode); break;
      case IR::OP_FORMCONTEXTADDRESS: SawFormCtx = true; break;
      default: break;
      }
    }
  }

  if (!ExtractNodes.empty()) {
    NormalizeWasmVectorExtractsFromSpan(IREmit, ExtractNodes.data(), ExtractNodes.size());
  }
  if (!ShiftRightNodes.empty()) {
    NormalizeWasmVectorSignControlFromSpan(IREmit, ShiftRightNodes.data(), ShiftRightNodes.size());
  }
  if (!LoadNodes.empty() || !VecElemNodes.empty() || !VecBcastNodes.empty()) {
    NormalizeWasmMemoryEffectsFromSpans(IREmit,
                                        LoadNodes.data(), LoadNodes.size(),
                                        VecElemNodes.data(), VecElemNodes.size(),
                                        VecBcastNodes.data(), VecBcastNodes.size(),
                                        SawFormCtx);
  }
}

class ContextAccessNormalization final : public IR::Pass {
public:
  void Run(IR::IREmitter *IREmit) override {
    if (!Manager || Manager->IsX86GuestMode()) {
      NormalizeWasmSMCBranches(IREmit);
    }
    const uint32_t CtxHints = NormalizeWasmLocalContextForwardingWithHints(IREmit);
    if (CtxHints & kCtxHintDeadFlagOp) {
      NormalizeWasmDeadFlagALU(IREmit);
    }
    NormalizeWasmAlgebraic(IREmit);
    if (CtxHints & (kCtxHintNZCVSelect | kCtxHintFoldCand)) {
      NormalizeWasmFlagSelectsWithHints(IREmit, CtxHints);
    }
    if (CtxHints & kCtxHintFormCtx) {
      NormalizeWasmContextAccesses(IREmit);
    }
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
