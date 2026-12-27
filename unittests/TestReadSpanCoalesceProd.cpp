// SPDX-License-Identifier: MIT
// Opt-in production harness linked directly against WafexGuestIR
// (real Source/Interface/Core/JIT/MemoryOps.cpp + ReadSpanCoalesce.h).
// Build twice via scripts/test-optin-read-span-coalesce.sh:
//   -DWAFEX_ENABLE_READ_SPAN_COALESCE=0 (default OFF)
//   -DWAFEX_ENABLE_READ_SPAN_COALESCE=1 (opt-in ON)

#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Core/JIT/ReadSpanCoalesce.h"

#include <FEXCore/Core/X86Enums.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>

namespace {

#define CHECK(cond)                                                                      \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      std::fprintf(stderr, "FAIL TestReadSpanCoalesceProd:%d: %s\n", __LINE__, #cond);   \
      return 1;                                                                          \
    }                                                                                    \
    ++Checks;                                                                            \
  } while (0)

#if defined(WAFEX_ENABLE_READ_SPAN_COALESCE) && WAFEX_ENABLE_READ_SPAN_COALESCE
constexpr bool kReadSpanEnabled = true;
#else
constexpr bool kReadSpanEnabled = false;
#endif

fextl::vector<CodeEmitter::ValType> MakeProdLocals() {
  using CodeEmitter::ValType;
  using namespace FEXCore::CPU::Wasm64;
  fextl::vector<ValType> Locals(WasmDeferredCondBoolLocal + 1 - WasmGPRLocalBase, ValType::I64);
  std::fill(Locals.begin() + (WasmFPRLocalBase - WasmGPRLocalBase),
            Locals.begin() + (WasmMemFastAddrLocal - WasmGPRLocalBase), ValType::V128);
  Locals[WasmMemFastVecLocal - WasmGPRLocalBase] = ValType::V128;
  Locals[WasmNZCVLocal - WasmGPRLocalBase] = ValType::I32;
  Locals[WasmMemFastPtr32Local - WasmGPRLocalBase] = ValType::I32;
  Locals[WasmDeferredCondBoolLocal - WasmGPRLocalBase] = ValType::I32;
  std::fill(Locals.begin() + (WasmExtVecLocalBase - WasmGPRLocalBase),
            Locals.begin() + (WasmExtVecLocalBase + GuestExtVecCount - WasmGPRLocalBase), ValType::V128);
  return Locals;
}

struct ProbeResult {
  size_t BodyBytes {0};
  bool HasProbeReadCall {false};
  bool HasProbeWriteCall {false};
  bool VerifiedSpanStillValid {false};
};

ProbeResult RunEmit64BitSpanProbe(bool HasRead, bool HasWrite, int32_t Low, int32_t High) {
  using namespace FEXCore::CPU::Wasm64;
  const fextl::vector<CodeEmitter::ValType> Params {CodeEmitter::ValType::I64};
  CodeEmitter::FunctionEmitter Fn(Params, MakeProdLocals());
  FEXCore::IR::IRListView EmptyIR(nullptr, nullptr, 0, 0);
  BlockIndexMap Blocks;
  WasmFastMemTracker FastMem;

  LoweringContext Ctx {Fn, EmptyIR, 0x400000ULL, std::nullopt, Blocks};
  Ctx.FastMem = &FastMem;
  Ctx.HasHoistedPageCache = true;
  Ctx.VerifiedSpanValid = true;
  Ctx.VerifiedSpanHasWrite = true;
  Ctx.VerifiedSpanDeltaLocal = WasmMemFastPtrLocal;

  Planned64BitSpan Plan {};
  Plan.Stream0.BaseLocal = WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RDX;
  Plan.Stream0.Low = Low;
  Plan.Stream0.High = High;
  Plan.Stream0.Count = 4;
  Plan.Stream0.HasRead = HasRead;
  Plan.Stream0.HasWrite = HasWrite;

  Fn.Block();
  const uint32_t SlowDepth = Fn.CurrentControlDepth();
  Emit64BitSpanProbe(Ctx, Plan, SlowDepth);
  Fn.End();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();

  const size_t ReadIdx = static_cast<size_t>(WasmFastMemKind::ProbeReadSpan);
  const size_t WriteIdx = static_cast<size_t>(WasmFastMemKind::ProbeWriteSpan);
  return ProbeResult {
    Body.Size,
    FastMem.Slots[ReadIdx] >= 0,
    FastMem.Slots[WriteIdx] >= 0,
    Ctx.VerifiedSpanValid,
  };
}

} // namespace

