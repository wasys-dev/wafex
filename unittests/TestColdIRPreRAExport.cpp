// SPDX-License-Identifier: MIT
#include "Interface/Core/Interpreter/ColdIRPreRAExport.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/fextl/memory.h>
#include <Common/HostFeatures.h>
#include <Interface/Context/Context.h>
#include <Interface/IR/IREmitter.h>
#include <Interface/IR/IntrusiveIRList.h>
#include <Interface/IR/PassManager.h>
#include "Interface/IR/WasmPasses.h"

extern "C" {
#include "Interface/Core/Interpreter/ColdIR2BExecute.h"
#include "Interface/Core/Runtime/SnapshotFrame.h"
}

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <sys/mman.h>
#include <vector>

namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
} // namespace FEX

#define CHECK(cond)                                                                       \
  do {                                                                                    \
    if (!(cond)) {                                                                        \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (0)

namespace {

void Wr64(uint8_t* P, uint64_t V) { std::memcpy(P, &V, 8u); }
uint64_t Rd64(const uint8_t* P) { uint64_t V = 0u; std::memcpy(&V, P, 8u); return V; }

struct SynthPreRAIR {
  std::vector<uint8_t> Data;
  std::vector<uint8_t> List;
  static size_t Align8(size_t V) { return (V + 7u) & ~size_t{7u}; }
  template<typename T>
  FEXCore::IR::OrderedNodeWrapper AppendOp(FEXCore::IR::IROps Op, FEXCore::IR::OpSize Size, T** OutOp) {
    const size_t Offset = Data.size();
    Data.resize(Offset + Align8(sizeof(T)), 0u);
    auto* H = reinterpret_cast<FEXCore::IR::IROp_Header*>(Data.data() + Offset);
    H->Op = Op;
    H->Size = Size;
    H->ElementSize = Size;
    const size_t NodeOff = List.size();
    List.resize(NodeOff + sizeof(FEXCore::IR::OrderedNode), 0u);
    auto* N = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + NodeOff);
    N->Header.Value.SetOffset(0u, static_cast<uint32_t>(Offset));
    *OutOp = reinterpret_cast<T*>(Data.data() + Offset);
    FEXCore::IR::OrderedNodeWrapper W;
    W.SetOffset(0u, static_cast<uint32_t>(NodeOff));
    return W;
  }
  void LinkNext(FEXCore::IR::OrderedNodeWrapper Prev, FEXCore::IR::OrderedNodeWrapper Next) {
    reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + Prev.NodeOffset)->Header.Next = Next;
  }
  FEXCore::IR::IRListView MakeView(FEXCore::IR::OrderedNodeWrapper HdrW,
                                   FEXCore::IR::OrderedNodeWrapper FirstCB,
                                   uint32_t BlockCount, bool PostRA) {
    auto* HdrN = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + HdrW.NodeOffset);
    auto* Hdr = reinterpret_cast<FEXCore::IR::IROp_IRHeader*>(Data.data() + HdrN->Header.Value.NodeOffset);
    Hdr->BlockCount = BlockCount;
    Hdr->PostRA = PostRA;
    Hdr->Blocks = FirstCB;
    return FEXCore::IR::IRListView(Data.data(), List.data(), Data.size(), List.size());
  }
};

struct PreRACaptureState {
  bool Active {false};
  bool Invoked {false};
  bool SawPostRA {true};
  Wafex::ColdIR::ColdIR2BExportInput Input {};
  Wafex::ColdIR::ColdIR2BExportResult Result {};
};

class CapturePreRAPass final : public FEXCore::IR::Pass {
public:
  explicit CapturePreRAPass(PreRACaptureState* State) : State_(State) {}
  void Run(FEXCore::IR::IREmitter* IREmit) override {
    if (!State_ || !State_->Active || !IREmit) return;
    const FEXCore::IR::IRListView View = IREmit->ViewIR();
    State_->Invoked = true;
    State_->SawPostRA = View.PostRA();
    State_->Result = Wafex::ColdIR::ExportPreRAToCIR3(View, State_->Input);
  }
private:
  PreRACaptureState* State_;
};

