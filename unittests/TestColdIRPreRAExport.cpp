// SPDX-License-Identifier: MIT
#include "Interface/Core/Interpreter/ColdIRPreRAExport.h"
#include "Interface/Core/Interpreter/ColdIR2BExport.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Core/X86Enums.h>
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

void Wr32(uint8_t* P, uint32_t V) { std::memcpy(P, &V, 4u); }
void Wr64(uint8_t* P, uint64_t V) { std::memcpy(P, &V, 8u); }
uint32_t Rd32(const uint8_t* P) { uint32_t V = 0u; std::memcpy(&V, P, 4u); return V; }
uint64_t Rd64(const uint8_t* P) { uint64_t V = 0u; std::memcpy(&V, P, 8u); return V; }

struct TestMem {
  uint8_t* BasePtr {nullptr};
  uint64_t BaseAddr {0};
  uint64_t Size {4096u};
  bool ReadOnly {false};
  uint32_t Writes {0};
};

int TestMemRead(void* Ctx, uint64_t Addr, uint8_t Width, uint64_t* OutVal) {
  auto* M = static_cast<TestMem*>(Ctx);
  if (!M || !M->BasePtr || !OutVal) return -1;
  if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return -1;
  if (Addr < M->BaseAddr || Addr - M->BaseAddr > M->Size - static_cast<uint64_t>(Width)) return -1;
  uint64_t V = 0u;
  std::memcpy(&V, M->BasePtr + (Addr - M->BaseAddr), Width);
  *OutVal = V;
  return 0;
}

int TestMemProbeWrite(void* Ctx, uint64_t Addr, uint8_t Width) {
  auto* M = static_cast<TestMem*>(Ctx);
  if (!M || !M->BasePtr || M->ReadOnly) return -1;
  if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return -1;
  return (Addr >= M->BaseAddr && Addr - M->BaseAddr <= M->Size - static_cast<uint64_t>(Width)) ? 0 : -1;
}

int TestMemWrite(void* Ctx, uint64_t Addr, uint8_t Width, uint64_t Val) {
  auto* M = static_cast<TestMem*>(Ctx);
  if (!M || !M->BasePtr || M->ReadOnly) return -1;
  if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return -1;
  if (Addr < M->BaseAddr || Addr - M->BaseAddr > M->Size - static_cast<uint64_t>(Width)) return -1;
  std::memcpy(M->BasePtr + (Addr - M->BaseAddr), &Val, Width);
  ++M->Writes;
  return 0;
}

struct ExecState {
  std::array<uint64_t, 16> Gpr {};
  uint32_t Nzcv {0};
  uint8_t PfRaw {0};
  uint8_t AfRaw {0};
};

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

int RunCir3Raw(const Wafex::ColdIR::ColdIR2BExportResult& Exp,
               uint64_t EntryRIP,
               const ExecState& InState,
               const WafexColdIRMemOps* MemOps,
               ExecState& OutState,
               WafexColdIR2BResult& ExecRes) {
  CHECK(Exp.Success);
  CHECK(Exp.Cir3Bytes.size() >= WAFEX_CIR3_HEADER_BYTES);
  CHECK(std::memcmp(Exp.Cir3Bytes.data(), "CIR3", 4u) == 0);
  uint8_t Frame[SnapshotFrameSize] {};
  Wr64(Frame + SnapshotRip, EntryRIP);
  for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, InState.Gpr[i]);
  Wr32(Frame + SnapshotFlags + FEXCore::X86State::RFLAG_NZCV_LOC, InState.Nzcv);
  Frame[SnapshotFlags + FEXCore::X86State::RFLAG_PF_RAW_LOC] = InState.PfRaw;
  Frame[SnapshotFlags + FEXCore::X86State::RFLAG_AF_RAW_LOC] = InState.AfRaw;
  std::memset(&ExecRes, 0, sizeof(ExecRes));
  const int Rc = WafexColdIR2BExecute(Frame, sizeof(Frame), Exp.Cir3Bytes.data(),
                                      Exp.Cir3Bytes.size(), 16u, MemOps, &ExecRes);
  for (size_t i = 0; i < 16u; ++i) OutState.Gpr[i] = Rd64(Frame + SnapshotGpr + i * 8u);
  OutState.Nzcv = Rd32(Frame + SnapshotFlags + FEXCore::X86State::RFLAG_NZCV_LOC);
  OutState.PfRaw = Frame[SnapshotFlags + FEXCore::X86State::RFLAG_PF_RAW_LOC];
  OutState.AfRaw = Frame[SnapshotFlags + FEXCore::X86State::RFLAG_AF_RAW_LOC];
  return Rc;
}

