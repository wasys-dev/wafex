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
      std::fflush(stderr);                                                                \
      std::exit(1);                                                                       \
    }                                                                                     \
  } while (0)

namespace {

void Wr32(uint8_t* P, uint32_t V) { std::memcpy(P, &V, 4u); }
void Wr64(uint8_t* P, uint64_t V) { std::memcpy(P, &V, 8u); }
uint32_t Rd32(const uint8_t* P) { uint32_t V = 0u; std::memcpy(&V, P, 4u); return V; }
uint64_t Rd64(const uint8_t* P) { uint64_t V = 0u; std::memcpy(&V, P, 8u); return V; }

uint64_t ReadCir3RecImm(const std::vector<uint8_t>& Cir3Bytes, uint16_t RecIdx) {
  const size_t Off = Wafex::ColdIR::kCir3HeaderBytes +
                     static_cast<size_t>(RecIdx) * Wafex::ColdIR::kCir3RecordBytes + 8u;
  CHECK(Off + 8u <= Cir3Bytes.size());
  return Rd64(Cir3Bytes.data() + Off);
}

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
  Wafex::ColdIR::PreRAPcRelProvenance Provenance {};
};

class CapturePreRAPass final : public FEXCore::IR::Pass {
public:
  explicit CapturePreRAPass(PreRACaptureState* State) : State_(State) {}
  void Run(FEXCore::IR::IREmitter* IREmit) override {
    if (!State_ || !State_->Active || !IREmit) return;
    const FEXCore::IR::IRListView View = IREmit->ViewIR();
    State_->Invoked = true;
    State_->SawPostRA = View.PostRA();
    State_->Result = Wafex::ColdIR::ExportPreRAToCIR3WithProvenance(View, State_->Input, State_->Provenance);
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
  constexpr size_t kFlagsOff = static_cast<size_t>(SnapshotFlags);
  constexpr size_t kNzcvOff = kFlagsOff + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC);
  constexpr size_t kPfOff = kFlagsOff + static_cast<size_t>(FEXCore::X86State::RFLAG_PF_RAW_LOC);
  constexpr size_t kAfOff = kFlagsOff + static_cast<size_t>(FEXCore::X86State::RFLAG_AF_RAW_LOC);
  uint8_t Frame[SnapshotFrameSize] {};
  Wr64(Frame + SnapshotRip, EntryRIP);
  for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, InState.Gpr[i]);
  Wr32(Frame + kNzcvOff, InState.Nzcv);
  Frame[kPfOff] = InState.PfRaw;
  Frame[kAfOff] = InState.AfRaw;
  std::memset(&ExecRes, 0, sizeof(ExecRes));
  const int Rc = WafexColdIR2BExecute(Frame, sizeof(Frame), Exp.Cir3Bytes.data(),
                                      Exp.Cir3Bytes.size(), 16u, MemOps, &ExecRes);
  for (size_t i = 0; i < 16u; ++i) OutState.Gpr[i] = Rd64(Frame + SnapshotGpr + i * 8u);
  OutState.Nzcv = Rd32(Frame + kNzcvOff);
  OutState.PfRaw = Frame[kPfOff];
  OutState.AfRaw = Frame[kAfOff];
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
    std::fflush(stderr);
    std::exit(1);
  }
  if (!PostExp.Success) {
    std::fprintf(stderr, "[FAIL] PostRA export %s rejected: reason=%s op=%s\n",
                 Name, PostExp.RejectReason.c_str(), PostExp.RejectOpName.c_str());
    std::fflush(stderr);
    std::exit(1);
  }
  WafexColdIRMemOps PreOps {PreMem, TestMemRead, TestMemProbeWrite, TestMemWrite};
  WafexColdIRMemOps PostOps {PostMem, TestMemRead, TestMemProbeWrite, TestMemWrite};
  ExecState OutPostState {};
  WafexColdIR2BResult PreExec {}, PostExec {};
  const int PreRc = RunCir3Raw(PreExp, EntryRIP, InState, PreMem ? &PreOps : nullptr, OutPreState, PreExec);
  const int PostRc = RunCir3Raw(PostExp, EntryRIP, InState, PostMem ? &PostOps : nullptr, OutPostState, PostExec);
  if (PreRc != ExpectedRc || PostRc != ExpectedRc ||
      PreExec.status != PostExec.status ||
      PreExec.completed_insns != PostExec.completed_insns ||
      PreExec.next_rip != PostExec.next_rip) {
    std::fprintf(stderr, "[FAIL] %s rc/meta pre=(%d,st=%u,n=%u,rip=0x%llx) post=(%d,st=%u,n=%u,rip=0x%llx) exp_rc=%d\n",
                 Name, PreRc, PreExec.status, PreExec.completed_insns, (unsigned long long)PreExec.next_rip,
                 PostRc, PostExec.status, PostExec.completed_insns, (unsigned long long)PostExec.next_rip,
                 ExpectedRc);
    std::fflush(stderr);
    std::exit(1);
  }
  for (size_t i = 0; i < 16u; ++i) {
    if (OutPreState.Gpr[i] != OutPostState.Gpr[i]) {
      std::fprintf(stderr, "[FAIL] %s gpr[%zu] pre=0x%llx post=0x%llx\n",
                   Name, i, (unsigned long long)OutPreState.Gpr[i], (unsigned long long)OutPostState.Gpr[i]);
      std::fflush(stderr);
      std::exit(1);
    }
  }
  if (CompareFlags) {
    if (OutPreState.Nzcv != OutPostState.Nzcv ||
        OutPreState.PfRaw != OutPostState.PfRaw ||
        OutPreState.AfRaw != OutPostState.AfRaw) {
      std::fprintf(stderr, "[FAIL] %s flags pre=(0x%x,%u,%u) post=(0x%x,%u,%u)\n",
                   Name, OutPreState.Nzcv, OutPreState.PfRaw, OutPreState.AfRaw,
                   OutPostState.Nzcv, OutPostState.PfRaw, OutPostState.AfRaw);
      std::fflush(stderr);
      std::exit(1);
    }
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

  // 9. Negative Call exit with ReadOnlyMemory=true (OP_PUSH fails closed).
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Rsp = nullptr;
    auto RspW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Rsp);
    Rsp->Class = FEXCore::IR::RegClass::GPR; Rsp->Offset = static_cast<uint32_t>(kGprBase + 4u * 8u);
    FEXCore::IR::IROp_EntrypointOffset* RetEp = nullptr;
    auto RetEpW = B.AppendOp(FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET, FEXCore::IR::OpSize::i64Bit, &RetEp);
    RetEp->Offset = 5;
    FEXCore::IR::IROp_Push* Push = nullptr;
    auto PushW = B.AppendOp(FEXCore::IR::IROps::OP_PUSH, FEXCore::IR::OpSize::i64Bit, &Push);
    Push->ValueSize = FEXCore::IR::OpSize::i64Bit; Push->Addr = RspW; Push->Value = RetEpW;
    FEXCore::IR::IROp_InlineEntrypointOffset* TgtEp = nullptr;
    auto TgtEpW = B.AppendOp(FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET, FEXCore::IR::OpSize::i64Bit, &TgtEp);
    TgtEp->Offset = 0x25;
    B.LinkNext(BeginW, RspW); B.LinkNext(RspW, RetEpW); B.LinkNext(RetEpW, PushW); B.LinkNext(PushW, TgtEpW);
    MakeExit(B, CBW, CB, TgtEpW, TgtEpW, FEXCore::IR::BranchHint::Call);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u; In.ReadOnlyMemory = true;
    Wafex::ColdIR::PreRAPcRelProvenance Prov;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3WithProvenance(View, In, Prov);
    CHECK(!Res.Success && Res.RejectReason == "memory_write_unavailable");
    CHECK(Prov.BodyEntries.empty() && !Prov.HeaderTakenIsPcRel && !Prov.HeaderFallthroughIsPcRel);
  }

  // 10. Negative Call *%rsp guard (ValIsRsp / non-const target rejected cleanly).
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Rsp = nullptr;
    auto RspW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Rsp);
    Rsp->Class = FEXCore::IR::RegClass::GPR; Rsp->Offset = static_cast<uint32_t>(kGprBase + 4u * 8u);
    FEXCore::IR::IROp_EntrypointOffset* RetEp = nullptr;
    auto RetEpW = B.AppendOp(FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET, FEXCore::IR::OpSize::i64Bit, &RetEp);
    RetEp->Offset = 2;
    FEXCore::IR::IROp_Push* Push = nullptr;
    auto PushW = B.AppendOp(FEXCore::IR::IROps::OP_PUSH, FEXCore::IR::OpSize::i64Bit, &Push);
    Push->ValueSize = FEXCore::IR::OpSize::i64Bit; Push->Addr = RspW; Push->Value = RetEpW;
    B.LinkNext(BeginW, RspW); B.LinkNext(RspW, RetEpW); B.LinkNext(RetEpW, PushW);
    MakeExit(B, CBW, CB, PushW, RspW, FEXCore::IR::BranchHint::Call);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "unsupported_call_exit");
  }

  // 11. Explicit PC-relative provenance check (no value-guessing).
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_EntrypointOffset* BodyEp = nullptr;
    auto BodyEpW = B.AppendOp(FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET, FEXCore::IR::OpSize::i64Bit, &BodyEp);
    BodyEp->Offset = 0x17;
    FEXCore::IR::IROp_StoreContext* StRax = nullptr;
    auto StRaxW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRax);
    StRax->Class = FEXCore::IR::RegClass::GPR; StRax->Value = BodyEpW; StRax->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    FEXCore::IR::IROp_InlineEntrypointOffset* TgtEp = nullptr;
    auto TgtEpW = B.AppendOp(FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET, FEXCore::IR::OpSize::i64Bit, &TgtEp);
    TgtEp->Offset = 0x30;
    B.LinkNext(BeginW, BodyEpW); B.LinkNext(BodyEpW, StRaxW); B.LinkNext(StRaxW, TgtEpW);
    MakeExit(B, CBW, CB, TgtEpW, TgtEpW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 2u;
    Wafex::ColdIR::PreRAPcRelProvenance Prov;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3WithProvenance(View, In, Prov);
    CHECK(Res.Success);
    CHECK(Prov.HeaderTakenIsPcRel && Prov.HeaderTakenEntryOffset == 0x30);
    CHECK(Prov.HeaderTakenKind == Wafex::ColdIR::PreRAPcRelKind::InlineEntrypointOffset);
    CHECK(!Prov.HeaderFallthroughIsPcRel);
    CHECK(Prov.BodyEntries.size() == 1u);
    CHECK(Prov.BodyEntries[0].RecordIndex == 0u);
    CHECK(Prov.BodyEntries[0].Width == 8u);
    CHECK(Prov.BodyEntries[0].Kind == Wafex::ColdIR::PreRAPcRelKind::EntrypointOffset);
    CHECK(Prov.BodyEntries[0].EntryOffset == 0x17);
    CHECK(ReadCir3RecImm(Res.Cir3Bytes, 0u) == kEntry + 0x17ULL);
  }

  std::printf("[PASS] TestColdIRPreRAExport synthetic guards, provenance & SSA separation (11 cases)\n");
  std::fflush(stdout);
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
  // 10. cmp %rsi, %rdi; cmovne %rdx, %rax; jmp +0x20
  const uint8_t CmovNeCode[] = {0x48u, 0x39u, 0xf7u, 0x48u, 0x0fu, 0x45u, 0xc2u, 0xebu, 0x20u};
  // 11. call +0x20 (5B: ret=Entry+5, target=Entry+0x25)
  const uint8_t CallRelCode[] = {0xe8u, 0x20u, 0x00u, 0x00u, 0x00u};
  // 12. push %rbx; mov %rbx, %rax; add $10, %rax; pop %rbx; ret
  const uint8_t PushPopRetCode[] = {0x53u, 0x48u, 0x89u, 0xd8u, 0x48u, 0x83u, 0xc0u, 0x0au, 0x5bu, 0xc3u};
  // 13. ret
  const uint8_t RetOnlyCode[] = {0xc3u};
  // 14. push %rbx; pop %rax; jmp +0x20
  const uint8_t PushPopJmpCode[] = {0x53u, 0x58u, 0xebu, 0x20u};
  // 15. Negative real-FEX: call *%rsp
  const uint8_t CallRspCode[] = {0xffu, 0xd4u};
  // 16. Negative real-FEX: jmp *%rax
  const uint8_t IndJmpCode[] = {0xffu, 0xe0u};
  // 17. Body PC-relative: lea rax, [rip+0x10] (#+0x17); mov rcx, [rip+0x19] (#+0x27); jmp +0x20 (#+0x30)
  const uint8_t LeaMovRipCode[] = {0x48u, 0x8du, 0x05u, 0x10u, 0x00u, 0x00u, 0x00u,
                                   0x48u, 0x8bu, 0x0du, 0x19u, 0x00u, 0x00u, 0x00u,
                                   0xebu, 0x20u};

  std::memcpy(CodePage + 0x000u, MovCopyCode, sizeof(MovCopyCode));
  std::memcpy(CodePage + 0x040u, ZeroExtConstCode, sizeof(ZeroExtConstCode));
  std::memcpy(CodePage + 0x080u, LeaChainCode, sizeof(LeaChainCode));
  std::memcpy(CodePage + 0x0c0u, OverwriteCode, sizeof(OverwriteCode));
  std::memcpy(CodePage + 0x100u, NotCode, sizeof(NotCode));
  std::memcpy(CodePage + 0x140u, LoadMemCode, sizeof(LoadMemCode));
  std::memcpy(CodePage + 0x180u, Store2Code, sizeof(Store2Code));
  std::memcpy(CodePage + 0x1c0u, AddFlagsCode, sizeof(AddFlagsCode));
  std::memcpy(CodePage + 0x200u, CmpJeCode, sizeof(CmpJeCode));
  std::memcpy(CodePage + 0x240u, CmovNeCode, sizeof(CmovNeCode));
  std::memcpy(CodePage + 0x280u, CallRelCode, sizeof(CallRelCode));
  std::memcpy(CodePage + 0x2c0u, PushPopRetCode, sizeof(PushPopRetCode));
  std::memcpy(CodePage + 0x300u, RetOnlyCode, sizeof(RetOnlyCode));
  std::memcpy(CodePage + 0x340u, PushPopJmpCode, sizeof(PushPopJmpCode));
  std::memcpy(CodePage + 0x380u, CallRspCode, sizeof(CallRspCode));
  std::memcpy(CodePage + 0x3c0u, IndJmpCode, sizeof(IndJmpCode));
  // Two-address provenance copies:
  std::memcpy(CodePage + 0x400u, MovCopyCode, sizeof(MovCopyCode));
  std::memcpy(CodePage + 0x440u, AddFlagsCode, sizeof(AddFlagsCode));
  std::memcpy(CodePage + 0x500u, LeaMovRipCode, sizeof(LeaMovRipCode));
  std::memcpy(CodePage + 0x600u, LeaMovRipCode, sizeof(LeaMovRipCode));
  const uint64_t RipMagic1 = 0x1122334455667788ULL;
  const uint64_t RipMagic2 = 0x99aabbccddeeff00ULL;
  Wr64(CodePage + 0x527u, RipMagic1);
  Wr64(CodePage + 0x627u, RipMagic2);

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

  std::printf("[STEP] initializing FEXCore config & context\n");
  std::fflush(stdout);
  FEXCore::Config::Initialize();
  FEXCore::Config::Load();
  FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, "0");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");

  LocalSigDelegator SigDel;
  LocalSysHandler SysH;
  SysH.Base = CodeBase;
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
    Wafex::ColdIR::PreRAPcRelProvenance Prov;
  };
  auto CaptureBoth = [&](const char* Label, uint64_t EntryPC, uint32_t CodeLen, uint32_t Insns, bool ReadOnly = false) -> DualExport {
    std::printf("[STEP] capture %s @ 0x%llx\n", Label, (unsigned long long)EntryPC);
    std::fflush(stdout);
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
    return {std::move(Cap.Result), Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, PostIn), std::move(Cap.Provenance)};
  };

  // Case 1: mov rax, rdi; mov rcx, rsi; jmp +0x20
  const DualExport MovBoth1 = CaptureBoth("MovCopy-PC1", CodeBase + 0x000u, sizeof(MovCopyCode), 3u);
  {
    const uint64_t Entry = CodeBase + 0x000u;
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x1122334455667788ULL; InS.Gpr[6] = 0xaabbccddeeff0011ULL;
    AssertPreRAPostRADiffMatch("MovCopy", MovBoth1.Pre, MovBoth1.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(MovCopyCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == InS.Gpr[7] && OutS.Gpr[1] == InS.Gpr[6]);
  }

  // Case 2: mov eax, edi; mov ecx, 0x12345678; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x040u;
    const auto Both = CaptureBoth("ZeroExtConst", Entry, sizeof(ZeroExtConstCode), 3u);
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
    const auto Both = CaptureBoth("LeaChain", Entry, sizeof(LeaChainCode), 4u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 100ULL; InS.Gpr[6] = 200ULL;
    AssertPreRAPostRADiffMatch("LeaChain", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(LeaChainCode) + 0x20ULL, 4u, OutS);
    CHECK(OutS.Gpr[0] == 332ULL && OutS.Gpr[1] == 348ULL && OutS.Gpr[2] == 348ULL);
  }

  // Case 4: mov rax, rdi; mov rdi, rsi; lea rcx, [rax + rdi]; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x0c0u;
    const auto Both = CaptureBoth("Overwrite", Entry, sizeof(OverwriteCode), 4u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 1000ULL; InS.Gpr[6] = 77ULL;
    AssertPreRAPostRADiffMatch("Overwrite", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(OverwriteCode) + 0x20ULL, 4u, OutS);
    CHECK(OutS.Gpr[0] == 1000ULL && OutS.Gpr[7] == 77ULL && OutS.Gpr[1] == 1077ULL);
  }

  // Case 5: not %rdi; mov %rdi, %rax; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x100u;
    const auto Both = CaptureBoth("Not", Entry, sizeof(NotCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x0f0f'f0f0'1234'5678ULL;
    AssertPreRAPostRADiffMatch("Not", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(NotCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[7] == ~InS.Gpr[7] && OutS.Gpr[0] == ~InS.Gpr[7]);
  }

  // Case 6: mov rax, 8(%rdi); jmp +0x20 (mapped hit + unmapped zero-mutation rollback)
  {
    const uint64_t Entry = CodeBase + 0x140u;
    const auto Both = CaptureBoth("LoadMem", Entry, sizeof(LoadMemCode), 2u);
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
    const auto Both = CaptureBoth("Store2", Entry, sizeof(Store2Code), 3u);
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

    PreM.ReadOnly = true; PostM.ReadOnly = true;
    PreM.Writes = 0u; PostM.Writes = 0u;
    InS.Gpr[0] = 0x9999'aaaa'bbbb'ccccULL;
    AssertPreRAPostRADiffMatch("Store2-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    CHECK(Rd64(PreDataPage + 0x40u) == 0x1111'2222'3333'4444ULL);

    const auto RoExp = CaptureBoth("Store2-ExportRO", Entry, sizeof(Store2Code), 3u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 8: add %rsi, %rdi; mov %rdi, %rax; jmp +0x20 (exact NZCV+PF+AF diff oracle)
  const DualExport AddBoth1 = CaptureBoth("AddFlags-PC1", CodeBase + 0x1c0u, sizeof(AddFlagsCode), 3u);
  {
    const uint64_t Entry = CodeBase + 0x1c0u;
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x0fULL; InS.Gpr[6] = 0x01ULL;
    AssertPreRAPostRADiffMatch("AddFlags-AF", AddBoth1.Pre, AddBoth1.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(AddFlagsCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x10ULL && OutS.Gpr[7] == 0x10ULL);

    InS.Gpr[7] = 0xffff'ffff'ffff'ffffULL; InS.Gpr[6] = 0x01ULL;
    AssertPreRAPostRADiffMatch("AddFlags-CarryZero", AddBoth1.Pre, AddBoth1.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(AddFlagsCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0ULL && OutS.Gpr[7] == 0ULL);
  }

  // Case 9: cmp %rsi, %rdi; je +0x20 (DirectJcc taken + fallthrough + exact flags!)
  {
    const uint64_t Entry = CodeBase + 0x200u;
    const auto Both = CaptureBoth("CmpJe", Entry, sizeof(CmpJeCode), 2u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 42ULL; InS.Gpr[6] = 42ULL;
    AssertPreRAPostRADiffMatch("CmpJe-Taken", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmpJeCode) + 0x20ULL, 2u, OutS);
    InS.Gpr[7] = 42ULL; InS.Gpr[6] = 43ULL;
    AssertPreRAPostRADiffMatch("CmpJe-Fallthrough", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmpJeCode), 2u, OutS);
  }

  // Case 10: cmp %rsi, %rdi; cmovne %rdx, %rax; jmp +0x20 (OP_SELECT / OP_NZCVSELECT)
  {
    const uint64_t Entry = CodeBase + 0x240u;
    const auto Both = CaptureBoth("CmovNe", Entry, sizeof(CmovNeCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 10ULL; InS.Gpr[6] = 20ULL; InS.Gpr[0] = 0x1111ULL; InS.Gpr[2] = 0x2222ULL;
    AssertPreRAPostRADiffMatch("CmovNe-Taken", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmovNeCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x2222ULL);

    InS.Gpr[7] = 10ULL; InS.Gpr[6] = 10ULL;
    AssertPreRAPostRADiffMatch("CmovNe-NotTaken", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmovNeCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x1111ULL);
  }

  // Case 11: call +0x20 (CallRel + RO stack rollback + ReadOnlyMemory reject + provenance!)
  {
    const uint64_t Entry = CodeBase + 0x280u;
    const auto Both = CaptureBoth("CallRel", Entry, sizeof(CallRelCode), 1u);
    std::memset(PreDataPage, 0xaa, 4096u);
    std::memset(PostDataPage, 0xaa, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[4] = DataBase + 0x200u; // RSP
    AssertPreRAPostRADiffMatch("CallRel-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + 0x25ULL, 1u, OutS);
    CHECK(OutS.Gpr[4] == DataBase + 0x1f8ULL);
    CHECK(Rd64(PreDataPage + 0x1f8u) == Entry + 5ULL);
    CHECK(PreM.Writes == 1u);
    CHECK(Both.Pre.TermKind == static_cast<uint8_t>(Wafex::ColdIR::Cir3TermKind::CallRel));
    CHECK(Both.Prov.HeaderTakenIsPcRel && Both.Prov.HeaderTakenEntryOffset == 0x25);
    CHECK(Both.Prov.HeaderFallthroughIsPcRel && Both.Prov.HeaderFallthroughEntryOffset == 5);
    CHECK(Both.Prov.BodyEntries.empty());

    // RO stack page: MUST leave RSP & memory untouched!
    const uint64_t PrevWord = 0xdeadbeef12345678ULL;
    Wr64(PreDataPage + 0x1f8u, PrevWord);
    Wr64(PostDataPage + 0x1f8u, PrevWord);
    PreM.ReadOnly = true; PostM.ReadOnly = true;
    PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("CallRel-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    CHECK(OutS.Gpr[4] == DataBase + 0x200u && Rd64(PreDataPage + 0x1f8u) == PrevWord);

    const auto RoExp = CaptureBoth("CallRel-ExportRO", Entry, sizeof(CallRelCode), 1u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 12: push rbx; mov rax, rbx; add rax, 10; pop rbx; ret
  {
    const uint64_t Entry = CodeBase + 0x2c0u;
    const auto Both = CaptureBoth("PushPopRet", Entry, sizeof(PushPopRetCode), 5u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    const uint64_t RetRip = 0x400500ULL;
    Wr64(PreDataPage + 0x200u, RetRip);
    Wr64(PostDataPage + 0x200u, RetRip);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[3] = 0x32ULL; // RBX = 50
    InS.Gpr[4] = DataBase + 0x200u; // RSP -> [RSP] = RetRip
    AssertPreRAPostRADiffMatch("PushPopRet-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, RetRip, 5u, OutS);
    CHECK(OutS.Gpr[0] == 0x3cULL && OutS.Gpr[3] == 0x32ULL && OutS.Gpr[4] == DataBase + 0x208ULL);

    // RO stack fault: push fails in Phase 2, leaving RSP & memory untouched!
    PreM.ReadOnly = true; PostM.ReadOnly = true;
    PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("PushPopRet-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    CHECK(OutS.Gpr[4] == DataBase + 0x200u && OutS.Gpr[3] == 0x32ULL);

    const auto RoExp = CaptureBoth("PushPopRet-ExportRO", Entry, sizeof(PushPopRetCode), 5u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 13: ret
  {
    const uint64_t Entry = CodeBase + 0x300u;
    const auto Both = CaptureBoth("RetOnly", Entry, sizeof(RetOnlyCode), 1u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    const uint64_t RetRip = 0x400700ULL;
    Wr64(PreDataPage + 0x100u, RetRip);
    Wr64(PostDataPage + 0x100u, RetRip);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[4] = DataBase + 0x100u;
    AssertPreRAPostRADiffMatch("RetOnly-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, RetRip, 1u, OutS);
    CHECK(OutS.Gpr[4] == DataBase + 0x108ULL);

    PreM.Writes = 0u; PostM.Writes = 0u;
    InS.Gpr[4] = 0x7000'0000'0000ULL;
    AssertPreRAPostRADiffMatch("RetOnly-Fault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
  }

  // Case 14: push rbx; pop rax; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x340u;
    const auto Both = CaptureBoth("PushPopJmp", Entry, sizeof(PushPopJmpCode), 3u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[3] = 0xcafe'babe'1234'5678ULL;
    InS.Gpr[4] = DataBase + 0x300u;
    AssertPreRAPostRADiffMatch("PushPopJmp-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(PushPopJmpCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == InS.Gpr[3] && OutS.Gpr[4] == InS.Gpr[4]);

    PreM.ReadOnly = true; PostM.ReadOnly = true;
    PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("PushPopJmp-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
  }

  // Case 15: Negative real-FEX: call *%rsp and jmp *%rax MUST fail closed.
  {
    const auto CallRspBoth = CaptureBoth("CallRsp-Neg", CodeBase + 0x380u, sizeof(CallRspCode), 1u);
    CHECK(!CallRspBoth.Pre.Success);
    const auto IndBoth = CaptureBoth("IndJmp-Neg", CodeBase + 0x3c0u, sizeof(IndJmpCode), 1u);
    CHECK(!IndBoth.Pre.Success);
  }

  // Case 16: Real-FEX two-address PC-relative provenance test (PC1 vs PC2).
  {
    // 16a: Header-only (MovCopy & AddFlags) -> BodyEntries empty, body bytes IDENTICAL.
    const DualExport MovBoth2 = CaptureBoth("MovCopy-PC2", CodeBase + 0x400u, sizeof(MovCopyCode), 3u);
    CHECK(MovBoth1.Pre.Success && MovBoth2.Pre.Success);
    CHECK(MovBoth1.Prov.BodyEntries.empty() && MovBoth2.Prov.BodyEntries.empty());
    CHECK(MovBoth1.Prov.HeaderTakenIsPcRel && MovBoth2.Prov.HeaderTakenIsPcRel);
    CHECK(MovBoth1.Prov.HeaderTakenEntryOffset == MovBoth2.Prov.HeaderTakenEntryOffset);
    CHECK(MovBoth1.Pre.Cir3Bytes.size() == MovBoth2.Pre.Cir3Bytes.size());
    CHECK(std::memcmp(MovBoth1.Pre.Cir3Bytes.data() + Wafex::ColdIR::kCir3HeaderBytes,
                      MovBoth2.Pre.Cir3Bytes.data() + Wafex::ColdIR::kCir3HeaderBytes,
                      MovBoth1.Pre.Cir3Bytes.size() - Wafex::ColdIR::kCir3HeaderBytes) == 0);

    const DualExport AddBoth2 = CaptureBoth("AddFlags-PC2", CodeBase + 0x440u, sizeof(AddFlagsCode), 3u);
    CHECK(AddBoth1.Pre.Success && AddBoth2.Pre.Success);
    CHECK(AddBoth1.Prov.BodyEntries.empty() && AddBoth2.Prov.BodyEntries.empty());
    CHECK(AddBoth1.Prov.HeaderTakenIsPcRel && AddBoth2.Prov.HeaderTakenIsPcRel);
    CHECK(AddBoth1.Prov.HeaderTakenEntryOffset == AddBoth2.Prov.HeaderTakenEntryOffset);
    CHECK(AddBoth1.Pre.Cir3Bytes.size() == AddBoth2.Pre.Cir3Bytes.size());
    CHECK(std::memcmp(AddBoth1.Pre.Cir3Bytes.data() + Wafex::ColdIR::kCir3HeaderBytes,
                      AddBoth2.Pre.Cir3Bytes.data() + Wafex::ColdIR::kCir3HeaderBytes,
                      AddBoth1.Pre.Cir3Bytes.size() - Wafex::ColdIR::kCir3HeaderBytes) == 0);

    // 16b: Body-PC-rel (lea rax, [rip+0x10]; mov rcx, [rip+0x19]; jmp +0x20) at PC1 vs PC2.
    const uint64_t PC1 = CodeBase + 0x500u;
    const uint64_t PC2 = CodeBase + 0x600u;
    const DualExport Rip1 = CaptureBoth("LeaMovRip-PC1", PC1, sizeof(LeaMovRipCode), 3u);
    const DualExport Rip2 = CaptureBoth("LeaMovRip-PC2", PC2, sizeof(LeaMovRipCode), 3u);
    CHECK(Rip1.Pre.Success && Rip2.Pre.Success);
    CHECK(Rip1.Prov.HeaderTakenIsPcRel && Rip2.Prov.HeaderTakenIsPcRel);
    CHECK(Rip1.Prov.HeaderTakenEntryOffset == 0x30 && Rip2.Prov.HeaderTakenEntryOffset == 0x30);
    CHECK(Rip1.Prov.BodyEntries.size() >= 2u);
    CHECK(Rip1.Prov.BodyEntries.size() == Rip2.Prov.BodyEntries.size());
    for (size_t i = 0; i < Rip1.Prov.BodyEntries.size(); ++i) {
      const auto& E1 = Rip1.Prov.BodyEntries[i];
      const auto& E2 = Rip2.Prov.BodyEntries[i];
      CHECK(E1.RecordIndex == E2.RecordIndex);
      CHECK(E1.Width == E2.Width);
      CHECK(E1.Kind == E2.Kind);
      CHECK(E1.Field == E2.Field);
      CHECK(E1.EntryOffset == E2.EntryOffset);
      const uint64_t Imm1 = ReadCir3RecImm(Rip1.Pre.Cir3Bytes, E1.RecordIndex);
      const uint64_t Imm2 = ReadCir3RecImm(Rip2.Pre.Cir3Bytes, E2.RecordIndex);
      CHECK(Imm1 == PC1 + static_cast<uint64_t>(E1.EntryOffset));
      CHECK(Imm2 == PC2 + static_cast<uint64_t>(E2.EntryOffset));
    }
    TestMem CodeMemPre {CodePage, CodeBase, 4096u, true, 0u};
    TestMem CodeMemPost {CodePage, CodeBase, 4096u, true, 0u};
    ExecState InS {}, Out1 {}, Out2 {};
    AssertPreRAPostRADiffMatch("LeaMovRip-PC1", Rip1.Pre, Rip1.Post, PC1, InS, &CodeMemPre, &CodeMemPost, true,
                               1, PC1 + 0x30ULL, 3u, Out1);
    CHECK(Out1.Gpr[0] == PC1 + 0x17ULL && Out1.Gpr[1] == RipMagic1);
    AssertPreRAPostRADiffMatch("LeaMovRip-PC2", Rip2.Pre, Rip2.Post, PC2, InS, &CodeMemPre, &CodeMemPost, true,
                               1, PC2 + 0x30ULL, 3u, Out2);
    CHECK(Out2.Gpr[0] == PC2 + 0x17ULL && Out2.Gpr[1] == RipMagic2);
  }

  Ctx->DestroyThread(Thread);
  Ctx.reset();
  FEXCore::Config::Shutdown();
  munmap(CP, 4096u);
  munmap(DP1, 4096u);
  munmap(DP2, 4096u);
  std::printf("[PASS] TestColdIRPreRAExport real-FEX Pre-RA vs Post-RA diff oracle + PC-rel provenance (16 groups)\n");
  std::fflush(stdout);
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
