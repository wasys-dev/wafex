// SPDX-License-Identifier: MIT
#include "ReadSpanCoalesce.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <vector>

namespace FEXCore::IR {
struct PhysicalRegister {
  uint32_t Raw {0};
  PhysicalRegister() = delete;
  constexpr explicit PhysicalRegister(uint32_t R) noexcept : Raw(R) {}
  static constexpr PhysicalRegister Invalid() noexcept { return PhysicalRegister(0); }
};
} // namespace FEXCore::IR
using namespace FEXCore::CPU::Wasm64;

struct MockFn {
  int Depth {0}, ControlDepth {0}, CallsRead {0}, CallsWrite {0};
  std::vector<int> Stack;
  void Push(int n = 1) { Depth += n; }
  void Pop(int n = 1) { Depth -= n; assert(Depth >= 0); }
  uint32_t Block() { Stack.push_back(Depth); ++ControlDepth; return static_cast<uint32_t>(ControlDepth); }
  void End() { assert(Depth == Stack.back()); Stack.pop_back(); --ControlDepth; }
  int CurrentControlDepth() const { return ControlDepth; }
  void LocalGet(uint32_t) { Push(); }
  void LocalSet(uint32_t) { Pop(); }
  void LocalTee(uint32_t) { Pop(); Push(); }
  void I64Const(int64_t) { Push(); }
  void I64Eqz() { Pop(); Push(); }
  void I64Ne() { Pop(2); Push(); }
  void I64GtU() { Pop(2); Push(); }
  void I64LtU() { Pop(2); Push(); }
  void I64ShrU() { Pop(2); Push(); }
  void I64Xor() { Pop(2); Push(); }
  void I64And() { Pop(2); Push(); }
  void I64Add() { Pop(2); Push(); }
  void I64Sub() { Pop(2); Push(); }
  void I64Load(uint32_t) { Pop(); Push(); }
  bool BrIfUnlikely(int) { Pop(); return true; }
  bool Br(int) { return true; }
};

struct MockCtx {
  MockFn Fn;
  bool VerifiedSpanValid {true};
  uint32_t VerifiedSpanDeltaLocal {99};
  int InvalidateCalls {0};
  void InvalidateVerifiedSpansForDelta(uint32_t D) noexcept {
    ++InvalidateCalls;
    if (VerifiedSpanValid && VerifiedSpanDeltaLocal == D) VerifiedSpanValid = false;
  }
};

struct MockStream {
  FEXCore::IR::PhysicalRegister Base {FEXCore::IR::PhysicalRegister::Invalid()};
  int32_t Low {0}, High {0};
  bool HasRead {false}, HasWrite {false};
};

