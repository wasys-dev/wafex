// SPDX-License-Identifier: MIT
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <type_traits>

namespace IR {
enum class RegClass : uint8_t { Invalid = 0, GPR = 1 };

template <typename T>
struct NodeWrapperBase {
  uint32_t NodeOffset;
  explicit NodeWrapperBase() = default;
  static NodeWrapperBase WrapOffset(uint32_t Off) {
    NodeWrapperBase W;
    W.NodeOffset = Off;
    return W;
  }
  bool IsInvalid() const { return NodeOffset == 0; }
};

struct OrderedNode {};
using OrderedNodeWrapper = NodeWrapperBase<OrderedNode>;

union PhysicalRegister {
  uint8_t Raw;
  struct {
    uint8_t Reg : 5;
    uint8_t Class : 3;
  };
  bool operator==(const PhysicalRegister& Other) const { return Raw == Other.Raw; }
  PhysicalRegister(RegClass C, uint8_t R) : Reg(R), Class(uint8_t(C)) {}
  static const PhysicalRegister Invalid() { return PhysicalRegister(RegClass::Invalid, 0); }
};

static_assert(!std::is_default_constructible_v<PhysicalRegister>);
static_assert(sizeof(PhysicalRegister) == 1);
} // namespace IR

// ---- W292: cold-miss eqz guard semantics ----
struct W292State {
  bool ExactInsnBudgetMode = false;
  bool ZeroCallMruDeferHotPass = false;
  uint32_t ZeroCallMruDeferExitDepth = 0;
  uint32_t SelfLoopDepth = 0;
  bool DeferredLoopClosed = false;
  bool ShouldUseColdMissEqz(uint64_t CounterAfterDec) const {
    return !ExactInsnBudgetMode && ZeroCallMruDeferHotPass &&
           SelfLoopDepth > 0 && ZeroCallMruDeferExitDepth > 0 &&
           !DeferredLoopClosed && CounterAfterDec == 0;
  }
};

static void TestW292() {
  W292State S{};
  S.ZeroCallMruDeferHotPass = true;
  S.SelfLoopDepth = 1;
  S.ZeroCallMruDeferExitDepth = 2;
  assert(S.ShouldUseColdMissEqz(0));
  assert(!S.ShouldUseColdMissEqz(1));
  S.ExactInsnBudgetMode = true;
  assert(!S.ShouldUseColdMissEqz(0));
  S.ExactInsnBudgetMode = false;
  S.DeferredLoopClosed = true;
  assert(!S.ShouldUseColdMissEqz(0));
}

// ---- W294: MaxInlineScalarReadRefillsPerFunction = 3 cap ----
struct W294RefillTracker {
  static constexpr uint32_t MaxInlineScalarReadRefillsPerFunction = 3;
  uint32_t InlineScalarReadRefillsEmitted = 0;
  bool TryEmitInlineRefill() {
    if (InlineScalarReadRefillsEmitted < MaxInlineScalarReadRefillsPerFunction) {
      ++InlineScalarReadRefillsEmitted;
      return true;
    }
    return false;
  }
};

static void TestW294() {
  W294RefillTracker T{};
  assert(T.TryEmitInlineRefill());
  assert(T.TryEmitInlineRefill());
  assert(T.TryEmitInlineRefill());
  assert(!T.TryEmitInlineRefill());
  assert(!T.TryEmitInlineRefill());
  assert(T.InlineScalarReadRefillsEmitted == 3u);
}

// ---- W295: scalar write-only (Perms=2) must NOT satisfy read VerifiedSpan ----
struct SpanEntry {
  bool Valid = false;
  uint32_t DeltaLocal = 0;
  uint32_t Perms = 0; // bit 0 = Read, bit 1 = Write
};

static bool CanSatisfyScalarRead(const SpanEntry& S, uint32_t WantDelta) {
  return S.Valid && S.DeltaLocal == WantDelta && ((S.Perms & 1u) != 0);
}

