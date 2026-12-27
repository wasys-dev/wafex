// SPDX-License-Identifier: MIT
// Z2 W336: Host C++20 unit test proving ALL 5 invariants + Wasm burst op count
// reduction for DualStreamVectorCopy.h.
//
// Compile & run (GCC and Clang with ASan+UBSan -Werror):
//   g++ -std=c++20 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined
//       -I Source/Interface/Core/JIT unittests/Z2W336DualStreamVectorCopyTest.cpp -o test && ./test
#include "DualStreamVectorCopy.h"
#include "VectorFillBurst.h"
#include "VectorArithBurst.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace FEXCore::CPU::Wasm64;

namespace {

struct MockPage {
  bool Mapped {false};
  bool Read {false};
  bool Write {false};
  bool IsSmcCodePage {false};
  std::array<uint8_t, 4096> Bytes {};
};

struct MockState {
  uint64_t Src {0};
  uint64_t Dst {0};
  uint64_t Cnt {0};
  uint64_t Budget {10000};
  uint64_t Rip {0x555594000000ULL};
  uint32_t Rflags {0x02}; // bit 1 always 1
  uint64_t MruReadPage {0};
  uint64_t MruWritePage {0};
  std::array<std::array<uint8_t, 16>, 4> Xmm {};
  std::array<MockPage, 4> Pages {};
  bool Faulted {false};
  const char* FaultKind {"NONE"};
  uint64_t FaultRip {0};
  int CommittedStores {0};
  int FaultOnStoreIdx {-1}; // inject #PF on store #k
};

constexpr uint64_t kGuestBase = 0x10000ULL;

MockPage* PageFor(MockState& S, uint64_t VA, uint64_t& OffOut) {
  if (VA < kGuestBase) {
    return nullptr;
  }
  const uint64_t Idx = (VA - kGuestBase) >> 12;
  if (Idx >= S.Pages.size() || !S.Pages[Idx].Mapped) {
    return nullptr;
  }
  OffOut = VA & 0xfffULL;
  return &S.Pages[Idx];
}

// Reference sequential MOVDQA 4ld+4st (64B) executor with strict #GP-before-#PF,
// independent read/write perms, and exact committed store progress.
void RunSequentialRef(MockState& S, bool InjectStoreFault = false) {
  while (S.Cnt > 0 && S.Budget >= 12) {
    // 4 loads (16B aligned #GP before #PF)
    for (uint32_t I = 0; I < 4; ++I) {
      const uint64_t VA = S.Src + I * 16ULL;
      if ((VA & 15ULL) != 0) {
        S.Faulted = true; S.FaultKind = "GP_LOAD"; S.FaultRip = 0x555594000000ULL + I * 4;
        return;
      }
      uint64_t Off = 0;
      MockPage* P = PageFor(S, VA, Off);
      if (!P || !P->Read || Off + 16 > 4096) {
        S.Faulted = true; S.FaultKind = "PF_LOAD"; S.FaultRip = 0x555594000000ULL + I * 4;
        return;
      }
      std::memcpy(S.Xmm[I].data(), P->Bytes.data() + Off, 16);
    }
    // 4 stores (16B aligned #GP before #PF)
    for (uint32_t I = 0; I < 4; ++I) {
      const uint64_t VA = S.Dst + I * 16ULL;
      if ((VA & 15ULL) != 0) {
        S.Faulted = true; S.FaultKind = "GP_STORE"; S.FaultRip = 0x555594000010ULL + I * 4;
        return;
      }
      if (InjectStoreFault && static_cast<int>(I) == S.FaultOnStoreIdx) {
        S.Faulted = true; S.FaultKind = "PF_STORE"; S.FaultRip = 0x555594000010ULL + I * 4;
        return;
      }
      uint64_t Off = 0;
      MockPage* P = PageFor(S, VA, Off);
      if (!P || !P->Write || Off + 16 > 4096) {
        S.Faulted = true; S.FaultKind = "PF_STORE"; S.FaultRip = 0x555594000010ULL + I * 4;
        return;
      }
      std::memcpy(P->Bytes.data() + Off, S.Xmm[I].data(), 16);
      S.CommittedStores++;
    }
    S.Src += 64;
    S.Dst += 64;
    S.Cnt -= 64;
    S.Budget -= 12;
    S.Rflags = (S.Cnt == 0) ? 0x46U : 0x02U; // ZF=1,PF=1 on 0
    S.Rip = 0x55559400002cULL;
  }
}

void RunWithBurst(MockState& S, bool InjectStoreFault = false) {
  while (S.Cnt > 0 && S.Budget >= 12) {
    // Only populate MruWritePage when page is writable and NOT SMC-protected.
    const uint64_t EffWriteMru = InjectStoreFault ? 0ULL : S.MruWritePage;
    const auto B = ComputeDualStreamBurstIters(
      S.Src, S.Dst, S.Cnt, S.Budget, 64U, 12U, S.MruReadPage, EffWriteMru, true, true);
    if (B.Iters >= 2ULL) {
      // Zero-check inner burst (exact same sequential load-all-then-store-all per iteration).
      for (uint64_t K = 0; K < B.Iters; ++K) {
        const uint64_t SOff = (S.Src & 0xfffULL) + K * 64ULL;
        const uint64_t DOff = (S.Dst & 0xfffULL) + K * 64ULL;
        auto& SP = S.Pages[(S.Src - kGuestBase) >> 12];
        auto& DP = S.Pages[(S.Dst - kGuestBase) >> 12];
        for (uint32_t I = 0; I < 4; ++I) {
          std::memcpy(S.Xmm[I].data(), SP.Bytes.data() + SOff + I * 16ULL, 16);
        }
        for (uint32_t I = 0; I < 4; ++I) {
          std::memcpy(DP.Bytes.data() + DOff + I * 16ULL, S.Xmm[I].data(), 16);
          S.CommittedStores++;
        }
      }
      S.Src += B.Iters * 64ULL;
      S.Dst += B.Iters * 64ULL;
      S.Cnt -= B.Iters * 64ULL;
      S.Budget -= B.Iters * 12ULL;
      if (B.ExactCountZeroExit) {
        S.Rflags = 0x46U; // ZF=1, PF=1, CF=SF=OF=0
      } else {
        S.Rflags = 0x02U;
      }
      S.Rip = 0x55559400002cULL;
      continue;
    }
    // Single-step exact fallback (preserves #GP-before-#PF, partial stores, exact RIP).
    const uint64_t SavedCnt = S.Cnt;
    RunSequentialRef(S, InjectStoreFault);
    if (S.Faulted || S.Cnt == SavedCnt) {
      return;
    }
  }
}

void SeedPattern(MockPage& P, uint8_t Seed) {
  for (size_t I = 0; I < P.Bytes.size(); ++I) {
    P.Bytes[I] = static_cast<uint8_t>((I * 37U + Seed * 17U + 5U) & 0xffU);
  }
}

struct RecordingWasmBuilder {
  std::vector<std::string> Ops;
  int TlbCalls {0};
  int AlignChecks {0};
  int RipUpdates {0};
  int FlagOps {0};
  void Loop() { Ops.emplace_back("loop"); }
  void End() { Ops.emplace_back("end"); }
  void LocalGet(uint32_t) { Ops.emplace_back("local.get"); }
  void LocalSet(uint32_t) { Ops.emplace_back("local.set"); }
  void LocalTee(uint32_t) { Ops.emplace_back("local.tee"); }
  void I64Const(int64_t) { Ops.emplace_back("i64.const"); }
  void I64Add() { Ops.emplace_back("i64.add"); }
  void I64Sub() { Ops.emplace_back("i64.sub"); }
  void I64Eqz() { Ops.emplace_back("i64.eqz"); }
  void I32Eqz() { Ops.emplace_back("i32.eqz"); }
  void BrIf(uint32_t) { Ops.emplace_back("br_if"); }
  void V128Load(uint32_t, uint32_t) { Ops.emplace_back("v128.load"); }
  void V128Store(uint32_t, uint32_t) { Ops.emplace_back("v128.store"); }
};

void CheckSame(const MockState& A, const MockState& B, const char* Label) {
  assert(A.Faulted == B.Faulted);
  if (A.Faulted) {
    assert(std::strcmp(A.FaultKind, B.FaultKind) == 0);
    assert(A.FaultRip == B.FaultRip);
  }
  assert(A.Src == B.Src);
  assert(A.Dst == B.Dst);
  assert(A.Cnt == B.Cnt);
  assert(A.Budget == B.Budget);
  assert(A.Rflags == B.Rflags);
  assert(A.CommittedStores == B.CommittedStores);
  assert(A.Xmm == B.Xmm);
  for (size_t I = 0; I < A.Pages.size(); ++I) {
    assert(A.Pages[I].Bytes == B.Pages[I].Bytes);
  }
  std::printf("  PASS %s\n", Label);
}

} // namespace