void RunCir3(const Wafex::ColdIR::ColdIR2BExportResult& Exp,
             uint64_t EntryRIP,
             const std::array<uint64_t, 16>& InGpr,
             std::array<uint64_t, 16>& OutGpr,
             WafexColdIR2BResult& ExecRes) {
  CHECK(Exp.Success);
  CHECK(Exp.Cir3Bytes.size() >= WAFEX_CIR3_HEADER_BYTES);
  CHECK(std::memcmp(Exp.Cir3Bytes.data(), "CIR3", 4u) == 0);
  uint8_t Frame[SnapshotFrameSize] {};
  Wr64(Frame + SnapshotRip, EntryRIP);
  for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, InGpr[i]);
  std::memset(&ExecRes, 0, sizeof(ExecRes));
  CHECK(WafexColdIR2BExecute(Frame, sizeof(Frame), Exp.Cir3Bytes.data(),
                             Exp.Cir3Bytes.size(), 16u, nullptr, &ExecRes) == 1);
  for (size_t i = 0; i < 16u; ++i) OutGpr[i] = Rd64(Frame + SnapshotGpr + i * 8u);
}

void TestSyntheticGuardsAndSeparation() {
  constexpr uint64_t kEntry = 0x400000ULL;
  constexpr uint64_t kTarget = 0x400020ULL;
  constexpr uint64_t kGprBase = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);

  auto MakeBase = [](SynthPreRAIR& B,
                     FEXCore::IR::OrderedNodeWrapper& HdrW,
                     FEXCore::IR::OrderedNodeWrapper& CBW,
                     FEXCore::IR::OrderedNodeWrapper& BeginW) {
    B.Data.reserve(8192u);
    B.List.reserve(8192u);
    B.List.resize(sizeof(FEXCore::IR::OrderedNode), 0u);
    FEXCore::IR::IROp_IRHeader* Hdr = nullptr;
    HdrW = B.AppendOp(FEXCore::IR::IROps::OP_IRHEADER, FEXCore::IR::OpSize::iInvalid, &Hdr);
    FEXCore::IR::IROp_CodeBlock* CB = nullptr;
    CBW = B.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, &CB);
    CB->EntryPoint = true;
    CB->GuestBlockBoundary = true;
    CB->GuestEntryOffset = 0u;
    FEXCore::IR::IROp_BeginBlock* Begin = nullptr;
    BeginW = B.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, &Begin);
    CB->Begin = BeginW;
    return CB;
  };

  auto MakeExit = [&](SynthPreRAIR& B,
                      FEXCore::IR::OrderedNodeWrapper CBW,
                      FEXCore::IR::IROp_CodeBlock* CB,
                      FEXCore::IR::OrderedNodeWrapper Last,
                      FEXCore::IR::OrderedNodeWrapper TargetRef,
                      FEXCore::IR::BranchHint Hint = FEXCore::IR::BranchHint::None) {
    FEXCore::IR::IROp_ExitFunction* Ex = nullptr;
    auto ExW = B.AppendOp(FEXCore::IR::IROps::OP_EXITFUNCTION, FEXCore::IR::OpSize::i64Bit, &Ex);
    Ex->NewRIP = TargetRef;
    Ex->Hint = Hint;
    FEXCore::IR::IROp_EndBlock* End = nullptr;
    auto EndW = B.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, &End);
    End->BlockHeader = CBW;
    B.LinkNext(Last, ExW);
    B.LinkNext(ExW, EndW);
    CB->Last = EndW;
  };

  // 1. Negative Post-RA guard: MUST fail closed with expected_pre_ra_ir.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(BeginW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/true);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "expected_pre_ra_ir");
  }

  // 2. Negative multi-block guard.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(BeginW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    FEXCore::IR::IROp_CodeBlock* CB2 = nullptr;
    auto CB2W = B.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, &CB2);
    B.LinkNext(CBW, CB2W);
    auto View = B.MakeView(HdrW, CBW, 2u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "unsupported_block_count");
  }

  // 3. Negative indirect exit guard.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Ld = nullptr;
    auto LdW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Ld);
    Ld->Class = FEXCore::IR::RegClass::GPR; Ld->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    B.LinkNext(BeginW, LdW);
    MakeExit(B, CBW, CB, LdW, LdW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "indirect_exit_unsupported");
  }

  // 4. Negative flag-op honesty guard (OP_ADDWITHFLAGS rejected cleanly).
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Ld = nullptr;
    auto LdW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Ld);
    Ld->Class = FEXCore::IR::RegClass::GPR; Ld->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    FEXCore::IR::IROp_InlineConstant* C1 = nullptr;
    auto C1W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C1);
    C1->Constant = 1;
    FEXCore::IR::IROp_AddWithFlags* Awf = nullptr;
    auto AwfW = B.AppendOp(FEXCore::IR::IROps::OP_ADDWITHFLAGS, FEXCore::IR::OpSize::i64Bit, &Awf);
    Awf->Src1 = LdW; Awf->Src2 = C1W;
    B.LinkNext(BeginW, LdW); B.LinkNext(LdW, C1W); B.LinkNext(C1W, AwfW);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(AwfW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "unsupported_ir_op" && Res.RejectOpName == "AddWithFlags");
  }

  // 5. SSA vs architectural GPR separation + Sub/And/Or/Xor + 32-bit zero-ext:
  //    t0 = gregs[7] (rdi);
  //    gregs[7] = 999;            // overwrites architectural rdi!
  //    t1 = t0 + 1;               // MUST still see old rdi, NOT 999; MUST NOT touch gregs[0..15]!
  //    t2 = (t1 ^ 0x55) & 0xff;   // uncommitted SSA temp
  //    t3 = (u32)(t0 - 2);        // 32-bit zero-extension
  //    gregs[0] = t2;             // explicit commit to rax
  //    gregs[1] = t3;             // explicit commit to rcx
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* T0 = nullptr;
    auto T0W = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &T0);
    T0->Class = FEXCore::IR::RegClass::GPR; T0->Offset = static_cast<uint32_t>(kGprBase + 7u * 8u);
    FEXCore::IR::IROp_InlineConstant* C999 = nullptr;
    auto C999W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C999);
    C999->Constant = 999;
    FEXCore::IR::IROp_StoreContext* StRdi = nullptr;
    auto StRdiW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRdi);
    StRdi->Class = FEXCore::IR::RegClass::GPR; StRdi->Value = C999W; StRdi->Offset = static_cast<uint32_t>(kGprBase + 7u * 8u);
    FEXCore::IR::IROp_InlineConstant* C1 = nullptr;
    auto C1W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C1);
    C1->Constant = 1;
    FEXCore::IR::IROp_Add* T1 = nullptr;
    auto T1W = B.AppendOp(FEXCore::IR::IROps::OP_ADD, FEXCore::IR::OpSize::i64Bit, &T1);
    T1->Src1 = T0W; T1->Src2 = C1W;
    FEXCore::IR::IROp_InlineConstant* C55 = nullptr;
    auto C55W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C55);
    C55->Constant = 0x55;
    FEXCore::IR::IROp_Xor* Xr = nullptr;
    auto XrW = B.AppendOp(FEXCore::IR::IROps::OP_XOR, FEXCore::IR::OpSize::i64Bit, &Xr);
    Xr->Src1 = T1W; Xr->Src2 = C55W;
    FEXCore::IR::IROp_InlineConstant* Cff = nullptr;
    auto CffW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &Cff);
    Cff->Constant = 0xff;
    FEXCore::IR::IROp_And* T2 = nullptr;
    auto T2W = B.AppendOp(FEXCore::IR::IROps::OP_AND, FEXCore::IR::OpSize::i64Bit, &T2);
    T2->Src1 = XrW; T2->Src2 = CffW;
    FEXCore::IR::IROp_InlineConstant* C2 = nullptr;
    auto C2W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i32Bit, &C2);
    C2->Constant = 2;
    FEXCore::IR::IROp_Sub* T3 = nullptr;
    auto T3W = B.AppendOp(FEXCore::IR::IROps::OP_SUB, FEXCore::IR::OpSize::i32Bit, &T3);
    T3->Src1 = T0W; T3->Src2 = C2W;
    FEXCore::IR::IROp_StoreContext* StRax = nullptr;
    auto StRaxW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRax);
    StRax->Class = FEXCore::IR::RegClass::GPR; StRax->Value = T2W; StRax->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    FEXCore::IR::IROp_StoreContext* StRcx = nullptr;
    auto StRcxW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRcx);
    StRcx->Class = FEXCore::IR::RegClass::GPR; StRcx->Value = T3W; StRcx->Offset = static_cast<uint32_t>(kGprBase + 1u * 8u);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);

    B.LinkNext(BeginW, T0W); B.LinkNext(T0W, C999W); B.LinkNext(C999W, StRdiW);
    B.LinkNext(StRdiW, C1W); B.LinkNext(C1W, T1W); B.LinkNext(T1W, C55W);
    B.LinkNext(C55W, XrW); B.LinkNext(XrW, CffW); B.LinkNext(CffW, T2W);
    B.LinkNext(T2W, C2W); B.LinkNext(C2W, T3W); B.LinkNext(T3W, StRaxW);
    B.LinkNext(StRaxW, StRcxW); B.LinkNext(StRcxW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);

    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 3u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(Res.Success);
    std::array<uint64_t, 16> InGpr{}, OutGpr{};
    InGpr[7] = 0x1234567800000001ULL;
    InGpr[2] = 0xdeadbeefcafebabeULL; // untouched sentinel
    WafexColdIR2BResult Exec{};
    RunCir3(Res, kEntry, InGpr, OutGpr, Exec);
    CHECK(Exec.next_rip == kTarget && Exec.completed_insns == 3u);
    CHECK(OutGpr[7] == 999ULL);
    CHECK(OutGpr[0] == ((0x02ULL ^ 0x55ULL) & 0xffULL));
    CHECK(OutGpr[1] == 0xffffffffULL); // 32-bit zero-extended (1 - 2)
    CHECK(OutGpr[2] == 0xdeadbeefcafebabeULL);
  }

  // 6. Negative temp_slot_overflow guard (> 48 SSA temps in one block).
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Ld = nullptr;
    auto Last = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Ld);
    Ld->Class = FEXCore::IR::RegClass::GPR; Ld->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    B.LinkNext(BeginW, Last);
    FEXCore::IR::IROp_InlineConstant* C1 = nullptr;
    auto C1W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C1);
    C1->Constant = 1;
    B.LinkNext(Last, C1W);
    FEXCore::IR::OrderedNodeWrapper Acc = Last;
    Last = C1W;
    for (int i = 0; i < 49; ++i) {
      FEXCore::IR::IROp_Add* Add = nullptr;
      auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADD, FEXCore::IR::OpSize::i64Bit, &Add);
      Add->Src1 = Acc; Add->Src2 = C1W;
      B.LinkNext(Last, AddW);
      Acc = AddW;
      Last = AddW;
    }
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(Last, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "temp_slot_overflow");
  }

  std::printf("[PASS] TestColdIRPreRAExport synthetic guards & SSA separation (6 cases)\n");
}