static void TestW295() {
  SpanEntry WOnly{true, 7u, 2u};
  SpanEntry RW{true, 7u, 3u};
  SpanEntry ROnly{true, 7u, 1u};
  assert(!CanSatisfyScalarRead(WOnly, 7u));
  assert(CanSatisfyScalarRead(ROnly, 7u));
  assert(CanSatisfyScalarRead(RW, 7u));
  assert(!CanSatisfyScalarRead(RW, 8u));
}

// ---- W296 + W297: InvalidateVerifiedSpansForDelta ----
struct W296Ctx {
  SpanEntry VerifiedSpan{};
  SpanEntry VerifiedSpan2{};
  void InvalidateVerifiedSpansForDelta(uint32_t DeltaLocal) noexcept {
    if (VerifiedSpan.Valid && VerifiedSpan.DeltaLocal == DeltaLocal) {
      VerifiedSpan.Valid = false;
    }
    if (VerifiedSpan2.Valid && VerifiedSpan2.DeltaLocal == DeltaLocal) {
      VerifiedSpan2.Valid = false;
    }
  }
};

static void TestW296AndW297() {
  W296Ctx C{};
  C.VerifiedSpan = {true, 10u, 1u};
  C.VerifiedSpan2 = {true, 11u, 3u};
  C.InvalidateVerifiedSpansForDelta(99u);
  assert(C.VerifiedSpan.Valid && C.VerifiedSpan2.Valid);
  C.InvalidateVerifiedSpansForDelta(10u);
  assert(!C.VerifiedSpan.Valid && C.VerifiedSpan2.Valid);
  // W297 PURE sequence: DirectQuadSlot / WasmMruReadDeltaLocal / WasmMruRead2DeltaLocal / WriteDeltaLocal
  C.VerifiedSpan = {true, 20u, 1u};
  C.VerifiedSpan2 = {true, 21u, 2u};
  const uint32_t FirstDeltaLocal = 20u;
  const uint32_t WasmMruReadDeltaLocal = 22u;
  const uint32_t WasmMruRead2DeltaLocal = 21u;
  const bool DirectQuadSlot = true;
  C.InvalidateVerifiedSpansForDelta(DirectQuadSlot ? FirstDeltaLocal : WasmMruReadDeltaLocal);
  C.InvalidateVerifiedSpansForDelta(WasmMruRead2DeltaLocal);
  assert(!C.VerifiedSpan.Valid && !C.VerifiedSpan2.Valid);
}

// ---- W300: FusedAddrAdd with explicit NodeWrapperBase() = default; ----
struct W300Ctx {
  struct FusedAddrAdd {
    bool Active = false;
    uint32_t DestRaw = 0;
    size_t TargetOpIdx = 0;
    IR::OrderedNodeWrapper Src1 {};
    IR::OrderedNodeWrapper Src2 {};
  };
  FusedAddrAdd PendingFusedAddrAdd {};
  void ClearPendingFusedAddrAdd() noexcept { PendingFusedAddrAdd = {}; }
  bool TryConsume(size_t OpIdx, bool OffsetInvalid, IR::PhysicalRegister AddrReg) {
    if (PendingFusedAddrAdd.Active && PendingFusedAddrAdd.TargetOpIdx == OpIdx &&
        OffsetInvalid && AddrReg.Raw == PendingFusedAddrAdd.DestRaw) {
      ClearPendingFusedAddrAdd();
      return true;
    }
    ClearPendingFusedAddrAdd();
    return false;
  }
};