int main() {
  using namespace FEXCore::CPU::Wasm64;
  int Checks = 0;

  // 1. Real production MemoryOps.cpp Emit64BitSpanProbe() on sequential read-only span [rdx+0..16).
  const ProbeResult ReadRes = RunEmit64BitSpanProbe(/*HasRead=*/true, /*HasWrite=*/false, 0, 16);
  CHECK(ReadRes.BodyBytes > 0);
  if (kReadSpanEnabled) {
    CHECK(!ReadRes.HasProbeReadCall);
    CHECK(!ReadRes.HasProbeWriteCall);
    CHECK(!ReadRes.VerifiedSpanStillValid);
  } else {
    CHECK(ReadRes.HasProbeReadCall);
    CHECK(!ReadRes.HasProbeWriteCall);
    CHECK(ReadRes.VerifiedSpanStillValid);
  }
  std::printf("READSPAN_PROD_PROBE mode=%s body_bytes=%zu probe_read_calls=%d invalidated=%d\n",
              kReadSpanEnabled ? "ON" : "OFF", ReadRes.BodyBytes,
              ReadRes.HasProbeReadCall ? 1 : 0, ReadRes.VerifiedSpanStillValid ? 0 : 1);

  // 2. Write-containing spans must stay strict (RW -> ProbeWriteSpan; pure store -> never ProbeReadSpan).
  const ProbeResult RwRes = RunEmit64BitSpanProbe(/*HasRead=*/true, /*HasWrite=*/true, 0, 16);
  CHECK(RwRes.BodyBytes > 0);
  CHECK(RwRes.HasProbeWriteCall);
  CHECK(!RwRes.HasProbeReadCall);

  const ProbeResult PureStoreRes = RunEmit64BitSpanProbe(/*HasRead=*/false, /*HasWrite=*/true, 0, 16);
  CHECK(PureStoreRes.BodyBytes > 0);
  CHECK(!PureStoreRes.HasProbeReadCall);

  // 3. Real production ReadSpanCoalesce.h permission, epoch, cross-page, and exact #PF fault checks.
  constexpr uint64_t Tag = (1ULL << 32) | 1ULL;
  constexpr uint64_t StaleTag = (2ULL << 32) | 1ULL;
  constexpr uint64_t Pg0 = 0x10000ULL;
  constexpr uint64_t Pg1 = 0x11000ULL;
  constexpr uint64_t Evicted = (1ULL << 32) | 0ULL;
  constexpr uint64_t ReadOnly = (1ULL << 32) | 1ULL;
  constexpr uint64_t WriteOnly = (1ULL << 32) | 2ULL;
  constexpr uint64_t ReadWrite = (1ULL << 32) | 3ULL;

  CHECK(CheckReadOnlyPageCacheEntry(Pg0 + 0x100, 16, Pg0, ReadOnly, Tag, true));
  CHECK(CheckReadOnlyPageCacheEntry(Pg0 + 0x100, 16, Pg0, ReadWrite, Tag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(Pg0 + 0x100, 16, Pg0, WriteOnly, Tag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(Pg0 + 0x100, 16, Pg0, Evicted, Tag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(Pg0 + 0x100, 16, Pg0, ReadOnly, StaleTag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(Pg0 + 0x100, 16, Pg0, ReadOnly, Tag, false));
  CHECK(!CheckReadOnlyPageCacheEntry(Pg0 + 4089, 8, Pg0, ReadWrite, Tag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(0x100, 16, 0, ReadOnly, Tag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(UINT64_C(0xfffffffffffff800), 4096, UINT64_C(0xfffffffffffff800), ReadOnly, Tag, true));

  // Cross-page fault offsets must pinpoint the exact faulting byte (#PF without silent read).
  CHECK(ExactReadSpanFallbackFaultOffset(Pg0 + 4093, 8, Pg0, ReadOnly, Pg1, WriteOnly, Tag) == 3);
  CHECK(ExactReadSpanFallbackFaultOffset(Pg0 + 4093, 8, Pg0, WriteOnly, Pg1, ReadOnly, Tag) == 0);
  CHECK(ExactReadSpanFallbackFaultOffset(Pg0 + 4093, 8, Pg0, ReadOnly, Pg1, ReadWrite, Tag) == 8);
  CHECK(ExactReadSpanFallbackFaultOffset(std::numeric_limits<uint64_t>::max() - 1, 4,
                                           std::numeric_limits<uint64_t>::max() & ~FEXCore::CPU::WasmMemoryPageMask,
                                           ReadOnly, 0, ReadOnly, Tag) == 2);
  // Planner must reject unknown stores/hazards and rsp self-coalescing while accepting read + rsp spill.
  constexpr uint32_t RDX = 2, RSP = 4;
  const SeqReadOp OverflowOps[] = {
    {SeqReadOpKind::BaseRead, RDX, std::numeric_limits<int32_t>::max() - 8, 8, 0},
    {SeqReadOpKind::BaseAddImm, RDX, 0, 0, 16},
    {SeqReadOpKind::BaseRead, RDX, std::numeric_limits<int32_t>::max() - 8, 16, 0},
  };
  CHECK(!PlanSeqReadSpan(RDX, RSP, OverflowOps, 3).Valid);
  const SeqReadOp AdlerOps[] = {
    {SeqReadOpKind::BaseRead, RDX, 0, 1, 0},
    {SeqReadOpKind::BaseRead, RDX, 1, 1, 0},
    {SeqReadOpKind::RspSpill, RSP, -0x38, 8, 0},
    {SeqReadOpKind::BaseRead, RDX, 2, 1, 0},
  };
  const SeqReadSpanPlan AdlerPlan = PlanSeqReadSpan(RDX, RSP, AdlerOps, 4, /*AllowBaseAdvance=*/false, /*AllowRspSpills=*/true);
  CHECK(AdlerPlan.Valid && AdlerPlan.SpanBytes() == 3 && AdlerPlan.HasRspSpills && !AdlerPlan.StoppedAtHazard);

  const SeqReadOp HazardOps[] = {
    {SeqReadOpKind::BaseRead, RDX, 0, 1, 0},
    {SeqReadOpKind::AliasOrHazard, 99, 0, 8, 0},
  };
  CHECK(!PlanSeqReadSpan(RDX, RSP, HazardOps, 2).Valid);
  CHECK(!PlanSeqReadSpan(RSP, RSP, AdlerOps, 4, false, true).Valid);

  std::printf("PASS [TestReadSpanCoalesceProd] mode=%s checks=%d\n",
              kReadSpanEnabled ? "ON" : "OFF", Checks);
  return 0;
}