void RunCir3(const Wafex::ColdIR::ColdIR2BExportResult& Exp,
             uint64_t EntryRIP,
             const std::array<uint64_t, 16>& InGpr,
             std::array<uint64_t, 16>& OutGpr,
             WafexColdIR2BResult& ExecRes) {
  ExecState InS {}, OutS {};
  InS.Gpr = InGpr;
  CHECK(RunCir3Raw(Exp, EntryRIP, InS, nullptr, OutS, ExecRes) == 1);
  OutGpr = OutS.Gpr;
}

void AssertPreRAPostRADiffMatch(const char* Name,
                                const Wafex::ColdIR::ColdIR2BExportResult& PreExp,
                                const Wafex::ColdIR::ColdIR2BExportResult& PostExp,
                                uint64_t EntryRIP,
                                const ExecState& InState,
                                TestMem* PreMem,
                                TestMem* PostMem,
                                bool CompareFlags,
                                int ExpectedRc,
                                uint64_t ExpectedNextRIP,
                                uint32_t ExpectedInsns,
                                ExecState& OutPreState) {
  if (!PreExp.Success) {
    std::fprintf(stderr, "[FAIL] PreRA export %s rejected: reason=%s op=%s\n",
                 Name, PreExp.RejectReason.c_str(), PreExp.RejectOpName.c_str());
    std::exit(1);
  }
  if (!PostExp.Success) {
    std::fprintf(stderr, "[FAIL] PostRA export %s rejected: reason=%s op=%s\n",
                 Name, PostExp.RejectReason.c_str(), PostExp.RejectOpName.c_str());
    std::exit(1);
  }
  WafexColdIRMemOps PreOps {PreMem, TestMemRead, TestMemProbeWrite, TestMemWrite};
  WafexColdIRMemOps PostOps {PostMem, TestMemRead, TestMemProbeWrite, TestMemWrite};
  ExecState OutPostState {};
  WafexColdIR2BResult PreExec {}, PostExec {};
  const int PreRc = RunCir3Raw(PreExp, EntryRIP, InState, PreMem ? &PreOps : nullptr, OutPreState, PreExec);
  const int PostRc = RunCir3Raw(PostExp, EntryRIP, InState, PostMem ? &PostOps : nullptr, OutPostState, PostExec);
  CHECK(PreRc == ExpectedRc && PostRc == ExpectedRc);
  CHECK(PreExec.status == PostExec.status);
  CHECK(PreExec.completed_insns == PostExec.completed_insns);
  CHECK(PreExec.next_rip == PostExec.next_rip);
  for (size_t i = 0; i < 16u; ++i) {
    CHECK(OutPreState.Gpr[i] == OutPostState.Gpr[i]);
  }
  if (CompareFlags) {
    CHECK(OutPreState.Nzcv == OutPostState.Nzcv);
    CHECK(OutPreState.PfRaw == OutPostState.PfRaw);
    CHECK(OutPreState.AfRaw == OutPostState.AfRaw);
  }
  if (PreMem && PostMem) {
    CHECK(PreMem->Writes == PostMem->Writes);
    CHECK(std::memcmp(PreMem->BasePtr, PostMem->BasePtr, PreMem->Size) == 0);
  }
  if (ExpectedRc == 1) {
    CHECK(PreExec.next_rip == ExpectedNextRIP);
    CHECK(PreExec.completed_insns == ExpectedInsns);
  } else {
    CHECK(OutPreState.Gpr == InState.Gpr);
    CHECK(OutPreState.Nzcv == InState.Nzcv);
    CHECK(OutPreState.PfRaw == InState.PfRaw);
    CHECK(OutPreState.AfRaw == InState.AfRaw);
    if (PreMem) CHECK(PreMem->Writes == 0u);
  }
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

  // 1. Negative Post-RA guard.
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

  // 2. Negative multi-block guard (2 blocks).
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

  // 4. Negative unsupported op honesty guard (OP_ADCWITHFLAGS rejected cleanly).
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
    FEXCore::IR::IROp_AdcWithFlags* Awf = nullptr;
    auto AwfW = B.AppendOp(FEXCore::IR::IROps::OP_ADCWITHFLAGS, FEXCore::IR::OpSize::i64Bit, &Awf);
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
    CHECK(!Res.Success && Res.RejectReason == "unsupported_ir_op");
  }

  // 5. SSA vs arch GPR separation + shifts/not/neg/bfi (clear-before-insert!) + 32-bit zero-ext.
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
    FEXCore::IR::IROp_Not* T4 = nullptr;
    auto T4W = B.AppendOp(FEXCore::IR::IROps::OP_NOT, FEXCore::IR::OpSize::i64Bit, &T4);
    T4->Src = T2W;
    FEXCore::IR::IROp_Neg* T5 = nullptr;
    auto T5W = B.AppendOp(FEXCore::IR::IROps::OP_NEG, FEXCore::IR::OpSize::i64Bit, &T5);
    T5->Src = T0W; T5->Cond = FEXCore::IR::CondClass::AL;
    FEXCore::IR::IROp_InlineConstant* C4 = nullptr;
    auto C4W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C4);
    C4->Constant = 4;
    FEXCore::IR::IROp_Lshl* Sh = nullptr;
    auto ShW = B.AppendOp(FEXCore::IR::IROps::OP_LSHL, FEXCore::IR::OpSize::i64Bit, &Sh);
    Sh->Src1 = T2W; Sh->Src2 = C4W;
    FEXCore::IR::IROp_InlineConstant* C3 = nullptr;
    auto C3W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C3);
    C3->Constant = 3;
    FEXCore::IR::IROp_Bfi* Bfi = nullptr;
    auto BfiW = B.AppendOp(FEXCore::IR::IROps::OP_BFI, FEXCore::IR::OpSize::i64Bit, &Bfi);
    Bfi->Dest = ShW; Bfi->Src = C3W; Bfi->lsb = 8; Bfi->Width = 4;

    FEXCore::IR::IROp_StoreContext* StRax = nullptr;
    auto StRaxW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRax);
    StRax->Class = FEXCore::IR::RegClass::GPR; StRax->Value = T2W; StRax->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    FEXCore::IR::IROp_StoreContext* StRcx = nullptr;
    auto StRcxW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRcx);
    StRcx->Class = FEXCore::IR::RegClass::GPR; StRcx->Value = T3W; StRcx->Offset = static_cast<uint32_t>(kGprBase + 1u * 8u);
    FEXCore::IR::IROp_StoreContext* StRdx = nullptr;
    auto StRdxW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRdx);
    StRdx->Class = FEXCore::IR::RegClass::GPR; StRdx->Value = T4W; StRdx->Offset = static_cast<uint32_t>(kGprBase + 2u * 8u);
    FEXCore::IR::IROp_StoreContext* StRbx = nullptr;
    auto StRbxW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRbx);
    StRbx->Class = FEXCore::IR::RegClass::GPR; StRbx->Value = T5W; StRbx->Offset = static_cast<uint32_t>(kGprBase + 3u * 8u);
    FEXCore::IR::IROp_StoreContext* StRsi = nullptr;
    auto StRsiW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRsi);
    StRsi->Class = FEXCore::IR::RegClass::GPR; StRsi->Value = BfiW; StRsi->Offset = static_cast<uint32_t>(kGprBase + 6u * 8u);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);

    B.LinkNext(BeginW, T0W); B.LinkNext(T0W, C999W); B.LinkNext(C999W, StRdiW);
    B.LinkNext(StRdiW, C1W); B.LinkNext(C1W, T1W); B.LinkNext(T1W, C55W);
    B.LinkNext(C55W, XrW); B.LinkNext(XrW, CffW); B.LinkNext(CffW, T2W);
    B.LinkNext(T2W, C2W); B.LinkNext(C2W, T3W); B.LinkNext(T3W, T4W);
    B.LinkNext(T4W, T5W); B.LinkNext(T5W, C4W); B.LinkNext(C4W, ShW);
    B.LinkNext(ShW, C3W); B.LinkNext(C3W, BfiW); B.LinkNext(BfiW, StRaxW);
    B.LinkNext(StRaxW, StRcxW); B.LinkNext(StRcxW, StRdxW); B.LinkNext(StRdxW, StRbxW);
    B.LinkNext(StRbxW, StRsiW); B.LinkNext(StRsiW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);

    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 3u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(Res.Success);
    std::array<uint64_t, 16> InGpr{}, OutGpr{};
    InGpr[7] = 0x1234567800000001ULL;
    InGpr[8] = 0xdeadbeefcafebabeULL; // untouched sentinel
    WafexColdIR2BResult Exec{};
    RunCir3(Res, kEntry, InGpr, OutGpr, Exec);
    const uint64_t ExpT2 = ((0x02ULL ^ 0x55ULL) & 0xffULL); // 0x57
    CHECK(Exec.next_rip == kTarget && Exec.completed_insns == 3u);
    CHECK(OutGpr[7] == 999ULL);
    CHECK(OutGpr[0] == ExpT2);
    CHECK(OutGpr[1] == 0xffffffffULL);
    CHECK(OutGpr[2] == ~ExpT2);
    CHECK(OutGpr[3] == (0ULL - InGpr[7]));
    // Clear bits [8..12) of 0x570 before inserting 3 -> 0x370 (NOT 0x770).
    CHECK(OutGpr[6] == (((ExpT2 << 4) & ~(0xfULL << 8)) | (3ULL << 8)));
    CHECK(OutGpr[8] == 0xdeadbeefcafebabeULL);
  }

  // 6. Negative temp_slot_overflow guard (> 48 SSA temps).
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

  // 7. Negative scaled LoadMem guard (OffsetScale != 1 rejected cleanly).
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Base = nullptr;
    auto BaseW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Base);
    Base->Class = FEXCore::IR::RegClass::GPR; Base->Offset = static_cast<uint32_t>(kGprBase + 7u * 8u);
    FEXCore::IR::IROp_InlineConstant* Off = nullptr;
    auto OffW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &Off);
    Off->Constant = 1;
    FEXCore::IR::IROp_LoadMem* Ld = nullptr;
    auto LdW = B.AppendOp(FEXCore::IR::IROps::OP_LOADMEM, FEXCore::IR::OpSize::i64Bit, &Ld);
    Ld->Class = FEXCore::IR::RegClass::GPR; Ld->Addr = BaseW; Ld->Offset = OffW;
    Ld->OffsetType = FEXCore::IR::MemOffsetType::SXTX; Ld->OffsetScale = 8u;
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(BeginW, BaseW); B.LinkNext(BaseW, OffW); B.LinkNext(OffW, LdW); B.LinkNext(LdW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "unsupported_mem_offset_mode");
  }

  // 8. Negative ReadOnlyMemory StoreMem guard.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Base = nullptr;
    auto BaseW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Base);
    Base->Class = FEXCore::IR::RegClass::GPR; Base->Offset = static_cast<uint32_t>(kGprBase + 7u * 8u);
    FEXCore::IR::IROp_InlineConstant* Val = nullptr;
    auto ValW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &Val);
    Val->Constant = 42;
    FEXCore::IR::IROp_StoreMem* St = nullptr;
    auto StW = B.AppendOp(FEXCore::IR::IROps::OP_STOREMEM, FEXCore::IR::OpSize::i64Bit, &St);
    St->Class = FEXCore::IR::RegClass::GPR; St->Addr = BaseW; St->Value = ValW;
    St->OffsetType = FEXCore::IR::MemOffsetType::SXTX; St->OffsetScale = 1u;
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(BeginW, BaseW); B.LinkNext(BaseW, ValW); B.LinkNext(ValW, StW); B.LinkNext(StW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u; In.ReadOnlyMemory = true;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "memory_write_unavailable");
  }

  std::printf("[PASS] TestColdIRPreRAExport synthetic guards & SSA separation (8 cases)\n");
}