void TestRealFEXPreRAPipeline() {
  void* P = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(P != MAP_FAILED);
  auto* CodePage = static_cast<uint8_t*>(P);
  const uint64_t CodeBase = reinterpret_cast<uint64_t>(CodePage);

  // 1. mov rax, rdi; mov rcx, rsi; jmp +0x20
  const uint8_t MovCopyCode[] = {0x48u, 0x89u, 0xf8u, 0x48u, 0x89u, 0xf1u, 0xebu, 0x20u};
  // 2. mov eax, edi; mov ecx, 0x12345678; jmp +0x20
  const uint8_t ZeroExtConstCode[] = {0x89u, 0xf8u, 0xb9u, 0x78u, 0x56u, 0x34u, 0x12u, 0xebu, 0x20u};
  // 3. lea rax, [rdi + rsi + 0x20]; lea rcx, [rax + 0x10]; mov rdx, rcx; jmp +0x20
  const uint8_t LeaChainCode[] = {0x48u, 0x8du, 0x44u, 0x37u, 0x20u,
                                  0x48u, 0x8du, 0x48u, 0x10u,
                                  0x48u, 0x89u, 0xcau, 0xebu, 0x20u};
  // 4. mov rax, rdi; mov rdi, rsi; lea rcx, [rax + rdi]; jmp +0x20 (overwrite after read!)
  const uint8_t OverwriteCode[] = {0x48u, 0x89u, 0xf8u, 0x48u, 0x89u, 0xf7u,
                                   0x48u, 0x8du, 0x0cu, 0x38u, 0xebu, 0x20u};
  // 5. Negative real-FEX: mov rax, [rdi]; jmp +0x20 (memory load unsupported in v1)
  const uint8_t MemLoadCode[] = {0x48u, 0x8bu, 0x07u, 0xebu, 0x20u};
  // 6. Negative real-FEX: jmp *%rax (indirect exit unsupported in v1)
  const uint8_t IndJmpCode[] = {0xffu, 0xe0u};

  std::memcpy(CodePage + 0x00u, MovCopyCode, sizeof(MovCopyCode));
  std::memcpy(CodePage + 0x40u, ZeroExtConstCode, sizeof(ZeroExtConstCode));
  std::memcpy(CodePage + 0x80u, LeaChainCode, sizeof(LeaChainCode));
  std::memcpy(CodePage + 0xc0u, OverwriteCode, sizeof(OverwriteCode));
  std::memcpy(CodePage + 0x100u, MemLoadCode, sizeof(MemLoadCode));
  std::memcpy(CodePage + 0x140u, IndJmpCode, sizeof(IndJmpCode));

  struct LocalSigDelegator final : public FEXCore::SignalDelegator {};
  struct LocalSysHandler final : public FEXCore::HLE::SyscallHandler {
    uint64_t Base {0};
    void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
    FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
        FEXCore::Core::InternalThreadState*, uint64_t Address) override {
      if (Address >= Base && Address - Base < 4096ULL) {
        return {Base, 4096ULL, false};
      }
      return {0, 0, false};
    }
    std::optional<FEXCore::ExecutableFileSectionInfo>
    LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
      return std::nullopt;
    }
  };

  LocalSigDelegator SigDel;
  LocalSysHandler SysH;
  SysH.Base = CodeBase;
  FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
  FEXCore::HostFeatures HF = FEX::FetchHostFeatures();
  FEX::ApplyWasmHostFeatures(HF);
  HF.SupportsCodeByteValidation = false;
  auto Ctx = FEXCore::Context::Context::CreateNewContext(HF);
  Ctx->SetSignalDelegator(&SigDel);
  Ctx->SetSyscallHandler(&SysH);
  CHECK(Ctx->InitCore());
  auto* Impl = static_cast<FEXCore::Context::ContextImpl*>(Ctx.get());
  auto* Thread = Ctx->CreateThread();
  CHECK(Thread && Thread->PassManager && Thread->CurrentFrame);
  FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thread->PassManager);

  PreRACaptureState Cap {};
  CHECK(Thread->PassManager->InsertPassBefore(
            fextl::make_unique<CapturePreRAPass>(&Cap), "RA") != nullptr);

  static FEXCore::Core::CPUState::gdt_segment Gdt[32] {};
  {
    auto* TF = Thread->CurrentFrame;
    TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
    TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
    TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
    auto* CS = FEXCore::Core::CPUState::GetSegmentFromIndex(TF->State, TF->State.cs_idx);
    FEXCore::Core::CPUState::SetGDTBase(CS, 0);
    FEXCore::Core::CPUState::SetGDTLimit(CS, 0xfffffu);
    TF->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*CS);
    CS->L = 1;
    CS->D = 0;
  }

  auto CaptureAt = [&](uint64_t EntryPC, uint32_t CodeLen, uint32_t Insns) -> Wafex::ColdIR::ColdIR2BExportResult {
    Cap = PreRACaptureState{};
    Cap.Active = true;
    Cap.Input.EntryRIP = EntryPC;
    Cap.Input.GuestCodeBytes = CodeLen;
    Cap.Input.ExpectedGuestInsns = Insns;
    Cap.Input.CodePageWritable = false;
    Cap.Input.HasTrapFlag = false;
    Thread->CurrentFrame->State.rip = EntryPC;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryPC, 8u);
    auto Gen = Impl->GenerateIR(Thread, EntryPC, false, 8u);
    (void)Gen;
    CHECK(Cap.Invoked && !Cap.SawPostRA);
    return Cap.Result;
  };

  // Case 1: mov rax, rdi; mov rcx, rsi; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x00u;
    const auto Exp = CaptureAt(Entry, sizeof(MovCopyCode), 3u);
    CHECK(Exp.Success);
    std::array<uint64_t, 16> InGpr{}, OutGpr{};
    InGpr[7] = 0x1122334455667788ULL; InGpr[6] = 0xaabbccddeeff0011ULL;
    WafexColdIR2BResult Exec{};
    RunCir3(Exp, Entry, InGpr, OutGpr, Exec);
    CHECK(Exec.next_rip == Entry + sizeof(MovCopyCode) + 0x20ULL && Exec.completed_insns == 3u);
    CHECK(OutGpr[0] == InGpr[7] && OutGpr[1] == InGpr[6]);
  }

  // Case 2: mov eax, edi; mov ecx, 0x12345678; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x40u;
    const auto Exp = CaptureAt(Entry, sizeof(ZeroExtConstCode), 3u);
    CHECK(Exp.Success);
    std::array<uint64_t, 16> InGpr{}, OutGpr{};
    InGpr[7] = 0xffff'ffff'dead'beefULL;
    InGpr[0] = 0xaaaa'aaaa'aaaa'aaaaULL;
    InGpr[1] = 0xbbbb'bbbb'bbbb'bbbbULL;
    WafexColdIR2BResult Exec{};
    RunCir3(Exp, Entry, InGpr, OutGpr, Exec);
    CHECK(Exec.next_rip == Entry + sizeof(ZeroExtConstCode) + 0x20ULL && Exec.completed_insns == 3u);
    CHECK(OutGpr[0] == 0x0000'0000'dead'beefULL);
    CHECK(OutGpr[1] == 0x0000'0000'1234'5678ULL);
  }

  // Case 3: lea rax, [rdi + rsi + 0x20]; lea rcx, [rax + 0x10]; mov rdx, rcx; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x80u;
    const auto Exp = CaptureAt(Entry, sizeof(LeaChainCode), 4u);
    CHECK(Exp.Success);
    std::array<uint64_t, 16> InGpr{}, OutGpr{};
    InGpr[7] = 100ULL; InGpr[6] = 200ULL;
    WafexColdIR2BResult Exec{};
    RunCir3(Exp, Entry, InGpr, OutGpr, Exec);
    CHECK(Exec.next_rip == Entry + sizeof(LeaChainCode) + 0x20ULL && Exec.completed_insns == 4u);
    CHECK(OutGpr[0] == 332ULL && OutGpr[1] == 348ULL && OutGpr[2] == 348ULL);
  }

  // Case 4: mov rax, rdi; mov rdi, rsi; lea rcx, [rax + rdi]; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xc0u;
    const auto Exp = CaptureAt(Entry, sizeof(OverwriteCode), 4u);
    CHECK(Exp.Success);
    std::array<uint64_t, 16> InGpr{}, OutGpr{};
    InGpr[7] = 1000ULL; InGpr[6] = 77ULL;
    WafexColdIR2BResult Exec{};
    RunCir3(Exp, Entry, InGpr, OutGpr, Exec);
    CHECK(Exec.next_rip == Entry + sizeof(OverwriteCode) + 0x20ULL && Exec.completed_insns == 4u);
    CHECK(OutGpr[0] == 1000ULL && OutGpr[7] == 77ULL && OutGpr[1] == 1077ULL);
  }

  // Case 5 & 6: Real-FEX unsupported shapes MUST fail closed cleanly.
  {
    const auto MemExp = CaptureAt(CodeBase + 0x100u, sizeof(MemLoadCode), 2u);
    CHECK(!MemExp.Success);
    const auto IndExp = CaptureAt(CodeBase + 0x140u, sizeof(IndJmpCode), 1u);
    CHECK(!IndExp.Success);
  }

  Ctx->DestroyThread(Thread);
  Ctx.reset();
  munmap(CodePage, 4096u);
  std::printf("[PASS] TestColdIRPreRAExport real-FEX Pre-RA -> CIR3 -> execute (4 pos, 2 neg)\n");
}

} // namespace

int main() {
  LogMan::Throw::InstallHandler([](const char* Msg) {
    std::fprintf(stderr, "FEXCore THROW: %s\n", Msg ? Msg : "(null)");
    std::fflush(stderr);
    std::abort();
  });
  LogMan::Msg::InstallHandler([](LogMan::DebugLevels, const char* Msg) {
    std::fprintf(stderr, "FEXCore MSG: %s\n", Msg ? Msg : "(null)");
  });

  TestSyntheticGuardsAndSeparation();
  TestRealFEXPreRAPipeline();
  return 0;
}