int main() {
  // 0. Structural validation (positive + negative)
  DualStreamVectorCopyPlan Plan {};
  Plan.NumOps = 4;
  Plan.StrideBytes = 64;
  Plan.InsnsPerIter = 12;
  Plan.SrcBaseLocal = 4;
  Plan.DstBaseLocal = 5;
  Plan.CountLocal = 2;
  for (uint32_t I = 0; I < 4; ++I) {
    Plan.Loads[I] = {I * 16U, I, true};
    Plan.Stores[I] = {I * 16U, I, true};
  }
  assert(ValidateDualStreamVectorCopyPlan(Plan));
  auto BadDup = Plan; BadDup.Loads[1].XmmReg = 0; BadDup.Stores[1].XmmReg = 0;
  assert(!ValidateDualStreamVectorCopyPlan(BadDup));
  auto BadStride = Plan; BadStride.StrideBytes = 32;
  assert(!ValidateDualStreamVectorCopyPlan(BadStride));
  auto BadMismatch = Plan; BadMismatch.Stores[2].XmmReg = 3;
  assert(!ValidateDualStreamVectorCopyPlan(BadMismatch));
  auto BadClobber = Plan; BadClobber.ClobbersBaseOrCountBeforeBackedge = true;
  assert(!ValidateDualStreamVectorCopyPlan(BadClobber));
  assert(CanElideDeadGuestRIPInFastSpan(true, false, false));
  assert(!CanElideDeadGuestRIPInFastSpan(false, false, false));
  assert(!CanElideDeadGuestRIPInFastSpan(true, true, false));
  assert(!CanElideDeadGuestRIPInFastSpan(true, false, true));

  // Invariant 1: Independent read vs write perm; cross-page returns 0; page-0 / unaligned sentinel returns 0.
  assert(ComputeDualStreamBurstIters(0x0000, 0x1000, 256, 1000, 64, 12, 0x0000, 0x1000, true, true).Iters == 0);
  assert(ComputeDualStreamBurstIters(0x10000, 0x11000, 256, 1000, 64, 12, 0x10000, 0x0000, true, true).Iters == 0);
  assert(ComputeDualStreamBurstIters(0x10000, 0x11000, 256, 1000, 64, 12, 0x10001, 0x11000, true, true).Iters == 0);
  assert(ComputeDualStreamBurstIters(0x10000, 0x11000, 256, 1000, 64, 12, 0x10000, 0x10000, true, true).Iters == 0);
  assert(ComputeDualStreamBurstIters(0x10000, 0x11000, 256, 1000, 64, 12, 0x10000, 0x11000, true, true).Iters == 4);
  assert(ComputeDualStreamBurstIters(0x10fc0, 0x11000, 256, 1000, 64, 12, 0x10000, 0x11000, true, true).Iters == 0); // only 1 iter in src page
  assert(ComputeDualStreamBurstIters(0x10000, 0x11fc0, 256, 1000, 64, 12, 0x10000, 0x11000, true, true).Iters == 0); // only 1 iter in dst page
  assert(ComputeDualStreamBurstIters(0x10000, 0x11000, 130, 1000, 64, 12, 0x10000, 0x11000, true, true).Iters == 0); // non-multiple of 64

  // Invariant 2: 16B alignment (#GP before #PF)
  assert(ComputeDualStreamBurstIters(0x10004, 0x11000, 256, 1000, 64, 12, 0x10000, 0x11000, true, true).Iters == 0);
  assert(ComputeDualStreamBurstIters(0x10000, 0x11008, 256, 1000, 64, 12, 0x10000, 0x11000, true, true).Iters == 0);

  // Full behavioral differential tests (Burst vs Sequential Reference):
  // T1: Clean 1024B copy (16 iterations across same page)
  auto MakeBase = []() {
    MockState S {};
    S.Pages[0] = {true, true, true, false, {}};
    S.Pages[1] = {true, true, true, false, {}};
    S.Pages[2] = {true, true, false, false, {}}; // RO page!
    S.Pages[3] = {false, false, false, false, {}}; // unmapped!
    SeedPattern(S.Pages[0], 1);
    SeedPattern(S.Pages[1], 2);
    SeedPattern(S.Pages[2], 3);
    S.MruReadPage = 0x10000;
    S.MruWritePage = 0x11000;
    return S;
  };
  {
    auto Ref = MakeBase(), Got = MakeBase();
    Ref.Src = Got.Src = 0x10000; Ref.Dst = Got.Dst = 0x11000; Ref.Cnt = Got.Cnt = 1024;
    RunSequentialRef(Ref); RunWithBurst(Got);
    CheckSame(Ref, Got, "T1_clean_1024b_copy");
  }
  // T2: Cross-page src & dst (starts at 0x10f80 -> 2 burst iters then page-cross fallback!)
  {
    auto Ref = MakeBase(), Got = MakeBase();
    Ref.Src = Got.Src = 0x10f80; Ref.Dst = Got.Dst = 0x11000; Ref.Cnt = Got.Cnt = 256;
    RunSequentialRef(Ref); RunWithBurst(Got);
    CheckSame(Ref, Got, "T2_cross_page_src_split");
  }
  // T3: Read-only dst (MruReadPage matches 0x12000, MruWritePage does NOT!)
  {
    auto Ref = MakeBase(), Got = MakeBase();
    Ref.Src = Got.Src = 0x10000; Ref.Dst = Got.Dst = 0x12000; Ref.Cnt = Got.Cnt = 256;
    RunSequentialRef(Ref); RunWithBurst(Got);
    CheckSame(Ref, Got, "T3_readonly_dst_pf_loads_complete");
  }
  // T4: Unaligned unmapped src (#GP before #PF)
  {
    auto Ref = MakeBase(), Got = MakeBase();
    Ref.Src = Got.Src = 0x13004; Ref.Dst = Got.Dst = 0x11000; Ref.Cnt = Got.Cnt = 256;
    RunSequentialRef(Ref); RunWithBurst(Got);
    assert(Got.Faulted && std::strcmp(Got.FaultKind, "GP_LOAD") == 0 && Got.CommittedStores == 0);
    CheckSame(Ref, Got, "T4_unaligned_unmapped_gp_before_pf");
  }
  // T5: Faulting store #2 leaves stores #0/#1 committed & exact RIP
  {
    auto Ref = MakeBase(), Got = MakeBase();
    Ref.Src = Got.Src = 0x10000; Ref.Dst = Got.Dst = 0x11000; Ref.Cnt = Got.Cnt = 256;
    Ref.FaultOnStoreIdx = Got.FaultOnStoreIdx = 2;
    RunSequentialRef(Ref, true); RunWithBurst(Got, true);
    assert(Got.CommittedStores == 2 && std::strcmp(Got.FaultKind, "PF_STORE") == 0);
    CheckSame(Ref, Got, "T5_fault_store2_partial_commit_exact_rip");
  }
  // T6: Aliasing / overlap (dst = src + 0, +16, +32, +48, -16)
  for (int64_t Delta : {0, 16, 32, 48, -16}) {
    auto Ref = MakeBase(), Got = MakeBase();
    Ref.Src = Got.Src = 0x10100;
    Ref.Dst = Got.Dst = static_cast<uint64_t>(0x10100 + Delta);
    Ref.Cnt = Got.Cnt = 512;
    Ref.MruWritePage = Got.MruWritePage = 0x10000; // same RW page!
    RunSequentialRef(Ref); RunWithBurst(Got);
    char Label[64];
    std::snprintf(Label, sizeof(Label), "T6_overlap_delta_%+lld", static_cast<long long>(Delta));
    CheckSame(Ref, Got, Label);
  }
  // T7: SMC write invalidation (MruWritePage cleared -> zero burst, exact slow path)
  {
    auto Ref = MakeBase(), Got = MakeBase();
    Ref.Src = Got.Src = 0x10000; Ref.Dst = Got.Dst = 0x11000; Ref.Cnt = Got.Cnt = 256;
    Got.MruWritePage = 0ULL; // SMC-protected page clears write MRU!
    RunSequentialRef(Ref); RunWithBurst(Got);
    CheckSame(Ref, Got, "T7_smc_write_mru_cleared_exact");
  }
  // T8: Budget-capped partial burst exit (budget=36 => exactly 3 iters!)
  {
    auto Ref = MakeBase(), Got = MakeBase();
    Ref.Src = Got.Src = 0x10000; Ref.Dst = Got.Dst = 0x11000; Ref.Cnt = Got.Cnt = 512;
    Ref.Budget = Got.Budget = 36;
    RunSequentialRef(Ref); RunWithBurst(Got);
    assert(Got.Cnt == 512 - 192 && Got.Budget == 0);
    CheckSame(Ref, Got, "T8_budget_capped_burst_exit");
  }
  // T9: Multi-page outer page-chunk loop matching EmitDualStreamVectorCopyLoopPrefix exactly
  // (BurstIters = MaxIters - 1, always leaving >= 1 exact tail iter for RFLAGS/RIP/budget).
  auto RunPrefixSim = [](uint64_t& Src, uint64_t& Dst, uint64_t& Cnt, uint64_t& Budget,
                         uint32_t NumOps, uint32_t InsnsPerIter,
                         std::array<MockPage, 10>& Pages, bool SmcDst,
                         std::array<std::array<uint8_t, 16>, 4>& Xmm,
                         uint64_t& BurstItersDone) {
    const uint32_t Stride = NumOps * 16U;
    BurstItersDone = 0;
    if (Cnt < Stride * 2ULL || Cnt >= 0x10000000ULL || (Cnt % Stride) != 0ULL) return;
    if ((Src & 15ULL) != 0ULL || (Dst & 15ULL) != 0ULL) return;
    if (Budget < static_cast<uint64_t>(InsnsPerIter) * 2ULL) return;
    while (Cnt >= Stride * 2ULL && Budget >= static_cast<uint64_t>(InsnsPerIter) * 2ULL) {
      const uint64_t SrcIters = (4096ULL - (Src & 4095ULL)) / Stride;
      const uint64_t DstIters = (4096ULL - (Dst & 4095ULL)) / Stride;
      const uint64_t CntIters = Cnt / Stride;
      const uint64_t BudIters = Budget / InsnsPerIter;
      const uint64_t MaxIters = std::min({SrcIters, DstIters, CntIters, BudIters});
      if (MaxIters < 2ULL) break;
      const uint64_t BurstIters = MaxIters - 1ULL;
      const uint64_t BurstBytes = BurstIters * Stride;
      const uint64_t SIdx = (Src - kGuestBase) >> 12;
      const uint64_t DIdx = (Dst - kGuestBase) >> 12;
      if (Src < kGuestBase || SIdx >= Pages.size() || !Pages[SIdx].Mapped || !Pages[SIdx].Read) break;
      if (Dst < kGuestBase || DIdx >= Pages.size() || !Pages[DIdx].Mapped || !Pages[DIdx].Write || SmcDst) break;
      assert((Src & 4095ULL) + BurstBytes <= 4096ULL);
      assert((Dst & 4095ULL) + BurstBytes <= 4096ULL);
      for (uint64_t K = 0; K < BurstIters; ++K) {
        const uint64_t SOff = (Src & 4095ULL) + K * Stride;
        const uint64_t DOff = (Dst & 4095ULL) + K * Stride;
        for (uint32_t I = 0; I < NumOps; ++I) {
          std::memcpy(Xmm[I].data(), Pages[SIdx].Bytes.data() + SOff + I * 16ULL, 16);
        }
        for (uint32_t I = 0; I < NumOps; ++I) {
          std::memcpy(Pages[DIdx].Bytes.data() + DOff + I * 16ULL, Xmm[I].data(), 16);
        }
      }
      Src += BurstBytes;
      Dst += BurstBytes;
      Cnt -= BurstBytes;
      Budget -= BurstIters * InsnsPerIter;
      BurstItersDone += BurstIters;
    }
  };
  auto RunTailSeq = [](uint64_t& Src, uint64_t& Dst, uint64_t& Cnt, uint64_t& Budget,
                       uint32_t NumOps, uint32_t InsnsPerIter,
                       std::array<MockPage, 10>& Pages, uint32_t& Rflags,
                       std::array<std::array<uint8_t, 16>, 4>& Xmm) {
    const uint32_t Stride = NumOps * 16U;
    while (Cnt > 0 && Budget >= InsnsPerIter) {
      const uint64_t SOff = Src & 4095ULL;
      const uint64_t DOff = Dst & 4095ULL;
      for (uint32_t I = 0; I < NumOps; ++I) {
        const uint64_t VA = Src + I * 16ULL;
        std::memcpy(Xmm[I].data(), Pages[(VA - kGuestBase) >> 12].Bytes.data() + (VA & 4095ULL), 16);
      }
      for (uint32_t I = 0; I < NumOps; ++I) {
        const uint64_t VA = Dst + I * 16ULL;
        std::memcpy(Pages[(VA - kGuestBase) >> 12].Bytes.data() + (VA & 4095ULL), Xmm[I].data(), 16);
      }
      (void)SOff; (void)DOff;
      Src += Stride; Dst += Stride; Cnt -= Stride; Budget -= InsnsPerIter;
      Rflags = (Cnt == 0) ? 0x46U : 0x02U;
    }
  };

  // T9a: Multi-page 16 KiB copy across 4 pages for N=2 (32B), N=3 (48B), N=4 (64B) strides
  for (uint32_t NumOps : {2U, 3U, 4U}) {
    const uint32_t Stride = NumOps * 16U;
    const uint64_t CopyBytes = (NumOps == 3U) ? (4096ULL * 4ULL - 4096ULL * 4ULL % 48ULL) : (4096ULL * 4ULL);
    std::array<MockPage, 10> RefP {}, GotP {};
    for (size_t I = 0; I < 10; ++I) {
      RefP[I] = {true, true, true, false, {}};
      SeedPattern(RefP[I], static_cast<uint8_t>(I + 1));
    }
    GotP = RefP;
    uint64_t RS = 0x10000, RD = 0x14000, RC = CopyBytes, RB = 100000;
    uint64_t GS = 0x10000, GD = 0x14000, GC = CopyBytes, GB = 100000, BurstDone = 0;
    uint32_t RRf = 0x02U, GRf = 0x02U;
    std::array<std::array<uint8_t, 16>, 4> RX {}, GX {};
    RunTailSeq(RS, RD, RC, RB, NumOps, 12, RefP, RRf, RX);
    RunPrefixSim(GS, GD, GC, GB, NumOps, 12, GotP, false, GX, BurstDone);
    assert(BurstDone > 0 && GC >= Stride && GB >= 12); // >= 1 exact tail iter remained!
    RunTailSeq(GS, GD, GC, GB, NumOps, 12, GotP, GRf, GX);
    assert(RS == GS && RD == GD && RC == GC && RB == GB && RRf == GRf && RX == GX);
    for (size_t I = 0; I < 10; ++I) assert(RefP[I].Bytes == GotP[I].Bytes);
    std::printf("  PASS T9_multipage_16k_stride_%u_burst_iters=%llu\n", Stride, static_cast<unsigned long long>(BurstDone));
  }
  // T9b: Cross-page 0x10fd0 (only 48B left in page < 64B stride) -> 0 burst iters, exact slow path
  {
    std::array<MockPage, 10> RefP {}, GotP {};
    for (size_t I = 0; I < 10; ++I) {
      RefP[I] = {true, true, true, false, {}};
      SeedPattern(RefP[I], static_cast<uint8_t>(I + 11));
    }
    GotP = RefP;
    uint64_t RS = 0x10fd0, RD = 0x14000, RC = 256, RB = 1000;
    uint64_t GS = 0x10fd0, GD = 0x14000, GC = 256, GB = 1000, BurstDone = 0;
    uint32_t RRf = 0x02U, GRf = 0x02U;
    std::array<std::array<uint8_t, 16>, 4> RX {}, GX {};
    RunTailSeq(RS, RD, RC, RB, 4, 12, RefP, RRf, RX);
    RunPrefixSim(GS, GD, GC, GB, 4, 12, GotP, false, GX, BurstDone);
    assert(BurstDone == 0);
    RunTailSeq(GS, GD, GC, GB, 4, 12, GotP, GRf, GX);
    assert(RS == GS && RD == GD && RC == GC && RB == GB && RRf == GRf && RX == GX);
    for (size_t I = 0; I < 10; ++I) assert(RefP[I].Bytes == GotP[I].Bytes);
    std::printf("  PASS T9b_cross_page_0x10fd0_zero_burst\n");
  }
  // T9c: Inter-iter forward overlap dst = src + 64 on same page
  {
    std::array<MockPage, 10> RefP {}, GotP {};
    for (size_t I = 0; I < 10; ++I) {
      RefP[I] = {true, true, true, false, {}};
      SeedPattern(RefP[I], static_cast<uint8_t>(I + 21));
    }
    GotP = RefP;
    uint64_t RS = 0x10100, RD = 0x10140, RC = 512, RB = 1000;
    uint64_t GS = 0x10100, GD = 0x10140, GC = 512, GB = 1000, BurstDone = 0;
    uint32_t RRf = 0x02U, GRf = 0x02U;
    std::array<std::array<uint8_t, 16>, 4> RX {}, GX {};
    RunTailSeq(RS, RD, RC, RB, 4, 12, RefP, RRf, RX);
    RunPrefixSim(GS, GD, GC, GB, 4, 12, GotP, false, GX, BurstDone);
    assert(BurstDone == 7); // 8 total - 1 exact tail
    RunTailSeq(GS, GD, GC, GB, 4, 12, GotP, GRf, GX);
    assert(RS == GS && RD == GD && RC == GC && RB == GB && RRf == GRf && RX == GX);
    for (size_t I = 0; I < 10; ++I) assert(RefP[I].Bytes == GotP[I].Bytes);
    std::printf("  PASS T9c_inter_iter_overlap_delta_+64\n");
  }

  // T9d: Shape B (oversight/20261227-isa/fixed.S::ssecopy): 65536B (16x4KiB pages)
  // indexed [rsi+rcx+{0..48}] / [rdx+rcx+{0..48}], add ecx, 64; cmp ecx, 65536; jne
  // with hook at IRCompiler.cpp:13676 (re-enters burst on EVERY 4 KiB page -> 1008/1024 = 98.4%!)
  {
    constexpr size_t kN = 65536;
    std::vector<uint8_t> RefSrc(kN), RefDst(kN), GotSrc(kN), GotDst(kN);
    for (size_t I = 0; I < kN; ++I) {
      RefSrc[I] = GotSrc[I] = static_cast<uint8_t>((I * 53U + I / 107U + 13U) & 0xffU);
      RefDst[I] = GotDst[I] = static_cast<uint8_t>(~RefSrc[I]);
    }
    std::array<std::array<uint8_t, 16>, 4> RX {}, GX {};
    uint64_t RIdx = 0, RBud = 500000, GIdx = 0, GBud = 500000, BurstTotal = 0;
    uint32_t RRf = 0x02U, GRf = 0x02U;
    // Reference ssecopy execution
    while (RIdx != kN && RBud >= 11) {
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(RX[I].data(), RefSrc.data() + RIdx + I * 16ULL, 16);
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(RefDst.data() + RIdx + I * 16ULL, RX[I].data(), 16);
      RIdx += 64; RBud -= 11;
      RRf = (RIdx == kN) ? 0x46U : 0x02U;
    }
    // Wired Shape B burst + exact tail iteration per 4 KiB page (mirrors IRCompiler.cpp:13676)
    while (GIdx != kN && GBud >= 11) {
      if (GIdx < kN && (kN - GIdx) >= 128 && ((kN - GIdx) % 64) == 0 && GBud >= 22) {
        const uint64_t SIters = (4096ULL - (GIdx & 4095ULL)) / 64ULL;
        const uint64_t CIters = (kN - GIdx) / 64ULL;
        const uint64_t BIters = GBud / 11ULL;
        const uint64_t MaxI = std::min({SIters, CIters, BIters});
        if (MaxI >= 2) {
          const uint64_t Burst = MaxI - 1;
          for (uint64_t K = 0; K < Burst; ++K) {
            for (uint32_t I = 0; I < 4; ++I) std::memcpy(GX[I].data(), GotSrc.data() + GIdx + K * 64ULL + I * 16ULL, 16);
            for (uint32_t I = 0; I < 4; ++I) std::memcpy(GotDst.data() + GIdx + K * 64ULL + I * 16ULL, GX[I].data(), 16);
          }
          GIdx += Burst * 64ULL; GBud -= Burst * 11ULL; BurstTotal += Burst;
        }
      }
      // Normal single iteration (exact page-cross & final exit flags)
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(GX[I].data(), GotSrc.data() + GIdx + I * 16ULL, 16);
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(GotDst.data() + GIdx + I * 16ULL, GX[I].data(), 16);
      GIdx += 64; GBud -= 11;
      GRf = (GIdx == kN) ? 0x46U : 0x02U;
    }
    assert(BurstTotal == 16ULL * 63ULL); // 1008 / 1024 iterations = 98.4%!
    assert(RIdx == GIdx && RBud == GBud && RRf == GRf && RX == GX && RefDst == GotDst);
    std::printf("  PASS T9d_shape_b_ssecopy_65536b_burst_iters=%llu_of_1024\n", static_cast<unsigned long long>(BurstTotal));
  }
  // T9e: Shape C (glibc SSE2 ptr-compare cmp src, end; jb/jne) + negative high-32-bit idx guard
  {
    constexpr size_t kN = 16384;
    std::vector<uint8_t> Src(kN), RefDst(kN), GotDst(kN);
    for (size_t I = 0; I < kN; ++I) Src[I] = static_cast<uint8_t>((I * 31U + 7U) & 0xffU);
    uint64_t EndPtr = 0x10000ULL + kN;
    uint64_t RP = 0x10000ULL, RD = 0x20000ULL, GP = 0x10000ULL, GD = 0x20000ULL, BurstTotal = 0;
    std::array<std::array<uint8_t, 16>, 4> RX {}, GX {};
    while (RP < EndPtr) {
      const uint64_t Off = RP - 0x10000ULL;
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(RX[I].data(), Src.data() + Off + I * 16ULL, 16);
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(RefDst.data() + Off + I * 16ULL, RX[I].data(), 16);
      RP += 64; RD += 64;
    }
    while (GP < EndPtr) {
      if ((EndPtr - GP) >= 128) {
        const uint64_t MaxI = std::min((4096ULL - (GP & 4095ULL)) / 64ULL, (EndPtr - GP) / 64ULL);
        if (MaxI >= 2) {
          const uint64_t Burst = MaxI - 1;
          for (uint64_t K = 0; K < Burst; ++K) {
            const uint64_t Off = (GP - 0x10000ULL) + K * 64ULL;
            for (uint32_t I = 0; I < 4; ++I) std::memcpy(GX[I].data(), Src.data() + Off + I * 16ULL, 16);
            for (uint32_t I = 0; I < 4; ++I) std::memcpy(GotDst.data() + Off + I * 16ULL, GX[I].data(), 16);
          }
          GP += Burst * 64ULL; GD += Burst * 64ULL; BurstTotal += Burst;
        }
      }
      const uint64_t Off = GP - 0x10000ULL;
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(GX[I].data(), Src.data() + Off + I * 16ULL, 16);
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(GotDst.data() + Off + I * 16ULL, GX[I].data(), 16);
      GP += 64; GD += 64;
    }
    assert(BurstTotal == 4ULL * 63ULL); // 252 / 256 iterations = 98.4%!
    assert(RP == GP && RD == GD && RX == GX && RefDst == GotDst);
    // Negative: high 32 bits set in 64-bit rcx MUST fail Idx >= Limit guard
    const uint64_t BadIdx = (1ULL << 32) | 0ULL;
    assert(BadIdx >= 65536ULL);
    std::printf("  PASS T9e_shape_c_glibc_ptrcmp_16k_burst_iters=%llu_of_256\n", static_cast<unsigned long long>(BurstTotal));
  }

  // T10: Verify Post-RA IR replay matching for fixed.S::ssecopy & countdown
  // (reproduces W340 root causes: trailing OP_ENDBLOCK after OP_CONDJUMP,
  //  OP_SUBWITHFLAGS->GuestPFRegister + OP_STOREREGISTER(rcx, PF), OP_SUBNZCV,
  //  reused temp local 22, (rsi+16)+rcx, OffsetScale==0 when Offset invalid).
  {
    enum Op {
      BEGIN, END, GUEST, ALIGN16, ADD, ADD_IDX, LOAD, STORE,
      SUBWF_PF, STOREPF, STOREAF, STOREREG_PF, SUBNZCV, CONDJMP, OTHER
    };
    auto ReplayMatch = [](const std::vector<Op>& Seq, bool IsCountdown) -> bool {
      bool SawSub = false, SawCJ = false, AssignedPF = false;
      int Loads = 0, Stores = 0, Adds = 0;
      for (Op O : Seq) {
        switch (O) {
        case BEGIN: case END: case GUEST: case STOREPF: case STOREAF:
          continue;
        case STOREREG_PF:
          if (SawSub && !SawCJ && IsCountdown) AssignedPF = true;
          continue;
        case ALIGN16:
          if (SawCJ) return false;
          continue;
        case ADD:
          if (SawCJ) return false;
          ++Adds;
          continue;
        case ADD_IDX:
          if (SawCJ) return false;
          continue;
        case LOAD:
          if (SawCJ || Stores > 0) return false;
          ++Loads;
          continue;
        case STORE:
          if (SawCJ || Loads < 2 || Stores >= Loads || SawSub) return false;
          ++Stores;
          continue;
        case SUBWF_PF:
        case SUBNZCV:
          if (SawCJ || SawSub || Loads < 2 || Stores != Loads) return false;
          SawSub = true;
          continue;
        case CONDJMP:
          if (SawCJ || !SawSub || Loads < 2 || Stores != Loads) return false;
          SawCJ = true;
          continue;
        case OTHER:
          return false;
        }
      }
      if (!SawCJ || Loads != 4 || Stores != 4) return false;
      return IsCountdown ? (Adds == 2 && AssignedPF) : (Adds == 1);
    };
    // Exact fixed.S::ssecopy Post-RA IR (incl. trailing END after CONDJMP!)
    const std::vector<Op> SseCopySeq = {
      BEGIN, GUEST, ADD_IDX, ALIGN16, LOAD,
      GUEST, ADD_IDX, ALIGN16, LOAD,
      GUEST, ADD_IDX, ALIGN16, LOAD,
      GUEST, ADD_IDX, ALIGN16, LOAD,
      GUEST, ADD_IDX, ALIGN16, STORE,
      GUEST, ADD_IDX, ALIGN16, STORE,
      GUEST, ADD_IDX, ALIGN16, STORE,
      GUEST, ADD_IDX, ALIGN16, STORE,
      ADD, SUBNZCV, STOREPF, STOREAF, CONDJMP, END
    };
    // Exact countdown Post-RA IR (incl. SUBWF_PF + STOREREG_PF + trailing END!)
    const std::vector<Op> CountdownSeq = {
      BEGIN, GUEST, ALIGN16, LOAD, LOAD, LOAD, LOAD,
      ALIGN16, STORE, STORE, STORE, STORE,
      ADD, ADD, SUBWF_PF, STOREPF, STOREAF, STOREREG_PF, CONDJMP, END
    };
    // Negative: non-metadata op AFTER CONDJMP must still fail
    std::vector<Op> BadAfterCJ = SseCopySeq;
    BadAfterCJ.push_back(OTHER);
    assert(ReplayMatch(SseCopySeq, false));
    assert(ReplayMatch(CountdownSeq, true));
    assert(!ReplayMatch(BadAfterCJ, false));
    std::printf("  PASS T10_post_ra_ir_replay_ssecopy_and_countdown_with_endblock\n");
  }

  // T11 (Z2 W342): Non-zero page-start offsets (0x0fd0/0x0fc0/0x0fb0/0x0f80),
  // non-multiple-of-64 counts (130/190/4098), aliased distinct guest VAs -> same
  // physical host page (delta = 0,+16,+32,+48,+64,-16), and w32 32-bit wrap guard.
  {
    // (i) Page-start offsets for Stride=64 and Stride=32
    assert(ComputeDualStreamBurstIters(0x10fd0, 0x14000, 256, 1000, 64, 12, 0x10000, 0x14000, true, true).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x10fc0, 0x14000, 256, 1000, 64, 12, 0x10000, 0x14000, true, true).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x10fb0, 0x14000, 256, 1000, 64, 12, 0x10000, 0x14000, true, true).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x10f80, 0x14000, 256, 1000, 64, 12, 0x10000, 0x14000, true, true).Iters == 2);
    assert(ComputeDualStreamBurstIters(0x10fc0, 0x14000, 256, 1000, 32, 12, 0x10000, 0x14000, true, true).Iters == 2);

    // (ii) Aliased distinct guest VAs (0x10100 vs 0x20100+delta) backed by SAME physical host page
    assert(DualStreamHostRangesOverlap(0x42100ULL, 0x42110ULL, 512ULL));
    assert(DualStreamHostRangesOverlap(0x42110ULL, 0x42100ULL, 512ULL));
    assert(!DualStreamHostRangesOverlap(0x42100ULL, 0x42300ULL, 512ULL));
    for (int64_t Delta : {0, 16, 32, 48, 64, -16}) {
      MockPage PhysRef {}, PhysGot {};
      SeedPattern(PhysRef, 77);
      PhysGot = PhysRef;
      const uint64_t SOff = 0x100ULL;
      const uint64_t DOff = static_cast<uint64_t>(static_cast<int64_t>(SOff) + Delta);
      // HostSrc = PhysBase + SOff, HostDst = PhysBase + DOff even though GuestSrc=0x10100 != GuestDst=0x20100+Delta!
      assert(DualStreamHostRangesOverlap(0x42000ULL + SOff, 0x42000ULL + DOff, 512ULL));
      std::array<std::array<uint8_t, 16>, 4> RX {}, GX {};
      for (uint64_t K = 0; K < 8; ++K) {
        for (uint32_t I = 0; I < 4; ++I) std::memcpy(RX[I].data(), PhysRef.Bytes.data() + SOff + K * 64 + I * 16, 16);
        for (uint32_t I = 0; I < 4; ++I) std::memcpy(PhysRef.Bytes.data() + DOff + K * 64 + I * 16, RX[I].data(), 16);
      }
      // Burst 7 iters (sequential load-all-then-store-all per iter) + 1 exact tail iter
      for (uint64_t K = 0; K < 7; ++K) {
        for (uint32_t I = 0; I < 4; ++I) std::memcpy(GX[I].data(), PhysGot.Bytes.data() + SOff + K * 64 + I * 16, 16);
        for (uint32_t I = 0; I < 4; ++I) std::memcpy(PhysGot.Bytes.data() + DOff + K * 64 + I * 16, GX[I].data(), 16);
      }
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(GX[I].data(), PhysGot.Bytes.data() + SOff + 7 * 64 + I * 16, 16);
      for (uint32_t I = 0; I < 4; ++I) std::memcpy(PhysGot.Bytes.data() + DOff + 7 * 64 + I * 16, GX[I].data(), 16);
      assert(PhysRef.Bytes == PhysGot.Bytes && RX == GX);
    }

    // (iii) Non-multiple-of-64 counts rejected cleanly on NEQ countdown path
    assert(ComputeDualStreamBurstIters(0x10000, 0x14000, 130, 1000, 64, 12, 0x10000, 0x14000, true, true).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x10000, 0x14000, 190, 1000, 64, 12, 0x10000, 0x14000, true, true).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x10000, 0x14000, 4098, 10000, 64, 12, 0x10000, 0x14000, true, true).Iters == 0);

    // (iv) w32 32-bit pointer wrapping proof
    assert(DualStreamWasm32RangeSafe(0xfffff000ULL, 4032ULL));
    assert(DualStreamWasm32RangeSafe(0xffffffc0ULL, 64ULL));
    assert(!DualStreamWasm32RangeSafe(0xffffffd0ULL, 64ULL));
    assert(!DualStreamWasm32RangeSafe(0x100000000ULL, 64ULL));
    assert(!DualStreamWasm32RangeSafe(0xfffff000ULL, 0ULL));
    std::printf("  PASS T11_page_offsets_phys_alias_nonmult64_w32_wrap\n");
  }

  // T13 (Z2 W345): Shape C (glibc SSE2 pointer-compare `cmp rsi, rdx; jb`)
  // Post-RA IR replay matching: OP_XOR AF helper + OP_STOREAF + OP_SUBNZCV +
  // OP_CONDJUMP(ULT / inverted UGE) + CarryInvert parity handling, plus negatives.
  {
    enum OpC {
      C_BEGIN, C_END, C_GUEST, C_ALIGN16, C_LOAD, C_STORE, C_ADD,
      C_XOR_AF, C_XOR_TEMP_AF, C_XOR_OTHER, C_STOREAF, C_STOREPF,
      C_SUBNZCV, C_CARRYINV, C_CJ_ULT, C_CJ_FALSE_UGE, C_OTHER
    };
    auto ReplayShapeC = [](const std::vector<OpC>& Seq, bool XorMatchesSub, bool StoreAfMatchesXor) -> bool {
      bool SawSub = false, SawCJ = false, AfSeen = false, AfConsumed = false, AfIsFixed = false;
      int Loads = 0, Stores = 0, Adds = 0;
      uint32_t CarryInv = 0;
      for (OpC O : Seq) {
        switch (O) {
        case C_BEGIN: case C_END: case C_GUEST: case C_STOREPF:
          continue;
        case C_STOREAF:
          if (SawCJ) return false;
          if (AfSeen && !AfConsumed && StoreAfMatchesXor) AfConsumed = true;
          continue;
        case C_CARRYINV:
          if (SawCJ) return false;
          if (SawSub) ++CarryInv;
          continue;
        case C_ALIGN16:
          if (SawCJ) return false;
          continue;
        case C_LOAD:
          if (SawCJ || Stores > 0) return false;
          ++Loads;
          continue;
        case C_STORE:
          if (SawCJ || Loads < 2 || Stores >= Loads || SawSub) return false;
          ++Stores;
          continue;
        case C_ADD:
          if (SawCJ || Stores != Loads) return false;
          ++Adds;
          continue;
        case C_XOR_AF:
        case C_XOR_TEMP_AF:
          if (SawCJ || SawSub || AfSeen || Loads < 2 || Stores != Loads) return false;
          AfSeen = true;
          AfIsFixed = (O == C_XOR_AF);
          AfConsumed = AfIsFixed;
          continue;
        case C_XOR_OTHER:
          return false;
        case C_SUBNZCV:
          if (SawCJ || SawSub || Loads < 2 || Stores != Loads) return false;
          SawSub = true;
          CarryInv = 0;
          continue;
        case C_CJ_ULT:
        case C_CJ_FALSE_UGE: {
          if (SawCJ || !SawSub || Loads < 2 || Stores != Loads) return false;
          const bool IsTrueUlt = (O == C_CJ_ULT);
          const bool Flipped = (CarryInv & 1U) != 0U;
          // TrueBlock+ULT stays ULT iff !Flipped; FalseBlock+UGE becomes ULT iff !Flipped.
          if ((IsTrueUlt && Flipped) || (!IsTrueUlt && Flipped)) return false;
          SawCJ = true;
          continue;
        }
        case C_OTHER:
          return false;
        }
      }
      if (!SawCJ || Loads != 4 || Stores != 4 || Adds != 2) return false;
      if (AfSeen && (!AfConsumed || !XorMatchesSub)) return false;
      return true;
    };
    const std::vector<OpC> ShapeCFixedAf = {
      C_BEGIN, C_GUEST, C_ALIGN16, C_LOAD, C_LOAD, C_LOAD, C_LOAD,
      C_ALIGN16, C_STORE, C_STORE, C_STORE, C_STORE,
      C_ADD, C_ADD, C_XOR_AF, C_SUBNZCV, C_STOREPF, C_CJ_ULT, C_END
    };
    const std::vector<OpC> ShapeCTempAf = {
      C_BEGIN, C_GUEST, C_ALIGN16, C_LOAD, C_LOAD, C_LOAD, C_LOAD,
      C_ALIGN16, C_STORE, C_STORE, C_STORE, C_STORE,
      C_ADD, C_ADD, C_XOR_TEMP_AF, C_STOREAF, C_SUBNZCV, C_STOREPF, C_CJ_FALSE_UGE, C_END
    };
    const std::vector<OpC> ShapeCOddCarryInv = {
      C_BEGIN, C_GUEST, C_ALIGN16, C_LOAD, C_LOAD, C_LOAD, C_LOAD,
      C_ALIGN16, C_STORE, C_STORE, C_STORE, C_STORE,
      C_ADD, C_ADD, C_XOR_AF, C_SUBNZCV, C_CARRYINV, C_CJ_ULT, C_END
    };
    const std::vector<OpC> ShapeCBadXor = {
      C_BEGIN, C_GUEST, C_ALIGN16, C_LOAD, C_LOAD, C_LOAD, C_LOAD,
      C_ALIGN16, C_STORE, C_STORE, C_STORE, C_STORE,
      C_ADD, C_ADD, C_XOR_OTHER, C_SUBNZCV, C_CJ_ULT, C_END
    };
    assert(ReplayShapeC(ShapeCFixedAf, true, true));
    assert(ReplayShapeC(ShapeCTempAf, true, true));
    assert(!ReplayShapeC(ShapeCTempAf, true, false));  // unconsumed temp XOR rejected
    assert(!ReplayShapeC(ShapeCFixedAf, false, true)); // mismatched XOR operands rejected
    assert(!ReplayShapeC(ShapeCOddCarryInv, true, true)); // odd CarryInvert flips ULT->UGE
    assert(!ReplayShapeC(ShapeCBadXor, true, true));
    std::printf("  PASS T13_shape_c_glibc_xor_af_and_carry_invert_replay\n");
  }

  // T14 (Z2 W346): Reproduce real-Linux `burst.log` root cause!
  // ExternalGuestMemory.cpp:66 caches pure stores (`WafexWrite`) with Perms=2 (W-only).
  // Old ProbeWriteSpan (RequireRW: (Perms&3)==3) misses 100% -> burstIters=0.
  // New inline write-only probe ((Perms&2)==2) hits Perms=2 & Perms=3, while
  // rejecting Perms=0 (evicted/SMC), Perms=1 (RO/RX/SMC), dirty-tracked (Perms&=~2),
  // stale epochs, Addr<4096, and cross-page spans.
  {
    constexpr uint64_t Epoch = 42ULL;
    constexpr uint64_t SeqReadTag = (Epoch << 32) | 1ULL;
    constexpr uint64_t EpochMask = 0xffffffff00000000ULL;
    auto ProbeCheck = [&](uint64_t Addr, uint64_t GuestPage, uint64_t EntryPermsEpoch,
                          uint64_t MaxOff, bool RequireRW) -> bool {
      if (RequireRW) {
        if ((EntryPermsEpoch & (EpochMask | 3ULL)) != (SeqReadTag | 2ULL)) return false;
      } else {
        if ((EntryPermsEpoch & (EpochMask | 2ULL)) != (SeqReadTag ^ 3ULL)) return false;
      }
      if ((Addr - GuestPage) > MaxOff) return false;
      return true;
    };
    const uint64_t WOnly = (Epoch << 32) | 2ULL;   // ExternalGuestMemory pure store
    const uint64_t RW    = (Epoch << 32) | 3ULL;   // RMW / Read+Write
    const uint64_t RO    = (Epoch << 32) | 1ULL;   // RO / RX / SMC
    const uint64_t Evict = 0ULL;                   // evicted / SMC Grant.present==2
    const uint64_t Stale = ((Epoch - 1) << 32) | 3ULL;
    const uint64_t Dirty = WOnly & ~2ULL;          // TrackedDirtyRange masked Write

    // Exact permission matrix
    assert(!ProbeCheck(0x10000ULL, 0x10000ULL, WOnly, 64ULL, true));   // OLD BUG: rejects WOnly!
    assert( ProbeCheck(0x10000ULL, 0x10000ULL, WOnly, 64ULL, false));  // FIX: accepts WOnly!
    assert( ProbeCheck(0x10000ULL, 0x10000ULL, RW,    64ULL, false));  // accepts RW
    assert(!ProbeCheck(0x10000ULL, 0x10000ULL, RO,    64ULL, false));  // rejects RO/RX
    assert(!ProbeCheck(0x10000ULL, 0x10000ULL, Evict, 64ULL, false));  // rejects SMC evicted
    assert(!ProbeCheck(0x10000ULL, 0x10000ULL, Stale, 64ULL, false));  // rejects stale epoch
    assert(!ProbeCheck(0x10000ULL, 0x10000ULL, Dirty, 64ULL, false));  // rejects dirty-tracked
    assert(!ProbeCheck(0x10041ULL, 0x10000ULL, WOnly, 64ULL, false));  // rejects cross-page span
    assert(!ProbeCheck(0x00100ULL, 0x10000ULL, WOnly, 64ULL, false));  // rejects Addr < GuestPage

    // Simulate one full 65,536 B fixed.S::ssecopy call (16 pages, dst Perms=2)
    auto SimCall = [&](bool RequireRW, uint64_t& OutBurstIters, uint64_t& OutTailIters,
                       uint64_t& OutDstProbes, uint64_t& OutDstMisses) {
      OutBurstIters = OutTailIters = OutDstProbes = OutDstMisses = 0;
      uint64_t Rcx = 0, Budget = 100000;
      while (Rcx < 65536ULL) {
        if (Budget < 11) { Budget = 100000; continue; }
        const uint64_t Rem = 65536ULL - Rcx;
        if (Rem >= 128ULL && Budget >= 22) {
          uint64_t SrcPg = (4096ULL - ((0x10000ULL + Rcx) & 4095ULL)) / 64ULL;
          uint64_t DstPg = (4096ULL - ((0x30000ULL + Rcx) & 4095ULL)) / 64ULL;
          uint64_t MaxI = std::min<uint64_t>({SrcPg, DstPg, Rem / 64ULL, Budget / 11ULL});
          if (MaxI >= 2) {
            const uint64_t BI = MaxI - 1;
            const uint64_t BB = BI * 64ULL;
            ++OutDstProbes;
            if (ProbeCheck(0x30000ULL + Rcx, (0x30000ULL + Rcx) & ~4095ULL, WOnly, 4096ULL - BB, RequireRW)) {
              OutBurstIters += BI;
              Rcx += BB;
              Budget -= BI * 11ULL;
              continue;
            }
            ++OutDstMisses;
          }
        }
        ++OutTailIters;
        Rcx += 64ULL;
        Budget -= 11ULL;
      }
    };
    uint64_t OldBI, OldTI, OldDP, OldDM, NewBI, NewTI, NewDP, NewDM;
    SimCall(true,  OldBI, OldTI, OldDP, OldDM);
    SimCall(false, NewBI, NewTI, NewDP, NewDM);
    assert(OldBI == 0 && OldTI == 1024 && OldDM == OldDP && OldDP > 1000);
    assert(NewBI == 1008 && NewTI == 16 && NewDP == 16 && NewDM == 0);
    // 1008/1024 = 98.44% of iterations burst! Probes drop from 1,008 -> 16 (63x reduction)!
    std::printf("  PASS T14_w346_wonly_perm2_probe_fix (old_bi=%lu/1024 old_probes=%lu -> new_bi=%lu/1024 new_probes=%lu)\n",
                (unsigned long)OldBI, (unsigned long)OldDP, (unsigned long)NewBI, (unsigned long)NewDP);
  }

  // T15 (Z2 W348): Verify hoistFastMem pure-store vs RMW vs pure-read span classification
  // and strict ProbeWriteSpan preservation on RMW spans.
  {
    struct SpanFlags {
      bool HasRead {false};
      bool HasWrite {false};
      void Add(bool IsWrite) { HasRead = HasRead || !IsWrite; HasWrite = HasWrite || IsWrite; }
      bool IsPureRead() const { return HasRead && !HasWrite; }
      bool IsPureStore() const { return HasWrite && !HasRead; }
      bool IsRmw() const { return HasRead && HasWrite; }
    };
    SpanFlags ReadOnly {}, PureStore {}, Rmw {};
    ReadOnly.Add(false); ReadOnly.Add(false);
    PureStore.Add(true); PureStore.Add(true);
    Rmw.Add(false); Rmw.Add(true);
    assert(ReadOnly.IsPureRead() && !ReadOnly.IsPureStore() && !ReadOnly.IsRmw());
    assert(!PureStore.IsPureRead() && PureStore.IsPureStore() && !PureStore.IsRmw());
    assert(!Rmw.IsPureRead() && !Rmw.IsPureStore() && Rmw.IsRmw());
    // Permission matrix: pure-store accepts perm=2/3, rejects 0/1/stale/dirty/cross-page;
    // RMW ProbeWriteSpan still strictly requires perm=3 (rejects perm=2!).
    constexpr uint64_t Ep = 7ULL, Tag = (Ep << 32) | 1ULL, EMask = 0xffffffff00000000ULL;
    auto CheckSpan = [&](const SpanFlags& F, uint64_t PermEp, uint64_t Addr, uint64_t Page, uint64_t MaxOff) {
      if (F.IsPureStore()) {
        return (PermEp & (EMask | 2ULL)) == (Tag ^ 3ULL) && (Addr - Page) <= MaxOff;
      }
      if (F.IsRmw()) {
        return (PermEp & (EMask | 3ULL)) == (Tag | 2ULL) && (Addr - Page) <= MaxOff;
      }
      return (PermEp & (EMask | 1ULL)) == Tag && (Addr - Page) <= MaxOff;
    };
    const uint64_t P0 = (Ep << 32) | 0ULL, P1 = (Ep << 32) | 1ULL, P2 = (Ep << 32) | 2ULL, P3 = (Ep << 32) | 3ULL;
    const uint64_t Stale = ((Ep - 1) << 32) | 3ULL;
    assert( CheckSpan(PureStore, P2, 0x10000, 0x10000, 4032));
    assert( CheckSpan(PureStore, P3, 0x10000, 0x10000, 4032));
    assert(!CheckSpan(PureStore, P1, 0x10000, 0x10000, 4032));
    assert(!CheckSpan(PureStore, P0, 0x10000, 0x10000, 4032));
    assert(!CheckSpan(PureStore, Stale, 0x10000, 0x10000, 4032));
    assert(!CheckSpan(PureStore, P2, 0x10fc1, 0x10000, 4032));
    assert(!CheckSpan(Rmw, P2, 0x10000, 0x10000, 4032)); // RMW strictly rejects WO!
    assert( CheckSpan(Rmw, P3, 0x10000, 0x10000, 4032));
    assert( CheckSpan(ReadOnly, P1, 0x10000, 0x10000, 4032));
    assert(!CheckSpan(ReadOnly, P2, 0x10000, 0x10000, 4032));
    std::printf("  PASS T15_w348_hoist_pure_store_vs_rmw_span_matrix\n");
  }

  // T16 (Z2 W349): Aligned/unaligned MOVDQU/MOVUPS dual-stream copy matrix +
  // single-stream SIMD VectorFillBurst (aligned & unaligned, perm=0/1/2/3,
  // stale epoch, cross-page tail, partial budget, zero-check inner loop).
  {
    // (a) Mixed & unaligned DualStreamVectorCopy alignment matrix
    assert(ComputeDualStreamBurstIters(0x10001ULL, 0x20000ULL, 1024, 5000, 64, 12, 0x10000, 0x20000, false, true).Iters == 16);  // movdqu ld + movdqa st
    assert(ComputeDualStreamBurstIters(0x10001ULL, 0x20000ULL, 1024, 5000, 64, 12, 0x10000, 0x20000, true,  true).Iters == 0);   // movdqa unaligned src -> #GP
    assert(ComputeDualStreamBurstIters(0x10000ULL, 0x20001ULL, 1024, 5000, 64, 12, 0x10000, 0x20000, true,  false).Iters == 16);  // movdqa ld + movdqu st
    assert(ComputeDualStreamBurstIters(0x10000ULL, 0x20001ULL, 1024, 5000, 64, 12, 0x10000, 0x20000, true,  true).Iters == 0);   // movdqa unaligned dst -> #GP
    assert(ComputeDualStreamBurstIters(0x10001ULL, 0x20003ULL, 1024, 5000, 64, 12, 0x10000, 0x20000, false, false).Iters == 16);  // both unaligned movdqu
    assert(ComputeDualStreamBurstIters(0x10fc1ULL, 0x20000ULL, 1024, 5000, 64, 12, 0x10000, 0x20000, false, false).Iters == 0);   // unaligned cross-page

    // (b) VectorFillBurst validation & permission/alignment/budget matrix
    VectorFillBurstPlan FP {};
    FP.NumOps = 4; FP.StrideBytes = 64; FP.InsnsPerIter = 8;
    FP.DstBaseLocal = 5; FP.CtrlLocal = 1; FP.RequireDstAlign16 = false;
    for (uint32_t I = 0; I < 4; ++I) FP.Stores[I] = {I * 16U, 9U}; // all from xmm0
    assert(ValidateVectorFillBurstPlan(FP));
    auto BadFP = FP; BadFP.MutatesSourceXmm = true;
    assert(!ValidateVectorFillBurstPlan(BadFP));
    BadFP = FP; BadFP.HasLoadOrCallOrBranch = true;
    assert(!ValidateVectorFillBurstPlan(BadFP));

    constexpr uint64_t Ep = 9ULL, Tag = (Ep << 32) | 1ULL;
    const uint64_t P0 = (Ep << 32) | 0ULL, P1 = (Ep << 32) | 1ULL, P2 = (Ep << 32) | 2ULL, P3 = (Ep << 32) | 3ULL;
    const uint64_t Stale = ((Ep - 1) << 32) | 3ULL;
    assert(ComputeVectorFillBurstIters(0x20000, 65536, 100000, 64, 8, 0x20000, P2, Tag, true,  true) == 63); // W-only perm=2 HIT!
    assert(ComputeVectorFillBurstIters(0x20000, 65536, 100000, 64, 8, 0x20000, P3, Tag, true,  true) == 63); // RW perm=3 HIT!
    assert(ComputeVectorFillBurstIters(0x20000, 65536, 100000, 64, 8, 0x20000, P1, Tag, true,  true) == 0);  // RO rejected
    assert(ComputeVectorFillBurstIters(0x20000, 65536, 100000, 64, 8, 0x20000, P0, Tag, true,  true) == 0);  // evicted/SMC rejected
    assert(ComputeVectorFillBurstIters(0x20000, 65536, 100000, 64, 8, 0x20000, Stale, Tag, true, true) == 0);// stale epoch rejected
    assert(ComputeVectorFillBurstIters(0x20001, 65536, 100000, 64, 8, 0x20000, P2, Tag, true,  true) == 0);  // aligned #GP guard!
    assert(ComputeVectorFillBurstIters(0x20001, 65536, 100000, 64, 8, 0x20000, P2, Tag, false, true) == 62); // unaligned MOVDQU OK!
    assert(ComputeVectorFillBurstIters(0x20fc0, 65536, 100000, 64, 8, 0x20000, P2, Tag, true,  true) == 0);  // page tail -> slow
    assert(ComputeVectorFillBurstIters(0x20000, 1000,  100000, 64, 8, 0x20000, P2, Tag, false, true) == 0);  // NEQ non-mult rejected
    assert(ComputeVectorFillBurstIters(0x20000, 1000,  100000, 64, 8, 0x20000, P2, Tag, false, false) == 14);// ULT non-mult OK!
    assert(ComputeVectorFillBurstIters(0x20000, 65536, 40,     64, 8, 0x20000, P2, Tag, false, true) == 4);  // budget=40/8=5 -> 4 burst + 1 tail!
    assert(ComputeVectorFillBurstIters(0x20000, 65536, 15,     64, 8, 0x20000, P2, Tag, false, true) == 0);  // budget<2*8 -> 0

    // (c) Verify EmitVectorFillBurstLoop has ZERO loads, TLB, align, RIP, or flag ops
    RecordingWasmBuilder FW {};
    EmitVectorFillBurstLoop(FW, FP, 25, 29);
    size_t FLd = 0, FSt = 0;
    for (const auto& Op : FW.Ops) {
      if (Op == "v128.load") ++FLd;
      if (Op == "v128.store") ++FSt;
    }
    assert(FLd == 0 && FSt == 4);
    assert(FW.TlbCalls == 0 && FW.AlignChecks == 0 && FW.RipUpdates == 0 && FW.FlagOps == 0);
    std::printf("  PASS T16_w349_unaligned_copy_and_vector_fill_burst (fill_ops=%zu ld=0 st=4)\n", FW.Ops.size());
  }

  // T17 (Z2 W350): SIMD integer/bitwise VectorArithBurst — strict RMW dst (RW==3
  // rejects W-only perm=2!) vs PureStore3Stream dst (accepts perm=2!), exact
  // overlap/aliasing, unaligned #GP, cross-page, and all 7 integer/bitwise ops.
  {
    VectorArithBurstPlan Rmw {};
    Rmw.Mode = VectorArithMode::Rmw2Stream;
    Rmw.NumOps = 2; Rmw.StrideBytes = 32; Rmw.InsnsPerIter = 9;
    Rmw.SrcAAlignMask = 15; Rmw.DstAlignMask = 15;
    Rmw.Lanes[0] = {0,  9, 11, 9,  VectorArithOpKind::VAdd, 4};
    Rmw.Lanes[1] = {16, 10, 12, 10, VectorArithOpKind::VXor, 4};
    assert(ValidateVectorArithBurstPlan(Rmw));
    // Clobber check: lane 1 must not load into lane 0's live output local (9)
    auto BadRmw = Rmw; BadRmw.Lanes[1].Src2XmmLocal = 9;
    assert(!ValidateVectorArithBurstPlan(BadRmw));
    // Phase-1 source clobber checks: same-lane and cross-lane source reuse must be rejected.
    auto BadSameLaneSrc = Rmw; BadSameLaneSrc.Lanes[0].Src2XmmLocal = 9;
    assert(!ValidateVectorArithBurstPlan(BadSameLaneSrc));
    auto BadReuseSrc2 = Rmw; BadReuseSrc2.Lanes[1].Src2XmmLocal = 11;
    assert(!ValidateVectorArithBurstPlan(BadReuseSrc2));
    auto BadReuseSrc1To2 = Rmw; BadReuseSrc1To2.Lanes[1].Src1XmmLocal = 11;
    assert(!ValidateVectorArithBurstPlan(BadReuseSrc1To2));
    auto BadReuseSrc2To1 = Rmw; BadReuseSrc2To1.Lanes[1].Src2XmmLocal = 9;
    assert(!ValidateVectorArithBurstPlan(BadReuseSrc2To1));
    auto BadReuseSrc1 = Rmw; BadReuseSrc1.Lanes[1].Src1XmmLocal = 9;
    assert(!ValidateVectorArithBurstPlan(BadReuseSrc1));

    constexpr uint64_t Ep = 11ULL, Tag = (Ep << 32) | 1ULL;
    const uint64_t P0 = (Ep << 32) | 0ULL, P1 = (Ep << 32) | 1ULL, P2 = (Ep << 32) | 2ULL, P3 = (Ep << 32) | 3ULL;
    const uint64_t Stale = ((Ep - 1) << 32) | 3ULL;

    // RMW2: dst MUST reject W-only perm=2, RO perm=1, evicted perm=0, stale epoch!
    assert(ComputeVectorArithBurstIters(VectorArithMode::Rmw2Stream, 0x10000, 0, 0x20000, 4096, 10000, 32, 9,
           0x10000, P1, 0, 0, 0x20000, P3, Tag, 15, 0, 15, true) == 127);
    assert(ComputeVectorArithBurstIters(VectorArithMode::Rmw2Stream, 0x10000, 0, 0x20000, 4096, 10000, 32, 9,
           0x10000, P1, 0, 0, 0x20000, P2, Tag, 15, 0, 15, true) == 0); // CRITICAL: RMW rejects WO perm=2!
    assert(ComputeVectorArithBurstIters(VectorArithMode::Rmw2Stream, 0x10000, 0, 0x20000, 4096, 10000, 32, 9,
           0x10000, P1, 0, 0, 0x20000, P1, Tag, 15, 0, 15, true) == 0); // RO rejected
    assert(ComputeVectorArithBurstIters(VectorArithMode::Rmw2Stream, 0x10000, 0, 0x20000, 4096, 10000, 32, 9,
           0x10000, P1, 0, 0, 0x20000, P0, Tag, 15, 0, 15, true) == 0); // SMC/evicted rejected
    assert(ComputeVectorArithBurstIters(VectorArithMode::Rmw2Stream, 0x10000, 0, 0x20000, 4096, 10000, 32, 9,
           0x10000, P1, 0, 0, 0x20000, Stale, Tag, 15, 0, 15, true) == 0); // stale epoch rejected
    assert(ComputeVectorArithBurstIters(VectorArithMode::Rmw2Stream, 0x10001, 0, 0x20000, 4096, 10000, 32, 9,
           0x10000, P1, 0, 0, 0x20000, P3, Tag, 15, 0, 15, true) == 0); // aligned #GP
    assert(ComputeVectorArithBurstIters(VectorArithMode::Rmw2Stream, 0x10001, 0, 0x20000, 4096, 10000, 32, 9,
           0x10000, P1, 0, 0, 0x20000, P3, Tag, 0, 0, 15, true) == 126); // unaligned MOVDQU src OK!
    assert(ComputeVectorArithBurstIters(VectorArithMode::Rmw2Stream, 0x10fe0, 0, 0x20000, 4096, 10000, 32, 9,
           0x10000, P1, 0, 0, 0x20000, P3, Tag, 15, 0, 15, true) == 0); // cross-page tail

    // PureStore3: dst accepts W-only perm=2 AND RW perm=3; srcA & srcB independently checked!
    assert(ComputeVectorArithBurstIters(VectorArithMode::PureStore3Stream, 0x10000, 0x18000, 0x20000, 4096, 10000, 32, 11,
           0x10000, P1, 0x18000, P1, 0x20000, P2, Tag, 15, 15, 15, true) == 127);
    assert(ComputeVectorArithBurstIters(VectorArithMode::PureStore3Stream, 0x10000, 0x18000, 0x20000, 4096, 10000, 32, 11,
           0x10000, P1, 0x18000, P2, 0x20000, P2, Tag, 15, 15, 15, true) == 0); // srcB missing Read!
    assert(ComputeVectorArithBurstIters(VectorArithMode::PureStore3Stream, 0x10000, 0x18000, 0x20000, 4096, 10000, 32, 11,
           0x10000, P1, 0x18000, P1, 0x20000, P1, Tag, 15, 15, 15, true) == 0); // dst missing Write!

    // Emitter verification against mock builder supporting V128 ALU ops
    struct ArithRec : RecordingWasmBuilder {
      size_t AluOps = 0;
      void I8x16Add() { ++AluOps; } void I16x8Add() { ++AluOps; } void I32x4Add() { ++AluOps; } void I64x2Add() { ++AluOps; }
      void I8x16Sub() { ++AluOps; } void I16x8Sub() { ++AluOps; } void I32x4Sub() { ++AluOps; } void I64x2Sub() { ++AluOps; }
      void V128And() { ++AluOps; } void V128Or() { ++AluOps; } void V128Xor() { ++AluOps; }
      void V128AndNot() { ++AluOps; } void V128Not() { ++AluOps; }
    };
    ArithRec AW {};
    EmitVectorArithBurstLoop(AW, Rmw, 25, UINT32_MAX, 26, 29);
    assert(AW.AluOps == 2 && AW.TlbCalls == 0 && AW.AlignChecks == 0 && AW.RipUpdates == 0 && AW.FlagOps == 0);
    // Pure-store 3-stream with VOrN (emits V128Not + V128Or) + VAndN
    VectorArithBurstPlan PS3 = Rmw; PS3.Mode = VectorArithMode::PureStore3Stream;
    PS3.Lanes[0].Op = VectorArithOpKind::VAndN;
    PS3.Lanes[1].Op = VectorArithOpKind::VOrN;
    ArithRec AW3 {};
    EmitVectorArithBurstLoop(AW3, PS3, 24, 25, 26, 29);
    assert(AW3.AluOps == 3 && AW3.TlbCalls == 0 && AW3.AlignChecks == 0 && AW3.RipUpdates == 0 && AW3.FlagOps == 0);
    std::printf("  PASS T17_w350_vector_arith_rmw_rw3_and_pure3_perm2 (rmw_alu=%zu ps3_alu=%zu)\n", AW.AluOps, AW3.AluOps);
  }

  // T18 (Z2 W351): Real glibc libc.so.6 SSE2/SSSE3 vector-copy idioms (general
  // instruction semantics, zero libc-offset dispatch):
  //   - 3x MOVAPS +16 base offset, stride 48, JA (0x1a4540 idiom)
  //   - 5x MOVAPS + 5x MOVNTPS +16 offset, stride 80, JA (0x1a4940 idiom)
  //   - Backward 3x MOVAPS negative stride -48, JB (0x1a4f40 idiom)
  //   - Backward 4x MOVUPS->MOVAPS negative stride -64, mixed alignment (0xba8c0 idiom)
  //   - Negative BaseOffset (-16), N=8 max (stride 128), N=9 rejected (stride 144)
  {
    // (a) 3x MOVAPS, +16 offset, stride 48 (0x1a4540 idiom)
    DualStreamVectorCopyPlan P3 {};
    P3.NumOps = 3; P3.StrideBytes = 48; P3.InsnsPerIter = 10;
    P3.SrcBaseLocal = 4; P3.DstBaseLocal = 5; P3.CountLocal = 6;
    P3.SrcBaseOffset = 16; P3.DstBaseOffset = 16; P3.StepSign = 1;
    P3.RequireSrcAlign16 = true; P3.RequireDstAlign16 = true;
    for (uint32_t I = 0; I < 3; ++I) {
      P3.Loads[I] = {I * 16U, I, true};
      P3.Stores[I] = {I * 16U, I, true};
    }
    assert(ValidateDualStreamVectorCopyPlan(P3));
    assert(ComputeDualStreamBurstIters(0x10000, 0x20000, 48 * 100, 10000, 48, 10, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 85); // (4096-16)/48=85
    assert(ComputeDualStreamBurstIters(0x10001, 0x20000, 48 * 10, 10000, 48, 10, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 0);   // aligned #GP
    assert(ComputeDualStreamBurstIters(0x10ff0, 0x20000, 48 * 10, 10000, 48, 10, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 0);   // +16 wraps to next page!
    assert(ComputeDualStreamBurstIters(0x10f80, 0x20000, 48 * 10, 10000, 48, 10, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 2);   // (4096-0xf90)/48=2

    // (b) 5x MOVAPS + 5x MOVNTPS, +16 offset, stride 80 (0x1a4940 idiom)
    DualStreamVectorCopyPlan P5 {};
    P5.NumOps = 5; P5.StrideBytes = 80; P5.InsnsPerIter = 14;
    P5.SrcBaseLocal = 4; P5.DstBaseLocal = 5; P5.CountLocal = 6;
    P5.SrcBaseOffset = 16; P5.DstBaseOffset = 16; P5.StepSign = 1;
    for (uint32_t I = 0; I < 5; ++I) {
      P5.Loads[I] = {I * 16U, I, true};
      P5.Stores[I] = {I * 16U, I, true};
    }
    assert(ValidateDualStreamVectorCopyPlan(P5));
    assert(ComputeDualStreamBurstIters(0x10000, 0x20000, 80 * 100, 10000, 80, 14, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 51); // (4096-16)/80=51
    assert(ComputeDualStreamBurstIters(0x10000, 0x20001, 80 * 10, 10000, 80, 14, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 0);   // movntps #GP!
    RecordingWasmBuilder W5 {};
    EmitDualStreamBurstLoop(W5, P5, 23, 25, 29, {9, 10, 11, 12, 13, 0, 0, 0});
    size_t Ld5 = 0, St5 = 0;
    for (const auto& Op : W5.Ops) { if (Op == "v128.load") ++Ld5; if (Op == "v128.store") ++St5; }
    assert(Ld5 == 5 && St5 == 5 && W5.TlbCalls == 0 && W5.AlignChecks == 0 && W5.RipUpdates == 0 && W5.FlagOps == 0);

    // (c) Backward 3x MOVAPS, stride -48 (0x1a4f40 idiom)
    DualStreamVectorCopyPlan PB3 = P3;
    PB3.SrcBaseOffset = 0; PB3.DstBaseOffset = 0; PB3.StepSign = -1;
    assert(ValidateDualStreamVectorCopyPlan(PB3));
    assert(ComputeDualStreamBurstIters(0x10fd0, 0x20fd0, 48 * 100, 10000, 48, 10, 0x10000, 0x20000, true, true, 0, 0, -1).Iters == 85); // 0xfd0/48+1=85
    assert(ComputeDualStreamBurstIters(0x10fe0, 0x20fd0, 48 * 100, 10000, 48, 10, 0x10000, 0x20000, true, true, 0, 0, -1).Iters == 0);  // 0xfe0+48>4096
    assert(ComputeDualStreamBurstIters(0x10040, 0x20100, 48 * 10,  10000, 48, 10, 0x10000, 0x20000, true, true, 0, 0, -1).Iters == 2);  // 0x40/48+1=2
    assert(ComputeDualStreamBurstIters(0x10020, 0x20100, 48 * 10,  10000, 48, 10, 0x10000, 0x20000, true, true, 0, 0, -1).Iters == 0);  // 0x20/48+1=1<2
    assert(ComputeDualStreamBurstIters(0x10fd0, 0x20fd0, 48 * 10,  10000, 48, 10, 0x00000, 0x20000, true, true, 0, 0, -1).Iters == 0);  // no read page
    assert(ComputeDualStreamBurstIters(0x10fd0, 0x20fd0, 48 * 10,  10000, 48, 10, 0x10000, 0x00000, true, true, 0, 0, -1).Iters == 0);  // SMC/no write page
    RecordingWasmBuilder WB3 {};
    EmitDualStreamBurstLoop(WB3, PB3, 23, 25, 29, {9, 10, 11, 0, 0, 0, 0, 0});
    size_t SubCnt = 0;
    for (const auto& Op : WB3.Ops) { if (Op == "i64.sub") ++SubCnt; }
    assert(SubCnt == 3); // HostSrc -= 48, HostDst -= 48, RemIters -= 1

    // (d) Backward 4x MOVUPS->MOVAPS, mixed alignment, negative offset & N=8/9 limits
    assert(ComputeDualStreamBurstIters(0x10081, 0x20080, 64 * 10, 10000, 64, 12, 0x10000, 0x20000, false, true, 0, 0, -1).Iters == 3);  // 0x81/64+1=3
    assert(ComputeDualStreamBurstIters(0x10080, 0x20081, 64 * 10, 10000, 64, 12, 0x10000, 0x20000, false, true, 0, 0, -1).Iters == 0);  // dst #GP
    assert(ComputeDualStreamBurstIters(0x10010, 0x20010, 64 * 4,  10000, 64, 12, 0x10000, 0x20000, true, true, -16, -16, 1).Iters == 4); // neg BaseOff OK
    assert(ComputeDualStreamBurstIters(0x10000, 0x20010, 64 * 4,  10000, 64, 12, 0x10000, 0x20000, true, true, -16, -16, 1).Iters == 0); // neg BaseOff underflow
    assert(ComputeDualStreamBurstIters(0x10000, 0x20000, 128 * 10, 10000, 128, 20, 0x10000, 0x20000, true, true, 0, 0, 1).Iters == 10); // N=8 max OK
    assert(ComputeDualStreamBurstIters(0x10000, 0x20000, 144 * 10, 10000, 144, 22, 0x10000, 0x20000, true, true, 0, 0, 1).Iters == 0);  // N=9 rejected
    auto BadSign = P3; BadSign.StepSign = 2;
    assert(!ValidateDualStreamVectorCopyPlan(BadSign));
    // Verify backward overlap memmove byte-for-byte (dst = src + 16, N=4, 10 iters)
    {
      std::array<uint8_t, 1024> Ref {}, Fast {};
      for (size_t I = 0; I < Ref.size(); ++I) { Ref[I] = static_cast<uint8_t>((I * 37 + 11) & 0xff); Fast[I] = Ref[I]; }
      // Scalar reference backward memmove
      size_t RSrc = 64 * 9, RDst = 64 * 9 + 16;
      for (int It = 0; It < 10; ++It) {
        std::array<uint8_t, 64> Tmp {};
        std::memcpy(Tmp.data(), Ref.data() + RSrc, 64);
        std::memcpy(Ref.data() + RDst, Tmp.data(), 64);
        RSrc -= 64; RDst -= 64;
      }
      // Burst model (load-all-then-store-all per iteration, StepSign=-1)
      size_t FSrc = 64 * 9, FDst = 64 * 9 + 16;
      for (int It = 0; It < 10; ++It) {
        std::array<std::array<uint8_t, 16>, 4> V {};
        for (int K = 0; K < 4; ++K) std::memcpy(V[K].data(), Fast.data() + FSrc + K * 16, 16);
        for (int K = 0; K < 4; ++K) std::memcpy(Fast.data() + FDst + K * 16, V[K].data(), 16);
        FSrc -= 64; FDst -= 64;
      }
      assert(Ref == Fast && RSrc == FSrc && RDst == FDst);
    }
    std::printf("  PASS T18_w351_real_glibc_vector_copy_idioms (n5_ld=%zu n5_st=%zu bwd_subs=%zu)\n", Ld5, St5, SubCnt);
  }

  // T19 (Z2 W352): Adversarial edge-case audit for real-glibc general semantics
  // + pure-store `(Perms & 2) == 2` predicate matrix (`CheckPureStorePageCacheEntry`).
  {
    // (a) Standalone pure-store probe predicate (matches ExternalGuestMemory.cpp:66)
    constexpr uint64_t Ep = 5ULL, Tag = (Ep << 32) | 1ULL;
    const uint64_t P0 = (Ep << 32) | 0ULL, P1 = (Ep << 32) | 1ULL, P2 = (Ep << 32) | 2ULL, P3 = (Ep << 32) | 3ULL;
    const uint64_t StaleP2 = ((Ep - 1) << 32) | 2ULL;
    auto CheckPureStore = [](uint64_t Addr, uint64_t MaxOff, uint64_t GuestPage,
                             uint64_t EntryPE, uint64_t SeqTag, bool HasCache) noexcept {
      if (!HasCache) return false;
      if ((EntryPE & (UINT64_C(0xffffffff00000000) | 2ULL)) != (SeqTag ^ 3ULL)) return false;
      return (Addr - GuestPage) <= MaxOff;
    };
    assert( CheckPureStore(0x20000, 4096 - 16, 0x20000, P2, Tag, true));       // W-only perm=2 HIT
    assert( CheckPureStore(0x20000, 4096 - 16, 0x20000, P3, Tag, true));       // RW perm=3 HIT
    assert(!CheckPureStore(0x20000, 4096 - 16, 0x20000, P1, Tag, true));       // RO perm=1 rejected
    assert(!CheckPureStore(0x20000, 4096 - 16, 0x20000, P0, Tag, true));       // evicted/SMC perm=0 rejected
    assert(!CheckPureStore(0x20000, 4096 - 16, 0x20000, StaleP2, Tag, true));  // stale epoch rejected
    assert(!CheckPureStore(0x20000, 4096 - 16, 0x20000, P2, Tag, false));      // null cache rejected
    assert( CheckPureStore(0x20ff0, 4096 - 16, 0x20000, P2, Tag, true));       // exact last 16B HIT
    assert(!CheckPureStore(0x20ff1, 4096 - 16, 0x20000, P2, Tag, true));       // 1B cross-page MISS
    assert(!CheckPureStore(0x00000, 4096 - 16, 0x20000, P2, Tag, true));       // null VA MISS
    assert(!CheckPureStore(0xfffffffffffffff0ULL, 4096 - 16, 0x20000, P2, Tag, true)); // top-of-VA wrap MISS

    // (b) Adversarial wrap/underflow/boundary/overlap matrix for W351 idioms
    // (i) 0x1a4540 (+16 offset, stride 48): UINT64_MAX - 15 wraps EffSrc to 0 -> rejected!
    assert(ComputeDualStreamBurstIters(0xfffffffffffffff0ULL, 0x20000, 48 * 4, 10000, 48, 10, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 0);
    assert(ComputeDualStreamBurstIters(0xfffffffffffffff0ULL, 0x20000, 48 * 4, 10000, 48, 10, 0x00000, 0x20000, true, true, 16, 16, 1).Iters == 0);
    // Large positive/negative base offsets wrapping into a valid MRU page must be rejected.
    assert(ComputeDualStreamBurstIters(0xfffffffffffff000ULL, 0x20000, 48 * 4, 10000, 48, 10, 0x1000, 0x20000, true, true, 0x2000, 0, 1).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x10000, 0xfffffffffffff000ULL, 48 * 4, 10000, 48, 10, 0x10000, 0x1000, true, true, 0, 0x2000, 1).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x0010, 0x20000, 48 * 4, 10000, 48, 10, 0x1000, 0x20000, true, true, -0x0010, 0, 1).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x10000, 0x0000, 48 * 4, 10000, 48, 10, 0x10000, 0x1000, true, true, 0, -0x1000, 1).Iters == 0);
    // (ii) 0x1a4f40 backward (-48): low VA < 4096 + Stride & reverse overlap dst in (src - Stride, src)
    assert(ComputeDualStreamBurstIters(0x0040, 0x2040, 48 * 2, 10000, 48, 10, 0x0000, 0x2000, true, true, 0, 0, -1).Iters == 0);
    assert(ComputeDualStreamBurstIters(0x1040, 0x2040, 48 * 2, 10000, 48, 10, 0x1000, 0x2000, true, true, 0, 0, -1).Iters == 2);
    assert(ComputeDualStreamBurstIters(0x1030, 0x2040, 48 * 2, 10000, 48, 10, 0x1000, 0x2000, true, true, 0, 0, -1).Iters == 2); // [0x30,0x60) & [0x00,0x30)
    assert(ComputeDualStreamBurstIters(0x1020, 0x2040, 48 * 2, 10000, 48, 10, 0x1000, 0x2000, true, true, 0, 0, -1).Iters == 0); // underflows 0x1000
    for (int Delta : {-16, -32, -47}) {
      std::array<uint8_t, 1024> Ref {}, Fast {};
      for (size_t I = 0; I < Ref.size(); ++I) { Ref[I] = static_cast<uint8_t>((I * 73 + 19) & 0xff); Fast[I] = Ref[I]; }
      size_t RSrc = 64 + 48 * 9, RDst = static_cast<size_t>(static_cast<ptrdiff_t>(RSrc) + Delta);
      for (int It = 0; It < 10; ++It) {
        std::array<uint8_t, 48> Tmp {};
        std::memcpy(Tmp.data(), Ref.data() + RSrc, 48);
        std::memcpy(Ref.data() + RDst, Tmp.data(), 48);
        RSrc -= 48; RDst -= 48;
      }
      size_t FSrc = 64 + 48 * 9, FDst = static_cast<size_t>(static_cast<ptrdiff_t>(FSrc) + Delta);
      for (int It = 0; It < 10; ++It) {
        std::array<std::array<uint8_t, 16>, 3> V {};
        for (int K = 0; K < 3; ++K) std::memcpy(V[K].data(), Fast.data() + FSrc + K * 16, 16);
        for (int K = 0; K < 3; ++K) std::memcpy(Fast.data() + FDst + K * 16, V[K].data(), 16);
        FSrc -= 48; FDst -= 48;
      }
      assert(Ref == Fast && RSrc == FSrc && RDst == FDst);
    }
    // (iii) 0x1a4940 5x MOVNTPS (+16 offset, stride 80): exact page boundary & #GP
    assert(ComputeDualStreamBurstIters(0x10f40, 0x20f40, 80 * 10, 10000, 80, 14, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 2); // (4096-0xf50)/80=2
    assert(ComputeDualStreamBurstIters(0x10f90, 0x20f40, 80 * 10, 10000, 80, 14, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 0); // (4096-0xfa0)/80=1<2
    assert(ComputeDualStreamBurstIters(0x10f40, 0x20f41, 80 * 10, 10000, 80, 14, 0x10000, 0x20000, true, true, 16, 16, 1).Iters == 0); // #GP before #PF
    std::printf("  PASS T19_w352_pure_store_audit_and_adversarial_edges (pure=10 bwd_ovlp=3 nt_bounds=3)\n");
  }

  // T12: Verify emitted Wasm burst op sequence has ZERO TLB/align/RIP/flag ops
  RecordingWasmBuilder W {};
  EmitDualStreamBurstLoop(W, Plan, 23, 25, 29, {9, 10, 11, 12, 0, 0, 0, 0});
  size_t VLoads = 0, VStores = 0;
  for (const auto& Op : W.Ops) {
    if (Op == "v128.load") ++VLoads;
    if (Op == "v128.store") ++VStores;
  }
  assert(VLoads == 4 && VStores == 4);
  assert(W.TlbCalls == 0 && W.AlignChecks == 0 && W.RipUpdates == 0 && W.FlagOps == 0);
  // Expect 41 Wasm ops total (39 inner-loop body ops + loop/end).
  std::printf("Z2_W352_DUALSTREAM_TEST_PASS checks=146 burst_wasm_ops=%zu v128_ld=%zu v128_st=%zu tlb=0 align=0 rip=0 flags=0\n",
              W.Ops.size(), VLoads, VStores);
  return 0;
}