void TestRealFEXPreRAAndDifferentialOracle() {
  void* CP = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* DP1 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* DP2 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(CP != MAP_FAILED && DP1 != MAP_FAILED && DP2 != MAP_FAILED);
  auto* CodePage = static_cast<uint8_t*>(CP);
  auto* PreDataPage = static_cast<uint8_t*>(DP1);
  auto* PostDataPage = static_cast<uint8_t*>(DP2);
  const uint64_t CodeBase = reinterpret_cast<uint64_t>(CodePage);
  const uint64_t DataBase = 0x500000ULL;

  // 1. mov rax, rdi; mov rcx, rsi; jmp +0x20
  const uint8_t MovCopyCode[] = {0x48u, 0x89u, 0xf8u, 0x48u, 0x89u, 0xf1u, 0xebu, 0x20u};
  // 2. mov eax, edi; mov ecx, 0x12345678; jmp +0x20
  const uint8_t ZeroExtConstCode[] = {0x89u, 0xf8u, 0xb9u, 0x78u, 0x56u, 0x34u, 0x12u, 0xebu, 0x20u};
  // 3. lea rax, [rdi + rsi + 0x20]; lea rcx, [rax + 0x10]; mov rdx, rcx; jmp +0x20
  const uint8_t LeaChainCode[] = {0x48u, 0x8du, 0x44u, 0x37u, 0x20u,
                                  0x48u, 0x8du, 0x48u, 0x10u,
                                  0x48u, 0x89u, 0xcau, 0xebu, 0x20u};
  // 4. mov rax, rdi; mov rdi, rsi; lea rcx, [rax + rdi]; jmp +0x20
  const uint8_t OverwriteCode[] = {0x48u, 0x89u, 0xf8u, 0x48u, 0x89u, 0xf7u,
                                   0x48u, 0x8du, 0x0cu, 0x38u, 0xebu, 0x20u};
  // 5. not %rdi; mov %rdi, %rax; jmp +0x20
  const uint8_t NotCode[] = {0x48u, 0xf7u, 0xd7u, 0x48u, 0x89u, 0xf8u, 0xebu, 0x20u};
  // 6. mov rax, 8(%rdi); jmp +0x20
  const uint8_t LoadMemCode[] = {0x48u, 0x8bu, 0x47u, 0x08u, 0xebu, 0x20u};
  // 7. mov %rax, (%rdi); mov %rcx, 8(%rdi); jmp +0x20
  const uint8_t Store2Code[] = {0x48u, 0x89u, 0x07u, 0x48u, 0x89u, 0x4fu, 0x08u, 0xebu, 0x20u};
  // 8. add %rsi, %rdi; mov %rdi, %rax; jmp +0x20 (NZCV+PF+AF!)
  const uint8_t AddFlagsCode[] = {0x48u, 0x01u, 0xf7u, 0x48u, 0x89u, 0xf8u, 0xebu, 0x20u};
  // 9. cmp %rsi, %rdi; je +0x20 (DirectJcc taken + fallthrough!)
  const uint8_t CmpJeCode[] = {0x48u, 0x39u, 0xf7u, 0x74u, 0x20u};
  // 10. Negative real-FEX: push %rbx; pop %rax; jmp +0x20
  const uint8_t PushPopNegCode[] = {0x53u, 0x58u, 0xebu, 0x20u};
  // 11. Negative real-FEX: jmp *%rax
  const uint8_t IndJmpCode[] = {0xffu, 0xe0u};

  std::memcpy(CodePage + 0x000u, MovCopyCode, sizeof(MovCopyCode));
  std::memcpy(CodePage + 0x040u, ZeroExtConstCode, sizeof(ZeroExtConstCode));
  std::memcpy(CodePage + 0x080u, LeaChainCode, sizeof(LeaChainCode));
  std::memcpy(CodePage + 0x0c0u, OverwriteCode, sizeof(OverwriteCode));
  std::memcpy(CodePage + 0x100u, NotCode, sizeof(NotCode));
  std::memcpy(CodePage + 0x140u, LoadMemCode, sizeof(LoadMemCode));
  std::memcpy(CodePage + 0x180u, Store2Code, sizeof(Store2Code));
  std::memcpy(CodePage + 0x1c0u, AddFlagsCode, sizeof(AddFlagsCode));
  std::memcpy(CodePage + 0x200u, CmpJeCode, sizeof(CmpJeCode));
  std::memcpy(CodePage + 0x240u, PushPopNegCode, sizeof(PushPopNegCode));
  std::memcpy(CodePage + 0x280u, IndJmpCode, sizeof(IndJmpCode));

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

  struct DualExport {
    Wafex::ColdIR::ColdIR2BExportResult Pre;
    Wafex::ColdIR::ColdIR2BExportResult Post;
  };
  auto CaptureBoth = [&](uint64_t EntryPC, uint32_t CodeLen, uint32_t Insns, bool ReadOnly = false) -> DualExport {
    Cap = PreRACaptureState{};
    Cap.Active = true;
    Cap.Input.EntryRIP = EntryPC;
    Cap.Input.GuestCodeBytes = CodeLen;
    Cap.Input.ExpectedGuestInsns = Insns;
    Cap.Input.CodePageWritable = false;
    Cap.Input.HasTrapFlag = false;
    Cap.Input.ReadOnlyMemory = ReadOnly;
    Thread->CurrentFrame->State.rip = EntryPC;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryPC, 8u);
    auto Gen = Impl->GenerateIR(Thread, EntryPC, false, 8u);
    CHECK(Cap.Invoked && !Cap.SawPostRA);
    CHECK(Gen.IRView && Gen.IRView->PostRA());
    Wafex::ColdIR::ColdIR2BExportInput PostIn = Cap.Input;
    PostIn.NamedVectorConstants = Thread->CurrentFrame->Pointers.NamedVectorConstants;
    return {std::move(Cap.Result), Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, PostIn)};
  };

  // Case 1: mov rax, rdi; mov rcx, rsi; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x000u;
    const auto Both = CaptureBoth(Entry, sizeof(MovCopyCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x1122334455667788ULL; InS.Gpr[6] = 0xaabbccddeeff0011ULL;
    AssertPreRAPostRADiffMatch("MovCopy", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(MovCopyCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == InS.Gpr[7] && OutS.Gpr[1] == InS.Gpr[6]);
  }

  // Case 2: mov eax, edi; mov ecx, 0x12345678; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x040u;
    const auto Both = CaptureBoth(Entry, sizeof(ZeroExtConstCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0xffff'ffff'dead'beefULL;
    InS.Gpr[0] = 0xaaaa'aaaa'aaaa'aaaaULL;
    InS.Gpr[1] = 0xbbbb'bbbb'bbbb'bbbbULL;
    AssertPreRAPostRADiffMatch("ZeroExtConst", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(ZeroExtConstCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x0000'0000'dead'beefULL && OutS.Gpr[1] == 0x0000'0000'1234'5678ULL);
  }

  // Case 3: lea rax, [rdi + rsi + 0x20]; lea rcx, [rax + 0x10]; mov rdx, rcx; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x080u;
    const auto Both = CaptureBoth(Entry, sizeof(LeaChainCode), 4u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 100ULL; InS.Gpr[6] = 200ULL;
    AssertPreRAPostRADiffMatch("LeaChain", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(LeaChainCode) + 0x20ULL, 4u, OutS);
    CHECK(OutS.Gpr[0] == 332ULL && OutS.Gpr[1] == 348ULL && OutS.Gpr[2] == 348ULL);
  }

  // Case 4: mov rax, rdi; mov rdi, rsi; lea rcx, [rax + rdi]; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x0c0u;
    const auto Both = CaptureBoth(Entry, sizeof(OverwriteCode), 4u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 1000ULL; InS.Gpr[6] = 77ULL;
    AssertPreRAPostRADiffMatch("Overwrite", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(OverwriteCode) + 0x20ULL, 4u, OutS);
    CHECK(OutS.Gpr[0] == 1000ULL && OutS.Gpr[7] == 77ULL && OutS.Gpr[1] == 1077ULL);
  }

  // Case 5: not %rdi; mov %rdi, %rax; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x100u;
    const auto Both = CaptureBoth(Entry, sizeof(NotCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x0f0f'f0f0'1234'5678ULL;
    AssertPreRAPostRADiffMatch("Not", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(NotCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[7] == ~InS.Gpr[7] && OutS.Gpr[0] == ~InS.Gpr[7]);
  }

  // Case 6: mov rax, 8(%rdi); jmp +0x20 (mapped hit + unmapped zero-mutation rollback)
  {
    const uint64_t Entry = CodeBase + 0x140u;
    const auto Both = CaptureBoth(Entry, sizeof(LoadMemCode), 2u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    const uint64_t LoadedVal = 0x0123'4567'89ab'cdefULL;
    Wr64(PreDataPage + 0x28u, LoadedVal);
    Wr64(PostDataPage + 0x28u, LoadedVal);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x20u;
    InS.Gpr[0] = 0x5555'5555'5555'5555ULL;
    AssertPreRAPostRADiffMatch("LoadMem-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(LoadMemCode) + 0x20ULL, 2u, OutS);
    CHECK(OutS.Gpr[0] == LoadedVal);

    PreM.Writes = 0u; PostM.Writes = 0u;
    InS.Gpr[7] = 0x7000'0000'0000ULL;
    AssertPreRAPostRADiffMatch("LoadMem-Fault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
  }

  // Case 7: mov %rax, (%rdi); mov %rcx, 8(%rdi); jmp +0x20 (hit + RO-page zero-partial-write rollback)
  {
    const uint64_t Entry = CodeBase + 0x180u;
    const auto Both = CaptureBoth(Entry, sizeof(Store2Code), 3u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x40u;
    InS.Gpr[0] = 0x1111'2222'3333'4444ULL;
    InS.Gpr[1] = 0x5555'6666'7777'8888ULL;
    AssertPreRAPostRADiffMatch("Store2-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(Store2Code) + 0x20ULL, 3u, OutS);
    CHECK(PreM.Writes == 2u && Rd64(PreDataPage + 0x40u) == InS.Gpr[0] && Rd64(PreDataPage + 0x48u) == InS.Gpr[1]);

    // RO stack/data page: MUST leave zero writes & untouched bytes/frame.
    PreM.ReadOnly = true; PostM.ReadOnly = true;
    PreM.Writes = 0u; PostM.Writes = 0u;
    InS.Gpr[0] = 0x9999'aaaa'bbbb'ccccULL;
    AssertPreRAPostRADiffMatch("Store2-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    CHECK(Rd64(PreDataPage + 0x40u) == 0x1111'2222'3333'4444ULL);

    // Export-time ReadOnlyMemory=true MUST fail closed.
    const auto RoExp = CaptureBoth(Entry, sizeof(Store2Code), 3u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 8: add %rsi, %rdi; mov %rdi, %rax; jmp +0x20 (exact NZCV+PF+AF diff oracle)
  {
    const uint64_t Entry = CodeBase + 0x1c0u;
    const auto Both = CaptureBoth(Entry, sizeof(AddFlagsCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x0fULL; InS.Gpr[6] = 0x01ULL; // triggers AF=1, PF=0, CF=0, ZF=0, SF=0, OF=0
    AssertPreRAPostRADiffMatch("AddFlags-AF", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(AddFlagsCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x10ULL && OutS.Gpr[7] == 0x10ULL);

    InS.Gpr[7] = 0xffff'ffff'ffff'ffffULL; InS.Gpr[6] = 0x01ULL; // triggers CF=1, ZF=1, AF=1, PF=1
    AssertPreRAPostRADiffMatch("AddFlags-CarryZero", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(AddFlagsCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0ULL && OutS.Gpr[7] == 0ULL);
  }

  // Case 9: cmp %rsi, %rdi; je +0x20 (DirectJcc taken + fallthrough + exact flags!)
  {
    const uint64_t Entry = CodeBase + 0x200u;
    const auto Both = CaptureBoth(Entry, sizeof(CmpJeCode), 2u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 42ULL; InS.Gpr[6] = 42ULL; // taken
    AssertPreRAPostRADiffMatch("CmpJe-Taken", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmpJeCode) + 0x20ULL, 2u, OutS);
    InS.Gpr[7] = 42ULL; InS.Gpr[6] = 43ULL; // fallthrough
    AssertPreRAPostRADiffMatch("CmpJe-Fallthrough", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmpJeCode), 2u, OutS);
  }

  // Case 10 & 11: Real-FEX unsupported shapes MUST fail closed cleanly.
  {
    const auto PushPopBoth = CaptureBoth(CodeBase + 0x240u, sizeof(PushPopNegCode), 3u);
    CHECK(!PushPopBoth.Pre.Success);
    const auto IndBoth = CaptureBoth(CodeBase + 0x280u, sizeof(IndJmpCode), 1u);
    CHECK(!IndBoth.Pre.Success);
  }

  Ctx->DestroyThread(Thread);
  Ctx.reset();
  munmap(CP, 4096u);
  munmap(DP1, 4096u);
  munmap(DP2, 4096u);
  std::printf("[PASS] TestColdIRPreRAExport real-FEX Pre-RA vs Post-RA diff oracle (9 pos, 2 neg, 2 fault, flags+mem exact)\n");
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
  TestRealFEXPreRAAndDifferentialOracle();
  return 0;
}