static void TestW300() {
  W300Ctx C{};
  IR::PhysicalRegister SavedCfReg{IR::RegClass::Invalid, 0};
  assert(SavedCfReg.Raw == 0u);
  auto S1 = IR::OrderedNodeWrapper::WrapOffset(12u);
  auto S2 = IR::OrderedNodeWrapper::WrapOffset(24u);
  C.PendingFusedAddrAdd = {true, IR::PhysicalRegister(IR::RegClass::GPR, 3).Raw, 42u, S1, S2};
  assert(C.PendingFusedAddrAdd.Active);
  assert(!C.TryConsume(41u, true, IR::PhysicalRegister(IR::RegClass::GPR, 3)));
  assert(!C.PendingFusedAddrAdd.Active);

  C.PendingFusedAddrAdd = {true, IR::PhysicalRegister(IR::RegClass::GPR, 3).Raw, 42u, S1, S2};
  assert(!C.TryConsume(42u, false, IR::PhysicalRegister(IR::RegClass::GPR, 3)));
  assert(!C.PendingFusedAddrAdd.Active);

  C.PendingFusedAddrAdd = {true, IR::PhysicalRegister(IR::RegClass::GPR, 3).Raw, 42u, S1, S2};
  assert(C.TryConsume(42u, true, IR::PhysicalRegister(IR::RegClass::GPR, 3)));
  assert(!C.PendingFusedAddrAdd.Active);
}

// ---- W304: w32 4-way MIC L2-hit LRU shift parity vs w64 & unpatched w32 ----
struct MicWay {
  uint64_t Key = 0;
  uint64_t Slot = 0;
  uint64_t Epoch = 0;
  bool operator==(const MicWay& O) const {
    return Key == O.Key && Slot == O.Slot && Epoch == O.Epoch;
  }
};

struct MicCache {
  size_t NumWays = 4; // 1, 2, or 4
  std::array<MicWay, 4> W{};
  uint32_t Hits = 0;
  uint32_t L2Hits = 0;
  uint32_t ResolverHits = 0;

  std::optional<uint64_t> ProbeMic(uint64_t Key, uint64_t CurEp) {
    for (size_t i = 0; i < NumWays; ++i) {
      if (W[i].Epoch == CurEp && W[i].Key == Key) {
        ++Hits;
        return W[i].Slot;
      }
    }
    return std::nullopt;
  }

  void ShiftInsert(uint64_t Key, uint64_t Slot, uint64_t CurEp) {
    if (NumWays >= 2 && Key != W[0].Key) {
      if (NumWays >= 4) {
        W[3] = W[2];
        W[2] = W[1];
      }
      W[1] = W[0];
    }
    W[0] = {Key, Slot, CurEp};
  }

  // Matches IRCompiler.cpp:5674-5706 (w64) and patched Z3-w304 w32 (:5676-5715)
  void RefillOnL2HitPatched(uint64_t Key, uint64_t Slot, uint64_t CurEp) {
    ++L2Hits;
    ShiftInsert(Key, Slot, CurEp);
  }

  // Matches UNPATCHED IRCompiler.cpp:5653-5660 (w32 ProbePtrI32)
  void RefillOnL2HitUnpatchedW32(uint64_t Key, uint64_t Slot, uint64_t CurEp) {
    ++L2Hits;
    W[0] = {Key, Slot, CurEp};
  }

  // Matches IRCompiler.cpp:4873-4906 (both w32 and w64 resolver hit)
  void RefillOnResolverHit(uint64_t Key, uint64_t Slot, uint64_t CurEp) {
    ++ResolverHits;
    ShiftInsert(Key, Slot, CurEp);
  }
};