enum class Outcome { ReadFallback, WriteFallback, InlineRead };
static Outcome RunBranch(MockCtx& Ctx, const MockStream& S, uint32_t AddrL, uint32_t DestL,
                         std::optional<uint32_t> SlowDepth, bool OnStack) {
  (void)DestL; (void)SlowDepth;
  if (OnStack) Ctx.Fn.Push();
#if defined(WAFEX_ENABLE_READ_SPAN_COALESCE) && WAFEX_ENABLE_READ_SPAN_COALESCE
  if (!S.HasWrite && S.HasRead && S.High > S.Low && static_cast<uint32_t>(S.High - S.Low) <= FEXCore::CPU::WasmMemoryPageSize) {
    if (OnStack) Ctx.Fn.LocalSet(AddrL);
    Ctx.InvalidateVerifiedSpansForDelta(DestL);
    EmitInlineSeqReadSpanProbe(Ctx.Fn, AddrL, static_cast<uint32_t>(S.High - S.Low), DestL, 21, 22);
    if (SlowDepth.has_value()) {
      Ctx.Fn.LocalGet(DestL); Ctx.Fn.I64Eqz();
      (void)Ctx.Fn.BrIfUnlikely(Ctx.Fn.CurrentControlDepth() - static_cast<int>(*SlowDepth));
    }
    return Outcome::InlineRead;
  }
#endif
  if (OnStack) Ctx.Fn.LocalSet(AddrL);
  if (S.HasWrite) { ++Ctx.Fn.CallsWrite; return Outcome::WriteFallback; }
  ++Ctx.Fn.CallsRead; return Outcome::ReadFallback;
}

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL W379_W381 line %d: %s\n", __LINE__, #c); return 1; } ++checks; } while (0)
int main() {
  int checks = 0;
  constexpr uint32_t RDX = 2, RSP = 4, R13 = 13, ADDR_L = 10, DEST_L = 99;
#if defined(WAFEX_ENABLE_READ_SPAN_COALESCE) && WAFEX_ENABLE_READ_SPAN_COALESCE
  const uint64_t Tag = (1ULL << 32) | 1ULL;
  const SeqReadOp adler[] = {
    {SeqReadOpKind::BaseRead, RDX, 0, 1, 0}, {SeqReadOpKind::BaseRead, RDX, 1, 1, 0},
    {SeqReadOpKind::BaseAddImm, RDX, 0, 0, 16}, {SeqReadOpKind::BaseRead, RDX, -14, 1, 0},
    {SeqReadOpKind::RspSpill, RSP, -0x38, 8, 0}, {SeqReadOpKind::BaseRead, RDX, -1, 1, 0},
  };
  auto pa = PlanSeqReadSpan(RDX, RSP, adler, 6);
  CHECK(pa.Valid && pa.SpanBytes() == 16 && pa.HasRspSpills && !pa.StoppedAtHazard);
  const SeqReadOp crc[] = {
    {SeqReadOpKind::BaseRead, RDX, 0, 1, 0}, {SeqReadOpKind::BaseAddImm, RDX, 0, 0, 8},
    {SeqReadOpKind::OtherRead, R13, 0, 4, 0}, {SeqReadOpKind::BaseRead, RDX, -7, 1, 0},
    {SeqReadOpKind::BaseRead, RDX, -1, 1, 0},
  };
  auto pc = PlanSeqReadSpan(RDX, RSP, crc, 5);
  CHECK(pc.Valid && pc.SpanBytes() == 8 && pc.HasInterleavedReads);
  const SeqReadOp hz[] = {{SeqReadOpKind::BaseRead, RDX, 0, 1, 0}, {SeqReadOpKind::AliasOrHazard, 99, 0, 8, 0}};
  CHECK(!PlanSeqReadSpan(RDX, RSP, hz, 2).Valid);
  const uint64_t pg = 0x10000ULL, ro = (1ULL << 32) | 1ULL, wo = (1ULL << 32) | 2ULL, rw = (1ULL << 32) | 3ULL;
  CHECK(CheckReadOnlyPageCacheEntry(pg + 0x100, 16, pg, ro, Tag, true));
  CHECK(CheckReadOnlyPageCacheEntry(pg + 0x100, 16, pg, rw, Tag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(pg + 0x100, 16, pg, wo, Tag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(pg + 4089, 8, pg, rw, Tag, true));
  CHECK(ExactReadSpanFallbackFaultOffset(pg + 4093, 8, pg, ro, pg + 0x1000, wo, Tag) == 3);
  CHECK(ExactReadSpanFallbackFaultOffset(pg + 4093, 8, pg, wo, pg + 0x1000, ro, Tag) == 0);
  CHECK(!CheckReadOnlyPageCacheEntry(0x100, 16, 0, ro, Tag, true));
  CHECK(!CheckReadOnlyPageCacheEntry(UINT64_C(0xfffffffffffff800), 4096, UINT64_C(0xfffffffffffff800), ro, Tag, true));
  CHECK(ExactReadSpanFallbackFaultOffset(std::numeric_limits<uint64_t>::max() - 1, 4,
                                           std::numeric_limits<uint64_t>::max() & ~FEXCore::CPU::WasmMemoryPageMask, ro, 0, ro, Tag) == 2);
  const SeqReadOp ovf[] = {
    {SeqReadOpKind::BaseRead, RDX, std::numeric_limits<int32_t>::max() - 8, 8, 0},
    {SeqReadOpKind::BaseAddImm, RDX, 0, 0, 16},
    {SeqReadOpKind::BaseRead, RDX, std::numeric_limits<int32_t>::max() - 8, 16, 0},
  };
  CHECK(!PlanSeqReadSpan(RDX, RSP, ovf, 3).Valid);
  MockCtx ctx;
  CHECK(RunBranch(ctx, {FEXCore::IR::PhysicalRegister(RDX), 0, 16, true, false}, ADDR_L, DEST_L, 0u, true) == Outcome::InlineRead);
  CHECK(ctx.InvalidateCalls == 1 && !ctx.VerifiedSpanValid && ctx.Fn.Depth == 0 && ctx.Fn.ControlDepth == 0);
  CHECK(RunBranch(ctx, {FEXCore::IR::PhysicalRegister(RSP), -48, -24, true, true}, ADDR_L, DEST_L, 0u, true) == Outcome::WriteFallback);
  CHECK(ctx.Fn.CallsWrite == 1 && ctx.Fn.Depth == 0);
  std::printf("Z2_W379_W381_ON_PORTABLE_PASS checks=%d\n", checks);
#else
  (void)RDX; (void)RSP; (void)R13;
  MockCtx ctx;
  CHECK(RunBranch(ctx, {FEXCore::IR::PhysicalRegister(RDX), 0, 16, true, false}, ADDR_L, DEST_L, 0u, true) == Outcome::ReadFallback);
  CHECK(ctx.Fn.CallsRead == 1 && ctx.InvalidateCalls == 0 && ctx.VerifiedSpanValid && ctx.Fn.Depth == 0);
  CHECK(RunBranch(ctx, {FEXCore::IR::PhysicalRegister(RSP), -48, -24, true, true}, ADDR_L, DEST_L, 0u, true) == Outcome::WriteFallback);
  CHECK(ctx.Fn.CallsWrite == 1 && ctx.Fn.Depth == 0);
  std::printf("Z2_W379_W381_OFF_PORTABLE_PASS checks=%d\n", checks);
#endif
  return 0;
}
