// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/vector.h>
#include <cstddef>
#include <cstdio>
#include <ctime>

extern "C" {
extern uint64_t z3p_norm, z3p_p[8], z3p_p_n[8];
extern uint64_t z3p_reset, z3p_decode, z3p_opdisp, z3p_passmgr, z3p_genir;
extern uint64_t z3p_calls, z3p_blocks, z3p_insts, z3p_ops;
}
namespace Z3W509Prof {
inline uint64_t NowNs() noexcept {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}
uint64_t t_total = 0, n_snap = 0;
uint64_t t_nscan = 0, t_nfcw = 0, t_nvext = 0, t_nshr = 0, t_nmem = 0;
uint64_t t_csmc = 0, t_clcf = 0, t_cdfa = 0, t_calg = 0, t_cflg = 0, t_cctx = 0;
void Dump(const char* tag) {
  std::fprintf(stderr,
    "Z3_W509_PROF tag=%s snap=%llu gen_calls=%llu blocks=%llu insts=%llu total_ms=%.1f | "
    "gen_ms=%.1f reset_ms=%.1f decode_ms=%.1f opdisp_ms=%.1f passmgr_ms=%.1f | "
    "norm_ms=%.1f x87_ms=%.1f(%llu) dfe_ms=%.1f(%llu) ctx_ms=%.1f(%llu) ra_ms=%.1f(%llu) | "
    "norm_sub(scan=%.1f fcw=%.1f vext=%.1f vsrshr=%.1f mem=%.1f) | "
    "ctx_sub(smc=%.1f lcf=%.1f dfa=%.1f alg=%.1f flg=%.1f ctx=%.1f)\n",
    tag, (unsigned long long)n_snap, (unsigned long long)z3p_calls,
    (unsigned long long)z3p_blocks, (unsigned long long)z3p_insts, t_total / 1e6,
    z3p_genir / 1e6, z3p_reset / 1e6, z3p_decode / 1e6, z3p_opdisp / 1e6, z3p_passmgr / 1e6,
    z3p_norm / 1e6,
    z3p_p[0] / 1e6, (unsigned long long)z3p_p_n[0],
    z3p_p[1] / 1e6, (unsigned long long)z3p_p_n[1],
    z3p_p[2] / 1e6, (unsigned long long)z3p_p_n[2],
    z3p_p[3] / 1e6, (unsigned long long)z3p_p_n[3],
    t_nscan / 1e6, t_nfcw / 1e6, t_nvext / 1e6, t_nshr / 1e6, t_nmem / 1e6,
    t_csmc / 1e6, t_clcf / 1e6, t_cdfa / 1e6, t_calg / 1e6, t_cflg / 1e6, t_cctx / 1e6);
}
} // namespace Z3W509Prof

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

  const uint64_t _zs0 = Z3W509Prof::NowNs();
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
      default: break;
      }
    }
  }
  Z3W509Prof::t_nscan += (Z3W509Prof::NowNs() - _zs0);

  if (!FCWStores.empty()) {
    const uint64_t _t = Z3W509Prof::NowNs();
    NormalizeWasmX87ControlWordsFromSpan(IREmit, FCWStores.data(), FCWStores.size());
    Z3W509Prof::t_nfcw += (Z3W509Prof::NowNs() - _t);
  }
  if (!ExtractNodes.empty()) {
    const uint64_t _t = Z3W509Prof::NowNs();
    NormalizeWasmVectorExtractsFromSpan(IREmit, ExtractNodes.data(), ExtractNodes.size());
    Z3W509Prof::t_nvext += (Z3W509Prof::NowNs() - _t);
  }
  if (!ShiftRightNodes.empty()) {
    const uint64_t _t = Z3W509Prof::NowNs();
    NormalizeWasmVectorSignControlFromSpan(IREmit, ShiftRightNodes.data(), ShiftRightNodes.size());
    Z3W509Prof::t_nshr += (Z3W509Prof::NowNs() - _t);
  }
  if (!LoadNodes.empty() || !VecElemNodes.empty() || !VecBcastNodes.empty()) {
    const uint64_t _t = Z3W509Prof::NowNs();
    NormalizeWasmMemoryEffectsFromSpans(IREmit,
                                        LoadNodes.data(), LoadNodes.size(),
                                        VecElemNodes.data(), VecElemNodes.size(),
                                        VecBcastNodes.data(), VecBcastNodes.size());
    Z3W509Prof::t_nmem += (Z3W509Prof::NowNs() - _t);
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
                                        VecBcastNodes.data(), VecBcastNodes.size());
  }
}

class ContextAccessNormalization final : public IR::Pass {
public:
  void Run(IR::IREmitter *IREmit) override {
    if (!Manager || Manager->IsX86GuestMode()) {
      const uint64_t _t = Z3W509Prof::NowNs();
      NormalizeWasmSMCBranches(IREmit);
      Z3W509Prof::t_csmc += (Z3W509Prof::NowNs() - _t);
    }
    const uint64_t _tl = Z3W509Prof::NowNs();
    const uint32_t CtxHints = NormalizeWasmLocalContextForwardingWithHints(IREmit);
    Z3W509Prof::t_clcf += (Z3W509Prof::NowNs() - _tl);
    if (CtxHints & kCtxHintDeadFlagOp) {
      const uint64_t _t = Z3W509Prof::NowNs();
      NormalizeWasmDeadFlagALU(IREmit);
      Z3W509Prof::t_cdfa += (Z3W509Prof::NowNs() - _t);
    }
    const uint64_t _ta = Z3W509Prof::NowNs();
    NormalizeWasmAlgebraic(IREmit);
    Z3W509Prof::t_calg += (Z3W509Prof::NowNs() - _ta);
    if (CtxHints & (kCtxHintNZCVSelect | kCtxHintFoldCand)) {
      const uint64_t _t = Z3W509Prof::NowNs();
      NormalizeWasmFlagSelectsWithHints(IREmit, CtxHints);
      Z3W509Prof::t_cflg += (Z3W509Prof::NowNs() - _t);
    }
    if (CtxHints & kCtxHintFormCtx) {
      const uint64_t _t = Z3W509Prof::NowNs();
      NormalizeWasmContextAccesses(IREmit);
      Z3W509Prof::t_cctx += (Z3W509Prof::NowNs() - _t);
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