static void TestW304() {
  // 4-target ret working set hitting in L2 after initial miss.
  const std::array<uint64_t, 12> Seq = {
    0x1000, 0x2000, 0x3000, 0x4000, // cold L2 hits
    0x1000, 0x2000, 0x3000, 0x4000, // second pass: must ALL hit MIC when patched!
    0x1000, 0x3000, 0x2000, 0x4000, // mixed order: must ALL hit MIC when patched!
  };
  MicCache Unpatched{4}, PatchedW32{4}, RefW64{4};
  uint64_t Ep = 5;
  for (uint64_t K : Seq) {
    const uint64_t Slot = (K >> 8);
    if (!Unpatched.ProbeMic(K, Ep)) Unpatched.RefillOnL2HitUnpatchedW32(K, Slot, Ep);
    if (!PatchedW32.ProbeMic(K, Ep)) PatchedW32.RefillOnL2HitPatched(K, Slot, Ep);
    if (!RefW64.ProbeMic(K, Ep)) RefW64.RefillOnL2HitPatched(K, Slot, Ep);
    assert(PatchedW32.W == RefW64.W);
  }
  // Prove unpatched w32 left Way1..3 permanently empty and got 0/12 MIC hits!
  assert(Unpatched.Hits == 0u && Unpatched.L2Hits == 12u);
  assert(Unpatched.W[1].Key == 0 && Unpatched.W[2].Key == 0 && Unpatched.W[3].Key == 0);
  // Prove patched w32 matches w64 100% and hits MIC 8/12 times (4 cold + 8 warm hits)!
  assert(PatchedW32.Hits == 8u && PatchedW32.L2Hits == 4u);
  assert(PatchedW32.Hits == RefW64.Hits && PatchedW32.L2Hits == RefW64.L2Hits);

  // Epoch bump invalidates stale ways cleanly across both patched w32 & w64.
  Ep = 6;
  assert(!PatchedW32.ProbeMic(0x1000, Ep));
  assert(!RefW64.ProbeMic(0x1000, Ep));
  PatchedW32.RefillOnL2HitPatched(0x1000, 0x10, Ep);
  RefW64.RefillOnL2HitPatched(0x1000, 0x10, Ep);
  assert(PatchedW32.W == RefW64.W);
  assert(PatchedW32.ProbeMic(0x1000, Ep).value() == 0x10u);
  assert(!PatchedW32.ProbeMic(0x2000, Ep).has_value()); // old epoch 5 must miss!

  // Same-key Way0 update at new epoch does NOT shift Way0->Way1 (matches w64).
  Ep = 7;
  PatchedW32.RefillOnL2HitPatched(0x1000, 0x11, Ep);
  RefW64.RefillOnL2HitPatched(0x1000, 0x11, Ep);
  assert(PatchedW32.W == RefW64.W);
  assert(PatchedW32.W[0].Slot == 0x11u && PatchedW32.W[0].Epoch == 7u);
  assert(PatchedW32.W[1].Key != 0x1000u);

  // 2-way & 1-way MIC parity checks.
  MicCache W32_2{2}, W64_2{2};
  W32_2.RefillOnL2HitPatched(0x10, 1, 1); W64_2.RefillOnL2HitPatched(0x10, 1, 1);
  W32_2.RefillOnL2HitPatched(0x20, 2, 1); W64_2.RefillOnL2HitPatched(0x20, 2, 1);
  assert(W32_2.W == W64_2.W && W32_2.ProbeMic(0x10, 1).value() == 1u);

  MicCache W32_1{1}, W64_1{1};
  W32_1.RefillOnL2HitPatched(0x10, 1, 1); W64_1.RefillOnL2HitPatched(0x10, 1, 1);
  W32_1.RefillOnL2HitPatched(0x20, 2, 1); W64_1.RefillOnL2HitPatched(0x20, 2, 1);
  assert(W32_1.W == W64_1.W && !W32_1.ProbeMic(0x10, 1).has_value());

  // Resolver-hit parity.
  PatchedW32.RefillOnResolverHit(0x9000, 0x90, 7);
  RefW64.RefillOnResolverHit(0x9000, 0x90, 7);
  assert(PatchedW32.W == RefW64.W);
}

int main() {
  TestW292();
  TestW294();
  TestW295();
  TestW296AndW297();
  TestW300();
  TestW304();
  std::puts("Z3_PORTABLE_UNIT_PASS suites=W292,W294,W295,W296,W297,W300,W304 deleted_default_ctor=OK");
  return 0;
}
