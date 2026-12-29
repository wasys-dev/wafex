// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/Passes/RegisterAllocationPass.h"
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/fextl/memory.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>

namespace Z3Prof {
inline uint64_t NowNs() noexcept {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}
uint64_t n_calls = 0, n_norm_runs = 0, n_ctx_runs = 0;
uint64_t n_ir_blocks = 0, n_ir_ops = 0;
uint64_t n_fcw = 0, n_vext = 0, n_vsrshr = 0, n_loadmem = 0, n_formctx = 0;
uint64_t t_total = 0, t_map = 0, t_dec = 0, t_gen_ir = 0, t_snap_lim = 0, t_compile_ir = 0, t_prof_scan = 0;
uint64_t t_p_x87 = 0, t_p_vec = 0, t_p_mem = 0;
uint64_t t_p_smc = 0, t_p_lcf = 0, t_p_dfa = 0, t_p_alg = 0, t_p_flg = 0, t_p_ctx = 0;
void Dump(const char* tag) {
  const double norm_ms = (t_p_x87 + t_p_vec + t_p_mem) / 1e6;
  const double ctx_ms = (t_p_smc + t_p_lcf + t_p_dfa + t_p_alg + t_p_flg + t_p_ctx) / 1e6;
  const double scan_ms = t_prof_scan / 1e6;
  const double gen_ms = (t_gen_ir / 1e6) - scan_ms;
  const double fex_ms = gen_ms - norm_ms - ctx_ms;
  std::fprintf(stderr,
    "Z3_GENIR_PROF tag=%s calls=%llu norm_runs=%llu ctx_runs=%llu blocks=%llu ops=%llu "
    "hits(fcw=%llu vext=%llu vsrshr=%llu loadmem=%llu formctx=%llu) | "
    "total_ms=%.1f map_ms=%.1f dec_ms=%.1f gen_ir_ms=%.1f fex_core_ms=%.1f "
    "wafex_norm_ms=%.1f wafex_ctx_ms=%.1f snap_lim_ms=%.1f compile_ir_ms=%.1f prof_scan_ms=%.1f | "
    "norm(x87=%.1f vec=%.1f mem=%.1f) | "
    "ctx(smc=%.1f lcf=%.1f dfa=%.1f alg=%.1f flg=%.1f ctx=%.1f)\n",
    tag, (unsigned long long)n_calls, (unsigned long long)n_norm_runs, (unsigned long long)n_ctx_runs,
    (unsigned long long)n_ir_blocks, (unsigned long long)n_ir_ops,
    (unsigned long long)n_fcw, (unsigned long long)n_vext, (unsigned long long)n_vsrshr,
    (unsigned long long)n_loadmem, (unsigned long long)n_formctx,
    t_total / 1e6, t_map / 1e6, t_dec / 1e6, gen_ms, fex_ms,
    norm_ms, ctx_ms, t_snap_lim / 1e6, t_compile_ir / 1e6, scan_ms,
    t_p_x87 / 1e6, t_p_vec / 1e6, t_p_mem / 1e6,
    t_p_smc / 1e6, t_p_lcf / 1e6, t_p_dfa / 1e6, t_p_alg / 1e6, t_p_flg / 1e6, t_p_ctx / 1e6);
}
} // namespace Z3Prof

namespace FEXCore::CPU::Wasm64 {
namespace {
void NormalizeWasmIR(IR::IREmitter* IREmit) {
  ++Z3Prof::n_norm_runs;
  const uint64_t ts0 = Z3Prof::NowNs();
  if (IREmit) {
    auto V = IREmit->ViewIR();
    if (!V.PostRA()) {
      for (auto [BN, BH] : V.GetBlocks()) {
        (void)BH;
        ++Z3Prof::n_ir_blocks;
        for (auto [CN, Op] : V.GetCode(BN)) {
          (void)CN;
          ++Z3Prof::n_ir_ops;
          switch (Op->Op) {
          case IR::OP_STORECONTEXT: {
            const auto* S = V.GetOp<IR::IROp_StoreContext>(CN);
            if (Op->Size == IR::OpSize::i16Bit && S->Class == IR::RegClass::GPR &&
                S->Offset == offsetof(FEXCore::Core::CPUState, FCW)) ++Z3Prof::n_fcw;
            break;
          }
          case IR::OP_VEXTRACTTOGPR: ++Z3Prof::n_vext; break;
          case IR::OP_VSRSHR: ++Z3Prof::n_vsrshr; break;
          case IR::OP_LOADMEM:
          case IR::OP_LOADMEMTSO:
          case IR::OP_VLOADVECTORELEMENT:
          case IR::OP_VBROADCASTFROMMEM: ++Z3Prof::n_loadmem; break;
          case IR::OP_FORMCONTEXTADDRESS: ++Z3Prof::n_formctx; break;
          default: break;
          }
        }
      }
    }
  }
  const uint64_t t0 = Z3Prof::NowNs();
  Z3Prof::t_prof_scan += (t0 - ts0);
  NormalizeWasmX87ControlWords(IREmit);
  uint64_t t1 = Z3Prof::NowNs();
  NormalizeWasmVectors(IREmit);
  uint64_t t2 = Z3Prof::NowNs();
  NormalizeWasmMemoryEffects(IREmit);
  uint64_t t3 = Z3Prof::NowNs();
  Z3Prof::t_p_x87 += (t1 - t0);
  Z3Prof::t_p_vec += (t2 - t1);
  Z3Prof::t_p_mem += (t3 - t2);
}

void NormalizeWasmNonX86IR(IR::IREmitter* IREmit) {
  NormalizeWasmVectors(IREmit);
  NormalizeWasmMemoryEffects(IREmit);
}

class ContextAccessNormalization final : public IR::Pass {
public:
  void Run(IR::IREmitter *IREmit) override {
    ++Z3Prof::n_ctx_runs;
    uint64_t t0 = Z3Prof::NowNs();
    if (!Manager || Manager->IsX86GuestMode()) {
      NormalizeWasmSMCBranches(IREmit);
    }
    uint64_t t1 = Z3Prof::NowNs();
    NormalizeWasmLocalContextForwarding(IREmit);
    uint64_t t2 = Z3Prof::NowNs();
    NormalizeWasmDeadFlagALU(IREmit);
    uint64_t t3 = Z3Prof::NowNs();
    NormalizeWasmAlgebraic(IREmit);
    uint64_t t4 = Z3Prof::NowNs();
    NormalizeWasmFlagSelects(IREmit);
    uint64_t t5 = Z3Prof::NowNs();
    NormalizeWasmContextAccesses(IREmit);
    uint64_t t6 = Z3Prof::NowNs();
    Z3Prof::t_p_smc += (t1 - t0);
    Z3Prof::t_p_lcf += (t2 - t1);
    Z3Prof::t_p_dfa += (t3 - t2);
    Z3Prof::t_p_alg += (t4 - t3);
    Z3Prof::t_p_flg += (t5 - t4);
    Z3Prof::t_p_ctx += (t6 - t5);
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
