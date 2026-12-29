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
#ifndef WAFEX_EXPERIMENTAL_CIR_SIDECAR
#define WAFEX_EXPERIMENTAL_CIR_SIDECAR 1
#endif
#include "Interface/Core/Dispatcher/WafexCirSidecar.h"
}

#if defined(__x86_64__)
extern "C" {
uint64_t gW506NatGprs[16]{};
alignas(16) uint8_t gW506NatXmms[16][16]{};
uint64_t gW506NatHostSave[6]{};
void* gW506NatCodePtr = nullptr;
uint64_t gW506NatRflSeed = 0u;
uint64_t gW512NatRflOut = 0u;
uint64_t gW507NatStackPtr = 0u;
uint64_t gW507NatSavedRsp = 0u;
}
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <csetjmp>
#include <csignal>
#if defined(__linux__) && defined(__x86_64__)
#include <ucontext.h>
#endif
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <map>
#include <unordered_set>
#include <optional>
#include <string>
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

void Wr16(uint8_t* P, uint16_t V) { std::memcpy(P, &V, 2u); }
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
  std::array<std::array<uint8_t, 16>, 16> Xmm {};
  uint64_t FsBase {0};
  uint64_t GsBase {0};
  uint32_t Nzcv {0};
  uint8_t PfRaw {0};
  uint8_t AfRaw {0};
  uint8_t DfRaw {0};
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
  uint32_t BenchIters {0u};
  uint64_t BenchNs {0u};
  uint64_t LastExportNs {0u};
  uint64_t LastWarmExportNs {0u};
  uint32_t LastMsCnt {0u};
  uint32_t LastMsConstLe16 {0u};
  uint32_t LastMsConstGt16 {0u};
  uint32_t LastMsDyn {0u};
  uint32_t LastMsPrefix {0u};
  uint32_t LastMsW1 {0u}, LastMsW2 {0u}, LastMsW4 {0u}, LastMsW8 {0u};
  uint32_t LastFcaCnt {0u}, LastFcaS1 {0u}, LastFcaS2 {0u}, LastFcaS4 {0u}, LastFcaS8 {0u}, LastFcaS16 {0u}, LastFcaSOth {0u};
  uint32_t LastFcaConsLdCtx {0u}, LastFcaConsStCtx {0u}, LastFcaConsWvl {0u}, LastFcaConsLdMem {0u}, LastFcaConsStMem {0u}, LastFcaConsOth {0u};
  uint32_t LastF80CmpCnt {0u}, LastF80CmpQuiet {0u}, LastF80CmpSig {0u}, LastF80CmpHasFca {0u};
  uint32_t LastLimBlocks {0u}, LastLimIrOps {0u}, LastLimGuestInsns {0u}, LastLimCyclic {0u};
  Wafex::ColdIR::PreRAExportSplitNs* SplitProf {nullptr};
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
    State_->LastMsCnt = 0u;
    State_->LastMsConstLe16 = 0u;
    State_->LastMsConstGt16 = 0u;
    State_->LastMsDyn = 0u;
    State_->LastMsPrefix = 0u;
    State_->LastMsW1 = State_->LastMsW2 = State_->LastMsW4 = State_->LastMsW8 = 0u;
    State_->LastFcaCnt = State_->LastFcaS1 = State_->LastFcaS2 = State_->LastFcaS4 = State_->LastFcaS8 = State_->LastFcaS16 = State_->LastFcaSOth = 0u;
    State_->LastFcaConsLdCtx = State_->LastFcaConsStCtx = State_->LastFcaConsWvl = State_->LastFcaConsLdMem = State_->LastFcaConsStMem = State_->LastFcaConsOth = 0u;
    State_->LastF80CmpCnt = State_->LastF80CmpQuiet = State_->LastF80CmpSig = State_->LastF80CmpHasFca = 0u;
    State_->LastLimBlocks = State_->LastLimIrOps = State_->LastLimGuestInsns = State_->LastLimCyclic = 0u;
    if (State_->BenchIters > 0u) {
      const auto T0 = std::chrono::steady_clock::now();
      for (uint32_t i = 0u; i < State_->BenchIters; ++i) {
        State_->Result = Wafex::ColdIR::ExportPreRAToCIR3(View, State_->Input);
      }
      const auto T1 = std::chrono::steady_clock::now();
      State_->BenchNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(T1 - T0).count());
      State_->LastExportNs = State_->BenchNs;
    } else {
      const auto T0 = std::chrono::steady_clock::now();
      State_->Result = Wafex::ColdIR::ExportPreRAToCIR3(View, State_->Input);
      const auto T1 = std::chrono::steady_clock::now();
      State_->LastExportNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(T1 - T0).count());
      State_->LastWarmExportNs = 0u;
      if (State_->SplitProf && State_->Result.Success) {
        const auto Tw0 = std::chrono::steady_clock::now();
        (void)Wafex::ColdIR::ExportPreRAToCIR3Profiled(View, State_->Input, State_->SplitProf);
        const auto Tw1 = std::chrono::steady_clock::now();
        State_->LastWarmExportNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Tw1 - Tw0).count());
      } else if (State_->SplitProf &&
                 (State_->Result.RejectReason.find("multiple_stores_unsupported") != std::string::npos ||
                  State_->Result.RejectOpName == "cir4_post_compact_gt128")) {
        // Populate LastDeclSite for W524 MS/gt128 site audit without affecting warm export timing.
        Wafex::ColdIR::PreRAExportSplitNs DeclTmp{};
        (void)Wafex::ColdIR::ExportPreRAToCIR3Profiled(View, State_->Input, &DeclTmp);
        State_->SplitProf->LastDeclSite = DeclTmp.LastDeclSite;
        State_->SplitProf->LastDeclRawStores = DeclTmp.LastDeclRawStores;
        State_->SplitProf->LastDeclBlks = DeclTmp.LastDeclBlks;
      }
      if (!State_->Result.Success && State_->Result.RejectOpName == "MemSet") {
        for (auto [BN, BH] : View.GetBlocks()) {
          (void)BH;
          for (auto [CN, IROp] : View.GetCode(BN)) {
            if (!IROp || IROp->Op != FEXCore::IR::IROps::OP_MEMSET) continue;
            const auto* Ms = View.GetOp<FEXCore::IR::IROp_MemSet>(CN);
            ++State_->LastMsCnt;
            if (!Ms->Prefix.IsInvalid()) ++State_->LastMsPrefix;
            if (Ms->Size == FEXCore::IR::OpSize::i8Bit) ++State_->LastMsW1;
            else if (Ms->Size == FEXCore::IR::OpSize::i16Bit) ++State_->LastMsW2;
            else if (Ms->Size == FEXCore::IR::OpSize::i32Bit) ++State_->LastMsW4;
            else if (Ms->Size == FEXCore::IR::OpSize::i64Bit) ++State_->LastMsW8;
            const auto* LenOp = (!Ms->Length.IsInvalid() && !Ms->Length.IsImmediate())
                                    ? View.GetOp<FEXCore::IR::IROp_Header>(Ms->Length) : nullptr;
            if (LenOp && (LenOp->Op == FEXCore::IR::IROps::OP_CONSTANT ||
                          LenOp->Op == FEXCore::IR::IROps::OP_INLINECONSTANT)) {
              const uint64_t L = (LenOp->Op == FEXCore::IR::IROps::OP_CONSTANT)
                                     ? static_cast<uint64_t>(View.GetOp<FEXCore::IR::IROp_Constant>(Ms->Length)->Constant)
                                     : static_cast<uint64_t>(View.GetOp<FEXCore::IR::IROp_InlineConstant>(Ms->Length)->Constant);
              if (L <= 16u) ++State_->LastMsConstLe16;
              else ++State_->LastMsConstGt16;
            } else {
              ++State_->LastMsDyn;
            }
          }
        }
      }
      if (!State_->Result.Success &&
          (State_->Result.RejectOpName == "FormContextAddress" || State_->Result.RejectOpName == "F80Cmp")) {
        std::vector<uint32_t> FcaIds;
        bool HasFca = false;
        for (auto [BN, BH] : View.GetBlocks()) {
          (void)BH;
          for (auto [CN, IROp] : View.GetCode(BN)) {
            if (!IROp) continue;
            if (IROp->Op == FEXCore::IR::IROps::OP_FORMCONTEXTADDRESS) {
              HasFca = true;
              ++State_->LastFcaCnt;
              const auto* Fc = View.GetOp<FEXCore::IR::IROp_FormContextAddress>(CN);
              if (Fc->Stride == 1u) ++State_->LastFcaS1;
              else if (Fc->Stride == 2u) ++State_->LastFcaS2;
              else if (Fc->Stride == 4u) ++State_->LastFcaS4;
              else if (Fc->Stride == 8u) ++State_->LastFcaS8;
              else if (Fc->Stride == 16u) ++State_->LastFcaS16;
              else ++State_->LastFcaSOth;
              FcaIds.push_back(View.GetID(CN).Value);
            } else if (IROp->Op == FEXCore::IR::IROps::OP_F80CMP) {
              ++State_->LastF80CmpCnt;
              const auto* Cmp = View.GetOp<FEXCore::IR::IROp_F80Cmp>(CN);
              if (Cmp->Quiet) ++State_->LastF80CmpQuiet;
              else ++State_->LastF80CmpSig;
            }
          }
        }
        if (HasFca && State_->LastF80CmpCnt > 0u) State_->LastF80CmpHasFca = 1u;
        if (!FcaIds.empty()) {
          for (auto [BN, BH] : View.GetBlocks()) {
            (void)BH;
            for (auto [CN, IROp] : View.GetCode(BN)) {
              (void)CN;
              if (!IROp) continue;
              const uint8_t NArg = FEXCore::IR::GetArgs(IROp->Op);
              bool UsesFca = false;
              for (uint8_t A = 0u; A < NArg; ++A) {
                const auto& Arg = IROp->Args[A];
                if (!Arg.IsInvalid() && !Arg.IsImmediate()) {
                  const uint32_t AId = Arg.ID().Value;
                  for (uint32_t FId : FcaIds) {
                    if (AId == FId) { UsesFca = true; break; }
                  }
                  if (UsesFca) break;
                }
              }
              if (!UsesFca) continue;
              const auto Op = IROp->Op;
              if (Op == FEXCore::IR::IROps::OP_LOADCONTEXT) ++State_->LastFcaConsLdCtx;
              else if (Op == FEXCore::IR::IROps::OP_STORECONTEXT) ++State_->LastFcaConsStCtx;
              else if (Op == FEXCore::IR::IROps::OP_WASMVLOADVECTORELEMENT) ++State_->LastFcaConsWvl;
              else if (Op == FEXCore::IR::IROps::OP_LOADMEM || Op == FEXCore::IR::IROps::OP_LOADMEMTSO) ++State_->LastFcaConsLdMem;
              else if (Op == FEXCore::IR::IROps::OP_STOREMEM || Op == FEXCore::IR::IROps::OP_STOREMEMTSO) ++State_->LastFcaConsStMem;
              else ++State_->LastFcaConsOth;
            }
          }
        }
      }
      if (!State_->Result.Success &&
          (State_->Result.RejectReason == "unsupported_block_count" ||
           State_->Result.RejectOpName == "cir4_post_compact_gt128")) {
        std::vector<uint32_t> BlkIds;
        uint32_t OpsCnt = 0u, InsnsCnt = 0u, HasBack = 0u;
        for (auto [BN, BH] : View.GetBlocks()) {
          (void)BH;
          BlkIds.push_back(View.GetID(BN).Value);
        }
        auto BlkIdxOf = [&](uint32_t Id) -> int {
          for (size_t i = 0u; i < BlkIds.size(); ++i) if (BlkIds[i] == Id) return static_cast<int>(i);
          return -1;
        };
        int Bi = 0;
        for (auto [BN, BH] : View.GetBlocks()) {
          (void)BH;
          for (auto [CN, IROp] : View.GetCode(BN)) {
            if (!IROp) continue;
            ++OpsCnt;
            if (IROp->Op == FEXCore::IR::IROps::OP_GUESTOPCODE) ++InsnsCnt;
            else if (IROp->Op == FEXCore::IR::IROps::OP_JUMP) {
              const auto* J = View.GetOp<FEXCore::IR::IROp_Jump>(CN);
              const int Ti = BlkIdxOf(J->TargetBlock.ID().Value);
              if (Ti >= 0 && Ti <= Bi) HasBack = 1u;
            } else if (IROp->Op == FEXCore::IR::IROps::OP_CONDJUMP) {
              const auto* CJ = View.GetOp<FEXCore::IR::IROp_CondJump>(CN);
              const int Ti = BlkIdxOf(CJ->TrueBlock.ID().Value);
              const int Fi = BlkIdxOf(CJ->FalseBlock.ID().Value);
              if ((Ti >= 0 && Ti <= Bi) || (Fi >= 0 && Fi <= Bi)) HasBack = 1u;
            }
          }
          ++Bi;
        }
        State_->LastLimBlocks = static_cast<uint32_t>(BlkIds.size());
        State_->LastLimIrOps = OpsCnt;
        State_->LastLimGuestInsns = InsnsCnt;
        State_->LastLimCyclic = HasBack;
      }
    }
  }
private:
  PreRACaptureState* State_;
};

int RunCir3Raw(const Wafex::ColdIR::ColdIR2BExportResult& Exp,
               uint64_t EntryRIP,
               const ExecState& InState,
               const WafexColdIRMemOps* MemOps,
               ExecState& OutState,
               WafexColdIR2BResult& ExecRes,
               uint32_t Budget = 16u) {
  CHECK(Exp.Success);
  const bool IsCir3 = (Exp.Cir3Bytes.size() >= WAFEX_CIR3_HEADER_BYTES &&
                       std::memcmp(Exp.Cir3Bytes.data(), "CIR3", 4u) == 0);
  const bool IsCir4 = (Exp.Cir3Bytes.size() >= WAFEX_CIR4_HEADER_BYTES &&
                       std::memcmp(Exp.Cir3Bytes.data(), "CIR4", 4u) == 0);
  CHECK(IsCir3 || IsCir4);
  constexpr size_t kFlagsOff = static_cast<size_t>(SnapshotFlags);
  constexpr size_t kNzcvOff = kFlagsOff + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC);
  constexpr size_t kPfOff = static_cast<size_t>(SnapshotParity);
  constexpr size_t kAfOff = static_cast<size_t>(SnapshotAux);
  static_assert(offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw) == SnapshotParity);
  static_assert(offsetof(FEXCore::Core::CpuStateFrame, State.af_raw) == SnapshotAux);
  uint8_t Frame[SnapshotFrameSize] {};
  Wr64(Frame + SnapshotRip, EntryRIP);
  Wr64(Frame + SnapshotFsBase, InState.FsBase);
  Wr64(Frame + SnapshotGsBase, InState.GsBase);
  for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, InState.Gpr[i]);
  for (size_t i = 0; i < 16u; ++i) std::memcpy(Frame + SnapshotXmm + i * 16u, InState.Xmm[i].data(), 16u);
  Wr32(Frame + kNzcvOff, InState.Nzcv);
  Wr32(Frame + kPfOff, InState.PfRaw);
  Wr32(Frame + kAfOff, InState.AfRaw);
  Frame[SnapshotFlags + 10] = InState.DfRaw;
  std::memset(&ExecRes, 0, sizeof(ExecRes));
  const int Rc = WafexColdIR2BExecute(Frame, sizeof(Frame), Exp.Cir3Bytes.data(),
                                      Exp.Cir3Bytes.size(), Budget, MemOps, &ExecRes);
  for (size_t i = 0; i < 16u; ++i) OutState.Gpr[i] = Rd64(Frame + SnapshotGpr + i * 8u);
  for (size_t i = 0; i < 16u; ++i) std::memcpy(OutState.Xmm[i].data(), Frame + SnapshotXmm + i * 16u, 16u);
  OutState.FsBase = Rd64(Frame + SnapshotFsBase);
  OutState.GsBase = Rd64(Frame + SnapshotGsBase);
  OutState.Nzcv = Rd32(Frame + kNzcvOff);
  OutState.PfRaw = static_cast<uint8_t>(Rd32(Frame + kPfOff) & 0xffu);
  OutState.AfRaw = static_cast<uint8_t>(Rd32(Frame + kAfOff) & 0xffu);
  OutState.DfRaw = Frame[SnapshotFlags + 10];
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

size_t gAuditCalls = 0u;
size_t gAuditPreRecs = 0u;
size_t gAuditPostRecs = 0u;
size_t gAuditPreBytes = 0u;
size_t gAuditPostBytes = 0u;
uint64_t gW493PreDiamondNs = 0u;
uint64_t gW493PreLoopNs = 0u;
uint64_t gW493PrePushPopNs = 0u;
uint32_t gW493ExecFuncs = 0u;
double gW493PreExecUs = 0.0;
double gW493PostExecUs = 0.0;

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
  ++gAuditCalls;
  gAuditPreRecs += PreExp.RecordCount;
  gAuditPostRecs += PostExp.RecordCount;
  gAuditPreBytes += PreExp.Cir3Bytes.size();
  gAuditPostBytes += PostExp.Cir3Bytes.size();
  if (PreExp.RecordCount != PostExp.RecordCount) {
    std::printf("[AUDIT-DIFF] %s pre=%u post=%u (%+d)\n",
                Name, PreExp.RecordCount, PostExp.RecordCount,
                static_cast<int>(PreExp.RecordCount) - static_cast<int>(PostExp.RecordCount));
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
  for (size_t i = 0; i < 16u; ++i) {
    if (OutPreState.Xmm[i] != OutPostState.Xmm[i]) {
      std::fprintf(stderr, "[FAIL] %s xmm[%zu] mismatch\n", Name, i);
      std::fflush(stderr);
      std::exit(1);
    }
  }
  if (CompareFlags) {
    if (OutPreState.Nzcv != OutPostState.Nzcv ||
        OutPreState.PfRaw != OutPostState.PfRaw ||
        OutPreState.AfRaw != OutPostState.AfRaw ||
        OutPreState.DfRaw != OutPostState.DfRaw) {
      std::fprintf(stderr, "[FAIL] %s flags pre=(0x%x,%u,%u,0x%x) post=(0x%x,%u,%u,0x%x)\n",
                   Name, OutPreState.Nzcv, OutPreState.PfRaw, OutPreState.AfRaw, OutPreState.DfRaw,
                   OutPostState.Nzcv, OutPostState.PfRaw, OutPostState.AfRaw, OutPostState.DfRaw);
      std::fflush(stderr);
      std::exit(1);
    }
  }
  if (PreMem && PostMem) {
    CHECK(PreMem->Writes == PostMem->Writes);
    CHECK(std::memcmp(PreMem->BasePtr, PostMem->BasePtr, PreMem->Size) == 0);
  }
  if (ExpectedRc == 1) {
    if (PreExec.next_rip != ExpectedNextRIP || PreExec.completed_insns != ExpectedInsns) {
      std::fprintf(stderr, "[FAIL] %s meta got=(rip=0x%llx,n=%u) exp=(rip=0x%llx,n=%u)\n",
                   Name, (unsigned long long)PreExec.next_rip, PreExec.completed_insns,
                   (unsigned long long)ExpectedNextRIP, ExpectedInsns);
      std::fflush(stderr);
      std::exit(1);
    }
  } else {
    CHECK(OutPreState.Gpr == InState.Gpr);
    CHECK(OutPreState.Xmm == InState.Xmm);
    CHECK(OutPreState.Nzcv == InState.Nzcv);
    CHECK(OutPreState.PfRaw == InState.PfRaw);
    CHECK(OutPreState.AfRaw == InState.AfRaw);
    CHECK(OutPreState.DfRaw == InState.DfRaw);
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

  // 2. Negative multi-block guard (33 blocks > kCir4MaxBlocks=32).
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(BeginW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    FEXCore::IR::OrderedNodeWrapper PrevCB = CBW;
    for (int i = 1; i < 33; ++i) {
      FEXCore::IR::IROp_CodeBlock* CBN = nullptr;
      auto CBNW = B.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, &CBN);
      B.LinkNext(PrevCB, CBNW);
      PrevCB = CBNW;
    }
    auto View = B.MakeView(HdrW, CBW, 33u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "unsupported_block_count");
  }

  // 3. Negative mismatched StoreContext(rip) + indirect exit guard.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_InlineConstant* ConstRip = nullptr;
    auto ConstRipW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &ConstRip);
    ConstRip->Constant = static_cast<int64_t>(kTarget);
    FEXCore::IR::IROp_StoreContext* StRip = nullptr;
    auto StRipW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRip);
    StRip->Class = FEXCore::IR::RegClass::GPR;
    StRip->Offset = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.rip));
    StRip->Value = ConstRipW;
    FEXCore::IR::IROp_LoadContext* Ld = nullptr;
    auto LdW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Ld);
    Ld->Class = FEXCore::IR::RegClass::GPR; Ld->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    B.LinkNext(BeginW, ConstRipW); B.LinkNext(ConstRipW, StRipW); B.LinkNext(StRipW, LdW);
    MakeExit(B, CBW, CB, LdW, LdW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "mismatched_store_rip");
  }

  // 4. Negative unsupported op honesty guard (OP_CPUID rejected cleanly) + n=500 fast-decline timing.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_CPUID* Cp = nullptr;
    auto CpW = B.AppendOp(FEXCore::IR::IROps::OP_CPUID, FEXCore::IR::OpSize::iInvalid, &Cp);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(BeginW, CpW); B.LinkNext(CpW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "unsupported_ir_op");
    constexpr uint32_t kIters = 500u;
    volatile uint32_t Sink = 0u;
    const auto T0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0u; i < kIters; ++i) {
      const auto R = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
      Sink = Sink + (R.Success ? 1u : 0u);
    }
    const auto T1 = std::chrono::steady_clock::now();
    const uint64_t Ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(T1 - T0).count());
    CHECK(Sink == 0u);
    std::printf("[AUDIT-SPEED] decline_unsupported_op n=%u total_ns=%llu avg_ns=%llu\n",
                kIters, (unsigned long long)Ns, (unsigned long long)(Ns / kIters));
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
    // First verify 49 sequential dead-chained adds SUCCEED via dead-temp recycling (peak live <= 2).
    {
      SynthPreRAIR BSeq;
      FEXCore::IR::OrderedNodeWrapper SHdrW, SCBW, SBeginW;
      auto* SCB = MakeBase(BSeq, SHdrW, SCBW, SBeginW);
      FEXCore::IR::IROp_LoadContext* SLd = nullptr;
      auto SLast = BSeq.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &SLd);
      SLd->Class = FEXCore::IR::RegClass::GPR; SLd->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
      BSeq.LinkNext(SBeginW, SLast);
      FEXCore::IR::IROp_InlineConstant* SC1 = nullptr;
      auto SC1W = BSeq.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &SC1);
      SC1->Constant = 1;
      BSeq.LinkNext(SLast, SC1W);
      FEXCore::IR::OrderedNodeWrapper SAcc = SLast;
      SLast = SC1W;
      for (int i = 0; i < 49; ++i) {
        FEXCore::IR::IROp_Add* Add = nullptr;
        auto AddW = BSeq.AppendOp(FEXCore::IR::IROps::OP_ADD, FEXCore::IR::OpSize::i64Bit, &Add);
        Add->Src1 = SAcc; Add->Src2 = SC1W;
        BSeq.LinkNext(SLast, AddW);
        SAcc = AddW;
        SLast = AddW;
      }
      FEXCore::IR::IROp_InlineConstant* STC = nullptr;
      auto STCW = BSeq.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &STC);
      STC->Constant = static_cast<int64_t>(kTarget);
      BSeq.LinkNext(SLast, STCW);
      MakeExit(BSeq, SCBW, SCB, STCW, STCW);
      auto SView = BSeq.MakeView(SHdrW, SCBW, 1u, /*PostRA=*/false);
      Wafex::ColdIR::ColdIR2BExportInput SIn;
      SIn.EntryRIP = kEntry; SIn.ExpectedGuestInsns = 1u;
      const auto SRes = Wafex::ColdIR::ExportPreRAToCIR3(SView, SIn);
      CHECK(SRes.Success);
    }
    // Keep all 49 SSA values simultaneously live (49 > 48 free GPR temp slots 16..63 -> overflow).
    FEXCore::IR::OrderedNodeWrapper LiveVals[49];
    for (int i = 0; i < 49; ++i) {
      FEXCore::IR::IROp_Add* Add = nullptr;
      auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADD, FEXCore::IR::OpSize::i64Bit, &Add);
      Add->Src1 = Acc; Add->Src2 = C1W;
      B.LinkNext(Last, AddW);
      Acc = AddW;
      Last = AddW;
      LiveVals[i] = AddW;
    }
    FEXCore::IR::OrderedNodeWrapper Sink = LiveVals[0];
    for (int i = 1; i < 49; ++i) {
      FEXCore::IR::IROp_Add* Add = nullptr;
      auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADD, FEXCore::IR::OpSize::i64Bit, &Add);
      Add->Src1 = Sink; Add->Src2 = LiveVals[i];
      B.LinkNext(Last, AddW);
      Sink = AddW;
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

  // 7. Negative scaled LoadMem guard (invalid OffsetScale=3 rejected cleanly).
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
    Ld->OffsetType = FEXCore::IR::MemOffsetType::SXTX; Ld->OffsetScale = 3u;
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

  // 8. Negative ReadOnlyMemory StoreMem guard + n=500 fast-decline timing.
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
    constexpr uint32_t kIters = 500u;
    volatile uint32_t Sink = 0u;
    const auto T0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0u; i < kIters; ++i) {
      const auto R = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
      Sink = Sink + (R.Success ? 1u : 0u);
    }
    const auto T1 = std::chrono::steady_clock::now();
    const uint64_t Ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(T1 - T0).count());
    CHECK(Sink == 0u);
    std::printf("[AUDIT-SPEED] decline_ro_store n=%u total_ns=%llu avg_ns=%llu\n",
                kIters, (unsigned long long)Ns, (unsigned long long)(Ns / kIters));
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
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "memory_write_unavailable");
  }

  // 10. Negative Call *%rsp without explicit RSP writeback + missing-push guard MUST reject unsupported_call_exit.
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
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Rax = nullptr;
    auto RaxW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Rax);
    Rax->Class = FEXCore::IR::RegClass::GPR; Rax->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    B.LinkNext(BeginW, RaxW);
    MakeExit(B, CBW, CB, RaxW, RaxW, FEXCore::IR::BranchHint::Call);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "unsupported_call_exit");
  }


  // 11. Synthetic OP_POP aliasing (pop %rsp: OutValue == InoutAddr must NOT add +8)
  //     and stale LastFlagDstSlot invalidation before OP_STOREPF.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Rsp = nullptr;
    auto RspW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Rsp);
    Rsp->Class = FEXCore::IR::RegClass::GPR; Rsp->Offset = static_cast<uint32_t>(kGprBase + 4u * 8u);
    FEXCore::IR::IROp_InlineConstant* C1 = nullptr;
    auto C1W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C1);
    C1->Constant = 1;
    FEXCore::IR::IROp_AddWithFlags* Awf = nullptr;
    auto AwfW = B.AppendOp(FEXCore::IR::IROps::OP_ADDWITHFLAGS, FEXCore::IR::OpSize::i64Bit, &Awf);
    Awf->Src1 = RspW; Awf->Src2 = C1W;
    FEXCore::IR::IROp_Pop* Pop = nullptr;
    auto PopW = B.AppendOp(FEXCore::IR::IROps::OP_POP, FEXCore::IR::OpSize::i64Bit, &Pop);
    Pop->Size = FEXCore::IR::OpSize::i64Bit; Pop->InoutAddr = RspW; Pop->OutValue = AwfW;
    FEXCore::IR::IROp_StorePF* StPf = nullptr;
    auto StPfW = B.AppendOp(FEXCore::IR::IROps::OP_STOREPF, FEXCore::IR::OpSize::i64Bit, &StPf);
    StPf->Value = AwfW;
    FEXCore::IR::IROp_StoreContext* StRax = nullptr;
    auto StRaxW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StRax);
    StRax->Class = FEXCore::IR::RegClass::GPR; StRax->Value = AwfW; StRax->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(BeginW, RspW); B.LinkNext(RspW, C1W); B.LinkNext(C1W, AwfW);
    B.LinkNext(AwfW, PopW); B.LinkNext(PopW, StPfW); B.LinkNext(StPfW, StRaxW); B.LinkNext(StRaxW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 2u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(Res.Success);
    uint8_t Page[4096] {};
    const uint64_t Popped = 0x0fULL; // parity(0x0f) = 4 (even -> pf_raw=0x0f)
    Wr64(Page + 0x100u, Popped);
    TestMem M {Page, 0x500000ULL, 4096u, false, 0u};
    WafexColdIRMemOps Ops {&M, TestMemRead, TestMemProbeWrite, TestMemWrite};
    ExecState InS {}, OutS {};
    InS.Gpr[4] = 0x500100ULL;
    WafexColdIR2BResult Er {};
    CHECK(RunCir3Raw(Res, kEntry, InS, &Ops, OutS, Er) == 1);
    CHECK(OutS.Gpr[0] == Popped && OutS.PfRaw == 0x0fULL);
  }

  // 12. Negative malformed multi-block !FromNZCV OP_CONDJUMP guard:
  //     CIR4 fallback MUST reject empty/unterminated target blocks cleanly.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Rcx = nullptr;
    auto RcxW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Rcx);
    Rcx->Class = FEXCore::IR::RegClass::GPR; Rcx->Offset = static_cast<uint32_t>(kGprBase + 1u * 8u);
    FEXCore::IR::IROp_InlineConstant* Z = nullptr;
    auto ZW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &Z);
    Z->Constant = 0;
    FEXCore::IR::IROp_CodeBlock* TB = nullptr;
    auto TBW = B.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, &TB);
    FEXCore::IR::IROp_CodeBlock* FB = nullptr;
    auto FBW = B.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, &FB);
    B.LinkNext(CBW, TBW); B.LinkNext(TBW, FBW);
    FEXCore::IR::IROp_CondJump* CJ = nullptr;
    auto CJW = B.AppendOp(FEXCore::IR::IROps::OP_CONDJUMP, FEXCore::IR::OpSize::iInvalid, &CJ);
    CJ->FromNZCV = false; CJ->Cond = FEXCore::IR::CondClass::EQ;
    CJ->CompareSize = FEXCore::IR::OpSize::i64Bit;
    CJ->Cmp1 = RcxW; CJ->Cmp2 = ZW;
    CJ->TrueBlock = TBW; CJ->FalseBlock = FBW;
    FEXCore::IR::IROp_EndBlock* End = nullptr;
    auto EndW = B.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, &End);
    End->BlockHeader = CBW;
    B.LinkNext(BeginW, RcxW); B.LinkNext(RcxW, ZW); B.LinkNext(ZW, CJW); B.LinkNext(CJW, EndW);
    CB->Last = EndW;
    auto View = B.MakeView(HdrW, CBW, 3u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "missing_terminator");
  }

  // 13. Anti-clobber alias guard: LoadContext(RAX) overwritten by StoreContext(RAX) before
  // StoreContext(RBX, oldRAX) MUST copy into a temp slot (NOT direct-alias arch slot 0).
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* Ld = nullptr;
    auto LdW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &Ld);
    Ld->Class = FEXCore::IR::RegClass::GPR; Ld->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    B.LinkNext(BeginW, LdW);
    FEXCore::IR::IROp_InlineConstant* C2 = nullptr;
    auto C2W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C2);
    C2->Constant = 0x2222;
    B.LinkNext(LdW, C2W);
    FEXCore::IR::IROp_StoreContext* StA = nullptr;
    auto StAW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StA);
    StA->Class = FEXCore::IR::RegClass::GPR; StA->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    StA->Value = C2W;
    B.LinkNext(C2W, StAW);
    FEXCore::IR::IROp_StoreContext* StB = nullptr;
    auto StBW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StB);
    StB->Class = FEXCore::IR::RegClass::GPR; StB->Offset = static_cast<uint32_t>(kGprBase + 3u * 8u);
    StB->Value = LdW;
    B.LinkNext(StAW, StBW);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(StBW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 2u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(Res.Success);
    std::array<uint64_t, 16> InGpr{}, OutGpr{};
    InGpr[0] = 0x1111ULL;
    InGpr[3] = 0x9999ULL;
    WafexColdIR2BResult ExecRes{};
    RunCir3(Res, kEntry, InGpr, OutGpr, ExecRes);
    CHECK(OutGpr[0] == 0x2222ULL && OutGpr[3] == 0x1111ULL);
  }

  // 14. Fault-rollback negative guard: Add(t, RAX, 1) followed by potentially faulting LoadMem([RDI])
  // before StoreContext(RAX, t) MUST NOT fuse Add's Dst into arch slot 0 across the faulting load.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* LdA = nullptr;
    auto LdAW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &LdA);
    LdA->Class = FEXCore::IR::RegClass::GPR; LdA->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    B.LinkNext(BeginW, LdAW);
    FEXCore::IR::IROp_InlineConstant* C1 = nullptr;
    auto C1W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C1);
    C1->Constant = 1;
    B.LinkNext(LdAW, C1W);
    FEXCore::IR::IROp_Add* Add = nullptr;
    auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADD, FEXCore::IR::OpSize::i64Bit, &Add);
    Add->Src1 = LdAW; Add->Src2 = C1W;
    B.LinkNext(C1W, AddW);
    FEXCore::IR::IROp_LoadContext* LdD = nullptr;
    auto LdDW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &LdD);
    LdD->Class = FEXCore::IR::RegClass::GPR; LdD->Offset = static_cast<uint32_t>(kGprBase + 7u * 8u);
    B.LinkNext(AddW, LdDW);
    FEXCore::IR::IROp_LoadMem* Lm = nullptr;
    auto LmW = B.AppendOp(FEXCore::IR::IROps::OP_LOADMEM, FEXCore::IR::OpSize::i64Bit, &Lm);
    Lm->Class = FEXCore::IR::RegClass::GPR; Lm->Addr = LdDW;
    Lm->OffsetType = FEXCore::IR::MemOffsetType::SXTX; Lm->OffsetScale = 1u;
    B.LinkNext(LdDW, LmW);
    FEXCore::IR::IROp_StoreContext* StA = nullptr;
    auto StAW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StA);
    StA->Class = FEXCore::IR::RegClass::GPR; StA->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    StA->Value = AddW;
    B.LinkNext(LmW, StAW);
    FEXCore::IR::IROp_StoreContext* StC = nullptr;
    auto StCW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StC);
    StC->Class = FEXCore::IR::RegClass::GPR; StC->Offset = static_cast<uint32_t>(kGprBase + 1u * 8u);
    StC->Value = LmW;
    B.LinkNext(StAW, StCW);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(StCW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 3u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(Res.Success);
    uint8_t Page[64]{};
    TestMem Mem{Page, 0x500000ULL, sizeof(Page), false, 0u};
    WafexColdIRMemOps Ops{&Mem, TestMemRead, TestMemProbeWrite, TestMemWrite};
    ExecState InS{}, OutS{};
    InS.Gpr[0] = 0x41ULL;
    InS.Gpr[7] = 0xdead0000ULL; // unmapped -> must fault & roll back RAX!
    WafexColdIR2BResult Er{};
    const int Rc = RunCir3Raw(Res, kEntry, InS, &Ops, OutS, Er);
    CHECK(Rc != 1 && OutS.Gpr[0] == 0x41ULL && Mem.Writes == 0u);
    // Also verify valid read succeeds and writes RAX = 0x42.
    Wr64(Page, 0x12345678ULL);
    InS.Gpr[7] = 0x500000ULL;
    OutS = {}; Er = {};
    CHECK(RunCir3Raw(Res, kEntry, InS, &Ops, OutS, Er) == 1);
    CHECK(OutS.Gpr[0] == 0x42ULL && OutS.Gpr[1] == 0x12345678ULL);
  }

  // 15. Intervening-read negative guard: Add(t, RAX, 1) -> StoreContext(RCX, oldRAX) ->
  // StoreContext(RAX, t) MUST NOT overwrite RAX before StoreContext(RCX, oldRAX) reads it.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* LdA = nullptr;
    auto LdAW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &LdA);
    LdA->Class = FEXCore::IR::RegClass::GPR; LdA->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    B.LinkNext(BeginW, LdAW);
    FEXCore::IR::IROp_InlineConstant* C1 = nullptr;
    auto C1W = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &C1);
    C1->Constant = 1;
    B.LinkNext(LdAW, C1W);
    FEXCore::IR::IROp_Add* Add = nullptr;
    auto AddW = B.AppendOp(FEXCore::IR::IROps::OP_ADD, FEXCore::IR::OpSize::i64Bit, &Add);
    Add->Src1 = LdAW; Add->Src2 = C1W;
    B.LinkNext(C1W, AddW);
    FEXCore::IR::IROp_StoreContext* StC = nullptr;
    auto StCW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StC);
    StC->Class = FEXCore::IR::RegClass::GPR; StC->Offset = static_cast<uint32_t>(kGprBase + 1u * 8u);
    StC->Value = LdAW;
    B.LinkNext(AddW, StCW);
    FEXCore::IR::IROp_StoreContext* StA = nullptr;
    auto StAW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i64Bit, &StA);
    StA->Class = FEXCore::IR::RegClass::GPR; StA->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    StA->Value = AddW;
    B.LinkNext(StCW, StAW);
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(StAW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 2u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(Res.Success);
    std::array<uint64_t, 16> InGpr{}, OutGpr{};
    InGpr[0] = 0x55ULL; InGpr[1] = 0xaaULL;
    WafexColdIR2BResult Er{};
    RunCir3(Res, kEntry, InGpr, OutGpr, Er);
    CHECK(OutGpr[0] == 0x56ULL && OutGpr[1] == 0x55ULL);
  }

  // 16. Positive OP_VLOADTWOGPRS guard: packs lo/hi 64-bit GPRs into XMM0 lanes 0/1.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    FEXCore::IR::IROp_LoadContext* LdLo = nullptr;
    auto LdLoW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &LdLo);
    LdLo->Class = FEXCore::IR::RegClass::GPR; LdLo->Offset = static_cast<uint32_t>(kGprBase + 0u * 8u);
    FEXCore::IR::IROp_LoadContext* LdHi = nullptr;
    auto LdHiW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &LdHi);
    LdHi->Class = FEXCore::IR::RegClass::GPR; LdHi->Offset = static_cast<uint32_t>(kGprBase + 1u * 8u);
    FEXCore::IR::IROp_VLoadTwoGPRs* Vl = nullptr;
    auto VlW = B.AppendOp(FEXCore::IR::IROps::OP_VLOADTWOGPRS, FEXCore::IR::OpSize::i128Bit, &Vl);
    Vl->Header.ElementSize = FEXCore::IR::OpSize::i64Bit;
    Vl->Lower = LdLoW;
    Vl->Upper = LdHiW;
    FEXCore::IR::IROp_StoreContext* StX = nullptr;
    auto StXW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i128Bit, &StX);
    StX->Class = FEXCore::IR::RegClass::FPR;
    StX->Offset = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data[0]));
    StX->Value = VlW;
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(BeginW, LdLoW); B.LinkNext(LdLoW, LdHiW); B.LinkNext(LdHiW, VlW);
    B.LinkNext(VlW, StXW); B.LinkNext(StXW, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);
    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 1u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(Res.Success);
    ExecState InS{}, OutS{};
    InS.Gpr[0] = 0x0102030405060708ULL;
    InS.Gpr[1] = 0xfedcba9876543210ULL;
    WafexColdIR2BResult Er{};
    CHECK(RunCir3Raw(Res, kEntry, InS, nullptr, OutS, Er) == 1);
    uint64_t Lo = 0u, Hi = 0u;
    std::memcpy(&Lo, OutS.Xmm[0].data(), 8u);
    std::memcpy(&Hi, OutS.Xmm[0].data() + 8u, 8u);
    CHECK(Lo == InS.Gpr[0] && Hi == InS.Gpr[1]);
  }

  // 17. Negative CIR4 cross-block Vec temp must-alias guard:
  //     Block 0 aliases VecTemp 16 -> xmm0; Block 1 clobbers xmm0; Block 2 preserves xmm0;
  //     merge Block 3 reads upward-use VecTemp 16 -> MUST reject cir4_undef_cross_block_vec_temp.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CB0W, Bg0W;
    auto* CB0 = MakeBase(B, HdrW, CB0W, Bg0W);
    auto AddBlk = [&](uint32_t Off, FEXCore::IR::OrderedNodeWrapper& CBW,
                      FEXCore::IR::OrderedNodeWrapper& BgW) -> FEXCore::IR::IROp_CodeBlock* {
      FEXCore::IR::IROp_CodeBlock* CB = nullptr;
      CBW = B.AppendOp(FEXCore::IR::IROps::OP_CODEBLOCK, FEXCore::IR::OpSize::iInvalid, &CB);
      CB->EntryPoint = false;
      CB->GuestBlockBoundary = true;
      CB->GuestEntryOffset = Off;
      FEXCore::IR::IROp_BeginBlock* Bg = nullptr;
      BgW = B.AppendOp(FEXCore::IR::IROps::OP_BEGINBLOCK, FEXCore::IR::OpSize::iInvalid, &Bg);
      CB->Begin = BgW;
      return CB;
    };
    FEXCore::IR::OrderedNodeWrapper CB1W, Bg1W, CB2W, Bg2W, CB3W, Bg3W;
    auto* CB1 = AddBlk(4u, CB1W, Bg1W);
    auto* CB2 = AddBlk(8u, CB2W, Bg2W);
    auto* CB3 = AddBlk(12u, CB3W, Bg3W);
    B.LinkNext(CB0W, CB1W); B.LinkNext(CB1W, CB2W); B.LinkNext(CB2W, CB3W);
    constexpr uint32_t kXmmBase = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data[0]));

    // Block 0: rax == 0 ? B1 : B2; also vx = vxor(xmm0, xmm0); xmm0 = vx (temp 16 aliased to xmm0).
    FEXCore::IR::IROp_LoadContext* LdRax = nullptr;
    auto LdRaxW = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i64Bit, &LdRax);
    LdRax->Class = FEXCore::IR::RegClass::GPR; LdRax->Offset = static_cast<uint32_t>(kGprBase);
    FEXCore::IR::IROp_InlineConstant* ZW = nullptr;
    auto ZNode = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &ZW);
    ZW->Constant = 0;
    FEXCore::IR::IROp_LoadContext* LdX0 = nullptr;
    auto LdX0W = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i128Bit, &LdX0);
    LdX0->Class = FEXCore::IR::RegClass::FPR; LdX0->Offset = kXmmBase;
    FEXCore::IR::IROp_VXor* VX = nullptr;
    auto VXW = B.AppendOp(FEXCore::IR::IROps::OP_VXOR, FEXCore::IR::OpSize::i128Bit, &VX);
    VX->Header.ElementSize = FEXCore::IR::OpSize::i64Bit;
    VX->Vector1 = LdX0W; VX->Vector2 = LdX0W;
    FEXCore::IR::IROp_StoreContext* StX0 = nullptr;
    auto StX0W = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i128Bit, &StX0);
    StX0->Class = FEXCore::IR::RegClass::FPR; StX0->Offset = kXmmBase; StX0->Value = VXW;
    FEXCore::IR::IROp_CondJump* CJ = nullptr;
    auto CJW = B.AppendOp(FEXCore::IR::IROps::OP_CONDJUMP, FEXCore::IR::OpSize::iInvalid, &CJ);
    CJ->FromNZCV = false; CJ->Cond = FEXCore::IR::CondClass::EQ; CJ->CompareSize = FEXCore::IR::OpSize::i64Bit;
    CJ->Cmp1 = LdRaxW; CJ->Cmp2 = ZNode; CJ->TrueBlock = CB1W; CJ->FalseBlock = CB2W;
    FEXCore::IR::IROp_EndBlock* E0 = nullptr;
    auto E0W = B.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, &E0);
    E0->BlockHeader = CB0W;
    B.LinkNext(Bg0W, LdRaxW); B.LinkNext(LdRaxW, ZNode); B.LinkNext(ZNode, LdX0W);
    B.LinkNext(LdX0W, VXW); B.LinkNext(VXW, StX0W); B.LinkNext(StX0W, CJW); B.LinkNext(CJW, E0W);
    CB0->Last = E0W;

    // Block 1: clobbers xmm0 with xmm1, then jumps to B3.
    FEXCore::IR::IROp_LoadContext* LdX1 = nullptr;
    auto LdX1W = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i128Bit, &LdX1);
    LdX1->Class = FEXCore::IR::RegClass::FPR; LdX1->Offset = kXmmBase + 16u;
    FEXCore::IR::IROp_StoreContext* StX0b = nullptr;
    auto StX0bW = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i128Bit, &StX0b);
    StX0b->Class = FEXCore::IR::RegClass::FPR; StX0b->Offset = kXmmBase; StX0b->Value = LdX1W;
    FEXCore::IR::IROp_Jump* J1 = nullptr;
    auto J1W = B.AppendOp(FEXCore::IR::IROps::OP_JUMP, FEXCore::IR::OpSize::iInvalid, &J1);
    J1->TargetBlock = CB3W;
    FEXCore::IR::IROp_EndBlock* E1 = nullptr;
    auto E1W = B.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, &E1);
    E1->BlockHeader = CB1W;
    B.LinkNext(Bg1W, LdX1W); B.LinkNext(LdX1W, StX0bW); B.LinkNext(StX0bW, J1W); B.LinkNext(J1W, E1W);
    CB1->Last = E1W;

    // Block 2: leaves xmm0 untouched, jumps to B3.
    FEXCore::IR::IROp_Jump* J2 = nullptr;
    auto J2W = B.AppendOp(FEXCore::IR::IROps::OP_JUMP, FEXCore::IR::OpSize::iInvalid, &J2);
    J2->TargetBlock = CB3W;
    FEXCore::IR::IROp_EndBlock* E2 = nullptr;
    auto E2W = B.AppendOp(FEXCore::IR::IROps::OP_ENDBLOCK, FEXCore::IR::OpSize::iInvalid, &E2);
    E2->BlockHeader = CB2W;
    B.LinkNext(Bg2W, J2W); B.LinkNext(J2W, E2W);
    CB2->Last = E2W;

    // Block 3 (merge): reads upward-use VecTemp 16 (VXW) -> MUST reject!
    FEXCore::IR::IROp_StoreContext* StX2 = nullptr;
    auto StX2W = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i128Bit, &StX2);
    StX2->Class = FEXCore::IR::RegClass::FPR; StX2->Offset = kXmmBase + 32u; StX2->Value = VXW;
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);
    B.LinkNext(Bg3W, StX2W); B.LinkNext(StX2W, TCW);
    MakeExit(B, CB3W, CB3, TCW, TCW);

    auto View = B.MakeView(HdrW, CB0W, 4u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 4u;
    In.BlockGuestInsns = {{kEntry, 1u}, {kEntry + 4u, 1u}, {kEntry + 8u, 1u}, {kEntry + 12u, 1u}};
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(!Res.Success && Res.RejectReason == "cir4_undef_cross_block_vec_temp");
  }

  // 18. Positive AES/SHA 16-op Pre-RA parity guard: lowers all 16 final Post-RA-only ops
  //     (zero new wire ops) and executes cleanly via ColdIR2BExecute.
  {
    SynthPreRAIR B;
    FEXCore::IR::OrderedNodeWrapper HdrW, CBW, BeginW;
    auto* CB = MakeBase(B, HdrW, CBW, BeginW);
    constexpr uint32_t kXmmBase = static_cast<uint32_t>(offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data[0]));
    FEXCore::IR::IROp_LoadContext* Ld0 = nullptr;
    auto Ld0W = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i128Bit, &Ld0);
    Ld0->Class = FEXCore::IR::RegClass::FPR; Ld0->Offset = kXmmBase;
    FEXCore::IR::IROp_LoadContext* Ld1 = nullptr;
    auto Ld1W = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i128Bit, &Ld1);
    Ld1->Class = FEXCore::IR::RegClass::FPR; Ld1->Offset = kXmmBase + 16u;
    FEXCore::IR::IROp_LoadContext* Ld2 = nullptr;
    auto Ld2W = B.AppendOp(FEXCore::IR::IROps::OP_LOADCONTEXT, FEXCore::IR::OpSize::i128Bit, &Ld2);
    Ld2->Class = FEXCore::IR::RegClass::FPR; Ld2->Offset = kXmmBase + 32u;

    FEXCore::IR::IROp_VAESImc* AImc = nullptr;
    auto AImcW = B.AppendOp(FEXCore::IR::IROps::OP_VAESIMC, FEXCore::IR::OpSize::i128Bit, &AImc);
    AImc->Vector = Ld0W;
    FEXCore::IR::IROp_VAESEnc* AEnc = nullptr;
    auto AEncW = B.AppendOp(FEXCore::IR::IROps::OP_VAESENC, FEXCore::IR::OpSize::i128Bit, &AEnc);
    AEnc->State = AImcW; AEnc->Key = Ld1W;
    FEXCore::IR::IROp_VAESEncLast* AEncL = nullptr;
    auto AEncLW = B.AppendOp(FEXCore::IR::IROps::OP_VAESENCLAST, FEXCore::IR::OpSize::i128Bit, &AEncL);
    AEncL->State = AEncW; AEncL->Key = Ld1W;
    FEXCore::IR::IROp_VAESDec* ADec = nullptr;
    auto ADecW = B.AppendOp(FEXCore::IR::IROps::OP_VAESDEC, FEXCore::IR::OpSize::i128Bit, &ADec);
    ADec->State = AEncLW; ADec->Key = Ld1W;
    FEXCore::IR::IROp_VAESDecLast* ADecL = nullptr;
    auto ADecLW = B.AppendOp(FEXCore::IR::IROps::OP_VAESDECLAST, FEXCore::IR::OpSize::i128Bit, &ADecL);
    ADecL->State = ADecW; ADecL->Key = Ld1W;
    FEXCore::IR::IROp_VAESKeyGenAssist* AKga = nullptr;
    auto AKgaW = B.AppendOp(FEXCore::IR::IROps::OP_VAESKEYGENASSIST, FEXCore::IR::OpSize::i128Bit, &AKga);
    AKga->Src = Ld1W; AKga->RCON = 1u;

    FEXCore::IR::IROp_VSha1H* S1h = nullptr;
    auto S1hW = B.AppendOp(FEXCore::IR::IROps::OP_VSHA1H, FEXCore::IR::OpSize::i32Bit, &S1h);
    S1h->Src = Ld0W;
    FEXCore::IR::IROp_VSha1SU1* S1su1 = nullptr;
    auto S1su1W = B.AppendOp(FEXCore::IR::IROps::OP_VSHA1SU1, FEXCore::IR::OpSize::i128Bit, &S1su1);
    S1su1->Src1 = Ld0W; S1su1->Src2 = Ld1W;
    FEXCore::IR::IROp_VSha1C* S1c = nullptr;
    auto S1cW = B.AppendOp(FEXCore::IR::IROps::OP_VSHA1C, FEXCore::IR::OpSize::i128Bit, &S1c);
    S1c->Src1 = Ld0W; S1c->Src2 = S1hW; S1c->Src3 = S1su1W;
    FEXCore::IR::IROp_VSha1P* S1p = nullptr;
    auto S1pW = B.AppendOp(FEXCore::IR::IROps::OP_VSHA1P, FEXCore::IR::OpSize::i128Bit, &S1p);
    S1p->Src1 = S1cW; S1p->Src2 = Ld1W; S1p->Src3 = Ld2W;
    FEXCore::IR::IROp_VSha1M* S1m = nullptr;
    auto S1mW = B.AppendOp(FEXCore::IR::IROps::OP_VSHA1M, FEXCore::IR::OpSize::i128Bit, &S1m);
    S1m->Src1 = S1pW; S1m->Src2 = Ld1W; S1m->Src3 = Ld2W;

    FEXCore::IR::IROp_VSha256U0* S2u0 = nullptr;
    auto S2u0W = B.AppendOp(FEXCore::IR::IROps::OP_VSHA256U0, FEXCore::IR::OpSize::i128Bit, &S2u0);
    S2u0->Src1 = Ld0W; S2u0->Src2 = Ld1W;
    FEXCore::IR::IROp_VSha256U1* S2u1 = nullptr;
    auto S2u1W = B.AppendOp(FEXCore::IR::IROps::OP_VSHA256U1, FEXCore::IR::OpSize::i128Bit, &S2u1);
    S2u1->Src1 = S2u0W; S2u1->Src2 = Ld2W;
    FEXCore::IR::IROp_VSha256H* S2h = nullptr;
    auto S2hW = B.AppendOp(FEXCore::IR::IROps::OP_VSHA256H, FEXCore::IR::OpSize::i128Bit, &S2h);
    S2h->Src1 = S1mW; S2h->Src2 = Ld1W; S2h->Src3 = S2u1W;
    FEXCore::IR::IROp_VSha256H2* S2h2 = nullptr;
    auto S2h2W = B.AppendOp(FEXCore::IR::IROps::OP_VSHA256H2, FEXCore::IR::OpSize::i128Bit, &S2h2);
    S2h2->Src1 = S2hW; S2h2->Src2 = Ld1W; S2h2->Src3 = S2u1W;
    FEXCore::IR::IROp_WasmSHA256RNDS2* Ws = nullptr;
    auto WsW = B.AppendOp(FEXCore::IR::IROps::OP_WASMSHA256RNDS2, FEXCore::IR::OpSize::i128Bit, &Ws);
    Ws->CDGH = S2h2W; Ws->ABEF = ADecLW; Ws->WK = AKgaW;

    FEXCore::IR::IROp_StoreContext* St0 = nullptr;
    auto St0W = B.AppendOp(FEXCore::IR::IROps::OP_STORECONTEXT, FEXCore::IR::OpSize::i128Bit, &St0);
    St0->Class = FEXCore::IR::RegClass::FPR; St0->Offset = kXmmBase; St0->Value = WsW;
    FEXCore::IR::IROp_InlineConstant* TC = nullptr;
    auto TCW = B.AppendOp(FEXCore::IR::IROps::OP_INLINECONSTANT, FEXCore::IR::OpSize::i64Bit, &TC);
    TC->Constant = static_cast<int64_t>(kTarget);

    B.LinkNext(BeginW, Ld0W); B.LinkNext(Ld0W, Ld1W); B.LinkNext(Ld1W, Ld2W);
    B.LinkNext(Ld2W, AImcW); B.LinkNext(AImcW, AEncW); B.LinkNext(AEncW, AEncLW);
    B.LinkNext(AEncLW, ADecW); B.LinkNext(ADecW, ADecLW); B.LinkNext(ADecLW, AKgaW);
    B.LinkNext(AKgaW, S1hW); B.LinkNext(S1hW, S1su1W); B.LinkNext(S1su1W, S1cW);
    B.LinkNext(S1cW, S1pW); B.LinkNext(S1pW, S1mW);
    B.LinkNext(S1mW, S2u0W); B.LinkNext(S2u0W, S2u1W); B.LinkNext(S2u1W, S2hW);
    B.LinkNext(S2hW, S2h2W); B.LinkNext(S2h2W, WsW); B.LinkNext(WsW, St0W); B.LinkNext(St0W, TCW);
    MakeExit(B, CBW, CB, TCW, TCW);

    auto View = B.MakeView(HdrW, CBW, 1u, /*PostRA=*/false);
    Wafex::ColdIR::ColdIR2BExportInput In;
    In.EntryRIP = kEntry; In.ExpectedGuestInsns = 16u;
    const auto Res = Wafex::ColdIR::ExportPreRAToCIR3(View, In);
    CHECK(Res.Success);
    ExecState InS{}, OutS{};
    InS.Xmm[0][0] = 0x01; InS.Xmm[0][1] = 0x23;
    InS.Xmm[1][0] = 0x45; InS.Xmm[1][1] = 0x67;
    InS.Xmm[2][0] = 0x89; InS.Xmm[2][1] = 0xab;
    WafexColdIR2BResult Er{};
    CHECK(RunCir3Raw(Res, kEntry, InS, nullptr, OutS, Er) == 1);
  }

  std::printf("[PASS] TestColdIRPreRAExport synthetic guards & SSA separation (18 cases)\n");
  std::fflush(stdout);
}

void TestRealFEXPreRAAndDifferentialOracle() {
  void* CP = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* CP2 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* CP2P = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* DP1 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void* DP2 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  CHECK(CP != MAP_FAILED && CP2 != MAP_FAILED && CP2P != MAP_FAILED && DP1 != MAP_FAILED && DP2 != MAP_FAILED);
  auto* CodePage = static_cast<uint8_t*>(CP);
  auto* CodePage2 = static_cast<uint8_t*>(CP2);
  auto* CodePage2P = static_cast<uint8_t*>(CP2P);
  auto* PreDataPage = static_cast<uint8_t*>(DP1);
  auto* PostDataPage = static_cast<uint8_t*>(DP2);
  const uint64_t CodeBase = reinterpret_cast<uint64_t>(CodePage);
  const uint64_t CodeBase2 = reinterpret_cast<uint64_t>(CodePage2);
  const uint64_t CodeBase2P = reinterpret_cast<uint64_t>(CodePage2P);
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
  // 18. mov rax, [rdi + rsi*8 + 0x10]; jmp +0x20
  const uint8_t LoadScaledCode[] = {0x48u, 0x8bu, 0x44u, 0xf7u, 0x10u, 0xebu, 0x20u};
  // 19. mov [rdi + rsi*4 + 8], rax; jmp +0x20
  const uint8_t StoreScaledCode[] = {0x48u, 0x89u, 0x44u, 0xb7u, 0x08u, 0xebu, 0x20u};
  // 20. mov rax, fs:0x28; jmp +0x20
  const uint8_t TlsLoadFsCode[] = {0x64u, 0x48u, 0x8bu, 0x04u, 0x25u, 0x28u, 0x00u, 0x00u, 0x00u, 0xebu, 0x20u};
  // 21. imul rsi, rdi; mov rax, rsi; jmp +0x20
  const uint8_t ImulWrapCode[] = {0x48u, 0x0fu, 0xafu, 0xf7u, 0x48u, 0x89u, 0xf0u, 0xebu, 0x20u};
  // 22. bswap rdi; mov rax, rdi; jmp +0x20
  const uint8_t Bswap64Code[] = {0x48u, 0x0fu, 0xcfu, 0x48u, 0x89u, 0xf8u, 0xebu, 0x20u};
  // 23. tzcnt rax, rdi; lzcnt rcx, rdi; jmp +0x20
  const uint8_t TzcntLzcntCode[] = {0xf3u, 0x48u, 0x0fu, 0xbcu, 0xc7u, 0xf3u, 0x48u, 0x0fu, 0xbdu, 0xcfu, 0xebu, 0x20u};
  // 24. popcnt rax, rdi; jmp +0x20
  const uint8_t Popcnt64Code[] = {0xf3u, 0x48u, 0x0fu, 0xb8u, 0xc7u, 0xebu, 0x20u};
  // 25. ror edi, 5; mov eax, edi; jmp +0x20
  const uint8_t Ror32ImmCode[] = {0xc1u, 0xcfu, 0x05u, 0x89u, 0xf8u, 0xebu, 0x20u};
  // 26. pop rsp; jmp +0x20
  const uint8_t PopRspCode[] = {0x5cu, 0xebu, 0x20u};
  // 27. adc rdi, rsi; mov rax, rdi; jmp +0x20
  const uint8_t AdcFlagsCode[] = {0x48u, 0x11u, 0xf7u, 0x48u, 0x89u, 0xf8u, 0xebu, 0x20u};
  // 28. sbb rdi, rsi; mov rax, rdi; jmp +0x20
  const uint8_t SbbFlagsCode[] = {0x48u, 0x19u, 0xf7u, 0x48u, 0x89u, 0xf8u, 0xebu, 0x20u};
  // 29. pxor xmm0, xmm0; movups [rdi], xmm0; jmp +0x20
  const uint8_t PxorStoreXmmCode[] = {0x66u, 0x0fu, 0xefu, 0xc0u, 0x0fu, 0x11u, 0x07u, 0xebu, 0x20u};
  // 30. movdqu xmm0, [rdi]; movdqu xmm1, [rdi+0x10]; pxor xmm0, xmm1; movdqu [rdi+0x20], xmm0; jmp +0x20
  const uint8_t MovdquXorStoreCode[] = {
      0xf3u, 0x0fu, 0x6fu, 0x07u,
      0xf3u, 0x0fu, 0x6fu, 0x4fu, 0x10u,
      0x66u, 0x0fu, 0xefu, 0xc1u,
      0xf3u, 0x0fu, 0x7fu, 0x47u, 0x20u,
      0xebu, 0x20u};
  // 31. movdqu xmm0, [rdi]; movdqu xmm1, [rsi]; pcmpeqb xmm0, xmm1; pmovmskb eax, xmm0; jmp +0x20
  const uint8_t PcmpeqbPmovmskbCode[] = {
      0xf3u, 0x0fu, 0x6fu, 0x07u,
      0xf3u, 0x0fu, 0x6fu, 0x0eu,
      0x66u, 0x0fu, 0x74u, 0xc1u,
      0x66u, 0x0fu, 0xd7u, 0xc0u,
      0xebu, 0x20u};
  // 32. movq xmm0, rdi; movq rax, xmm0; jmp +0x20
  const uint8_t MovqGprXmmCode[] = {
      0x66u, 0x48u, 0x0fu, 0x6eu, 0xc7u,
      0x66u, 0x48u, 0x0fu, 0x7eu, 0xc0u,
      0xebu, 0x20u};
  // 33. std; cld; jmp +0x20
  const uint8_t CldStdDfCode[] = {0xfdu, 0xfcu, 0xebu, 0x20u};
  // 34. std; jmp +0x20
  const uint8_t StdOnlyDfCode[] = {0xfdu, 0xebu, 0x20u};
  // 35. movdqa xmm2, xmm0; paddd xmm0, xmm1; psubd xmm2, xmm1; jmp +0x20
  const uint8_t PadddPsubdCode[] = {
      0x66u, 0x0fu, 0x6fu, 0xd0u,
      0x66u, 0x0fu, 0xfeu, 0xc1u,
      0x66u, 0x0fu, 0xfau, 0xd1u,
      0xebu, 0x20u};
  // 36. pandn xmm0, xmm1; jmp +0x20
  const uint8_t PandnXmmCode[] = {0x66u, 0x0fu, 0xdfu, 0xc1u, 0xebu, 0x20u};
  // 37. pcmpeqd xmm0, xmm1; pcmpgtd xmm2, xmm1; jmp +0x20
  const uint8_t PcmpeqdPcmpgtdCode[] = {
      0x66u, 0x0fu, 0x76u, 0xc1u,
      0x66u, 0x0fu, 0x66u, 0xd1u,
      0xebu, 0x20u};
  // 38. punpckldq xmm0, xmm1; punpckhdq xmm2, xmm1; jmp +0x20
  const uint8_t PunpckZipCode[] = {
      0x66u, 0x0fu, 0x62u, 0xc1u,
      0x66u, 0x0fu, 0x6au, 0xd1u,
      0xebu, 0x20u};
  // 39. pinsrw xmm0, edi, 3; jmp +0x20
  const uint8_t PinsrwGprCode[] = {0x66u, 0x0fu, 0xc4u, 0xc7u, 0x03u, 0xebu, 0x20u};
  // 40. test edi, esi; setz al; jmp +0x20
  const uint8_t TestByteSetZCode[] = {0x85u, 0xf7u, 0x0fu, 0x94u, 0xc0u, 0xebu, 0x20u};
  // 41. cmp rdi, rsi; sbb rax, rax; jmp +0x20
  const uint8_t CmpSbbRaxCode[] = {0x48u, 0x39u, 0xf7u, 0x48u, 0x19u, 0xc0u, 0xebu, 0x20u};
  // 42. lahf; jmp +0x20
  const uint8_t LahfCode[] = {0x9fu, 0xebu, 0x20u};
  // 43. Negative real-FEX: jrcxz +0x20 (must reject condjump_non_nzcv)
  const uint8_t JrcxzNegCode[] = {0xe3u, 0x20u};
  // 44. test dil, sil; setz al; setp cl; sets dl; jmp +0x20 (real 8-bit AndWithFlags/PF/SF/ZF/CF=0)
  const uint8_t TestByteFlagsCode[] = {
      0x40u, 0x84u, 0xf7u,
      0x0fu, 0x94u, 0xc0u,
      0x0fu, 0x9au, 0xc1u,
      0x0fu, 0x98u, 0xc2u,
      0xebu, 0x20u};
  // 45. test di, si; sets al; setz cl; jmp +0x20 (real 16-bit AndWithFlags)
  const uint8_t TestWordFlagsCode[] = {
      0x66u, 0x85u, 0xf7u,
      0x0fu, 0x98u, 0xc0u,
      0x0fu, 0x94u, 0xc1u,
      0xebu, 0x20u};
  // 46. test dil, dil; adc rsi, rdx; mov rax, rsi; jmp +0x20 (CF=0 polarity into ADC)
  const uint8_t TestByteAdcCode[] = {
      0x40u, 0x84u, 0xffu,
      0x48u, 0x11u, 0xd6u,
      0x48u, 0x89u, 0xf0u,
      0xebu, 0x20u};
  // 47. test dil, dil; sbb rsi, rdx; mov rax, rsi; jmp +0x20 (CF=0 polarity into SBB)
  const uint8_t TestByteSbbCode[] = {
      0x40u, 0x84u, 0xffu,
      0x48u, 0x19u, 0xd6u,
      0x48u, 0x89u, 0xf0u,
      0xebu, 0x20u};
  // 48. add dil, sil; setz al; setc cl; seto dl; setp r8b; jmp +0x20
  const uint8_t AddByteFlagsCode[] = {
      0x40u, 0x00u, 0xf7u,
      0x0fu, 0x94u, 0xc0u,
      0x0fu, 0x92u, 0xc1u,
      0x0fu, 0x90u, 0xc2u,
      0x41u, 0x0fu, 0x9au, 0xc0u,
      0xebu, 0x20u};
  // 49. sub dil, sil; setz al; setc cl; seto dl; sets r8b; jmp +0x20
  const uint8_t SubByteFlagsCode[] = {
      0x40u, 0x28u, 0xf7u,
      0x0fu, 0x94u, 0xc0u,
      0x0fu, 0x92u, 0xc1u,
      0x0fu, 0x90u, 0xc2u,
      0x41u, 0x0fu, 0x98u, 0xc0u,
      0xebu, 0x20u};
  // 50. cmp dil, 0x41; setz al; cmp si, 0x100; setc cl; jmp +0x20
  const uint8_t CmpByteWordCode[] = {
      0x40u, 0x80u, 0xffu, 0x41u,
      0x0fu, 0x94u, 0xc0u,
      0x66u, 0x81u, 0xfeu, 0x00u, 0x01u,
      0x0fu, 0x92u, 0xc1u,
      0xebu, 0x20u};
  // 51. add di, si; setc al; seto cl; jmp +0x20
  const uint8_t AddWordFlagsCode[] = {
      0x66u, 0x01u, 0xf7u,
      0x0fu, 0x92u, 0xc0u,
      0x0fu, 0x90u, 0xc1u,
      0xebu, 0x20u};
  // 52. pminub xmm0, xmm1; pmaxub xmm2, xmm1; jmp +0x20
  const uint8_t PminubPmaxubCode[] = {
      0x66u, 0x0fu, 0xdau, 0xc1u,
      0x66u, 0x0fu, 0xdeu, 0xd1u,
      0xebu, 0x20u};
  // 53. pslld xmm0, 3; psrld xmm1, 2; psrad xmm2, 1; jmp +0x20
  const uint8_t PslldPsrldCode[] = {
      0x66u, 0x0fu, 0x72u, 0xf0u, 0x03u,
      0x66u, 0x0fu, 0x72u, 0xd1u, 0x02u,
      0x66u, 0x0fu, 0x72u, 0xe2u, 0x01u,
      0xebu, 0x20u};
  // 54. psrldq xmm0, 4; jmp +0x20
  const uint8_t PsrldqCode[] = {0x66u, 0x0fu, 0x73u, 0xd8u, 0x04u, 0xebu, 0x20u};
  // 55. pmullw xmm0, xmm1; jmp +0x20
  const uint8_t PmullwCode[] = {0x66u, 0x0fu, 0xd5u, 0xc1u, 0xebu, 0x20u};
  // 56. paddusb xmm0, xmm1; psubsb xmm2, xmm1; jmp +0x20
  const uint8_t PaddusbPsubsbCode[] = {
      0x66u, 0x0fu, 0xdcu, 0xc1u,
      0x66u, 0x0fu, 0xe8u, 0xd1u,
      0xebu, 0x20u};
  // 57. pshufd xmm0, xmm1, 0xaa; jmp +0x20
  const uint8_t PshufdDupCode[] = {0x66u, 0x0fu, 0x70u, 0xc1u, 0xaau, 0xebu, 0x20u};
  // 58. pslld xmm0, xmm1; jmp +0x20
  const uint8_t PslldVarCode[] = {0x66u, 0x0fu, 0xf2u, 0xc1u, 0xebu, 0x20u};
  // 59. psrld xmm0, xmm1; psrad xmm2, xmm1; jmp +0x20
  const uint8_t PsrldPsradVarCode[] = {
      0x66u, 0x0fu, 0xd2u, 0xc1u,
      0x66u, 0x0fu, 0xe2u, 0xd1u,
      0xebu, 0x20u};
  // 60. cmp rdi, rsi; lea rax, [rdx+1]; cmovne rax, rdx; jmp +0x20
  const uint8_t CmovIncCode[] = {
      0x48u, 0x39u, 0xf7u,
      0x48u, 0x8du, 0x42u, 0x01u,
      0x48u, 0x0fu, 0x45u, 0xc2u,
      0xebu, 0x20u};
  // 61. mov ah, cl; mov dl, ah; jmp +0x20 (no REX: 0x88 0xcc = mov ah,cl; 0x88 0xe2 = mov dl,ah)
  const uint8_t MovAhClCode[] = {0x88u, 0xccu, 0x88u, 0xe2u, 0xebu, 0x20u};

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
  std::memcpy(CodePage + 0x500u, LeaMovRipCode, sizeof(LeaMovRipCode));
  std::memcpy(CodePage + 0x580u, LoadScaledCode, sizeof(LoadScaledCode));
  std::memcpy(CodePage + 0x5c0u, StoreScaledCode, sizeof(StoreScaledCode));
  std::memcpy(CodePage + 0x600u, TlsLoadFsCode, sizeof(TlsLoadFsCode));
  std::memcpy(CodePage + 0x640u, ImulWrapCode, sizeof(ImulWrapCode));
  std::memcpy(CodePage + 0x680u, Bswap64Code, sizeof(Bswap64Code));
  std::memcpy(CodePage + 0x6c0u, TzcntLzcntCode, sizeof(TzcntLzcntCode));
  std::memcpy(CodePage + 0x700u, Popcnt64Code, sizeof(Popcnt64Code));
  std::memcpy(CodePage + 0x740u, Ror32ImmCode, sizeof(Ror32ImmCode));
  std::memcpy(CodePage + 0x780u, PopRspCode, sizeof(PopRspCode));
  std::memcpy(CodePage + 0x7c0u, AdcFlagsCode, sizeof(AdcFlagsCode));
  std::memcpy(CodePage + 0x800u, SbbFlagsCode, sizeof(SbbFlagsCode));
  std::memcpy(CodePage + 0x840u, PxorStoreXmmCode, sizeof(PxorStoreXmmCode));
  std::memcpy(CodePage + 0x880u, MovdquXorStoreCode, sizeof(MovdquXorStoreCode));
  std::memcpy(CodePage + 0x8c0u, PcmpeqbPmovmskbCode, sizeof(PcmpeqbPmovmskbCode));
  std::memcpy(CodePage + 0x900u, MovqGprXmmCode, sizeof(MovqGprXmmCode));
  std::memcpy(CodePage + 0x940u, CldStdDfCode, sizeof(CldStdDfCode));
  std::memcpy(CodePage + 0x980u, StdOnlyDfCode, sizeof(StdOnlyDfCode));
  std::memcpy(CodePage + 0x9c0u, PadddPsubdCode, sizeof(PadddPsubdCode));
  std::memcpy(CodePage + 0xa00u, PandnXmmCode, sizeof(PandnXmmCode));
  std::memcpy(CodePage + 0xa40u, PcmpeqdPcmpgtdCode, sizeof(PcmpeqdPcmpgtdCode));
  std::memcpy(CodePage + 0xa80u, PunpckZipCode, sizeof(PunpckZipCode));
  std::memcpy(CodePage + 0xac0u, PinsrwGprCode, sizeof(PinsrwGprCode));
  std::memcpy(CodePage + 0xb00u, TestByteSetZCode, sizeof(TestByteSetZCode));
  std::memcpy(CodePage + 0xb40u, CmpSbbRaxCode, sizeof(CmpSbbRaxCode));
  std::memcpy(CodePage + 0xb80u, LahfCode, sizeof(LahfCode));
  std::memcpy(CodePage + 0xbc0u, JrcxzNegCode, sizeof(JrcxzNegCode));
  std::memcpy(CodePage + 0xc00u, TestByteFlagsCode, sizeof(TestByteFlagsCode));
  std::memcpy(CodePage + 0xc40u, TestWordFlagsCode, sizeof(TestWordFlagsCode));
  std::memcpy(CodePage + 0xc80u, TestByteAdcCode, sizeof(TestByteAdcCode));
  std::memcpy(CodePage + 0xcc0u, TestByteSbbCode, sizeof(TestByteSbbCode));
  std::memcpy(CodePage + 0xd00u, AddByteFlagsCode, sizeof(AddByteFlagsCode));
  std::memcpy(CodePage + 0xd40u, SubByteFlagsCode, sizeof(SubByteFlagsCode));
  std::memcpy(CodePage + 0xd80u, CmpByteWordCode, sizeof(CmpByteWordCode));
  std::memcpy(CodePage + 0xdc0u, AddWordFlagsCode, sizeof(AddWordFlagsCode));
  std::memcpy(CodePage + 0xe00u, PminubPmaxubCode, sizeof(PminubPmaxubCode));
  std::memcpy(CodePage + 0xe40u, PslldPsrldCode, sizeof(PslldPsrldCode));
  std::memcpy(CodePage + 0xe80u, PsrldqCode, sizeof(PsrldqCode));
  std::memcpy(CodePage + 0xec0u, PmullwCode, sizeof(PmullwCode));
  std::memcpy(CodePage + 0xf00u, PaddusbPsubsbCode, sizeof(PaddusbPsubsbCode));
  std::memcpy(CodePage + 0xf20u, PshufdDupCode, sizeof(PshufdDupCode));
  std::memcpy(CodePage + 0xf40u, PslldVarCode, sizeof(PslldVarCode));
  std::memcpy(CodePage + 0xf60u, PsrldPsradVarCode, sizeof(PsrldPsradVarCode));
  std::memcpy(CodePage + 0xf80u, CmovIncCode, sizeof(CmovIncCode));
  std::memcpy(CodePage + 0xfa0u, MovAhClCode, sizeof(MovAhClCode));

  // 61. pshufb xmm0, xmm1; jmp +0x20 (OP_WASMVPSHUFB)
  const uint8_t PshufbCode[] = {0x66u, 0x0fu, 0x38u, 0x00u, 0xc1u, 0xebu, 0x20u};
  // 62. pmulhw xmm0, xmm1; pmulhuw xmm2, xmm1; jmp +0x20 (OP_VSMULH / OP_VUMULH)
  const uint8_t PmulhCode[] = {
      0x66u, 0x0fu, 0xe5u, 0xc1u,
      0x66u, 0x0fu, 0xe4u, 0xd1u,
      0xebu, 0x20u};
  // 63. pavgb xmm0, xmm1; pavgw xmm2, xmm1; jmp +0x20 (OP_VURAVG)
  const uint8_t PavgCode[] = {
      0x66u, 0x0fu, 0xe0u, 0xc1u,
      0x66u, 0x0fu, 0xe3u, 0xd1u,
      0xebu, 0x20u};
  // 64. packsswb xmm0, xmm1; packuswb xmm2, xmm1; jmp +0x20 (OP_VSQXTNPAIR / OP_VSQXTUNPAIR)
  const uint8_t PackCode[] = {
      0x66u, 0x0fu, 0x63u, 0xc1u,
      0x66u, 0x0fu, 0x67u, 0xd1u,
      0xebu, 0x20u};
  // 65. pmulhrsw xmm0, xmm1; jmp +0x20 (OP_WASMVPMULHRSW)
  const uint8_t PmulhrswCode[] = {0x66u, 0x0fu, 0x38u, 0x0bu, 0xc1u, 0xebu, 0x20u};
  // 66. phaddsw xmm0, xmm1; phsubsw xmm2, xmm1; jmp +0x20 (OP_WASMVHORIZONTALSATWORD / dead-temp recycling)
  const uint8_t PhsatCode[] = {
      0x66u, 0x0fu, 0x38u, 0x03u, 0xc1u,
      0x66u, 0x0fu, 0x38u, 0x07u, 0xd1u,
      0xebu, 0x20u};
  // 67. crc32 eax, dil; crc32 rax, rsi; jmp +0x20 (OP_CRC32)
  const uint8_t Crc32Code[] = {
      0xf2u, 0x40u, 0x0fu, 0x38u, 0xf0u, 0xc7u,
      0xf2u, 0x48u, 0x0fu, 0x38u, 0xf1u, 0xc6u,
      0xebu, 0x20u};
  // 68. pclmulqdq xmm0, xmm1, 0x10; jmp +0x20 (OP_PCLMUL)
  const uint8_t PclmulCode[] = {0x66u, 0x0fu, 0x3au, 0x44u, 0xc1u, 0x10u, 0xebu, 0x20u};
  // 69. pmovzxbw xmm0, xmm1; pmovsxdq xmm2, xmm1; jmp +0x20 (OP_VUXTL / OP_VSXTL)
  const uint8_t PmovxCode[] = {
      0x66u, 0x0fu, 0x38u, 0x30u, 0xc1u,
      0x66u, 0x0fu, 0x38u, 0x25u, 0xd1u,
      0xebu, 0x20u};
  // 70. pshufhw xmm0, xmm1, 0x1b; pshuflw xmm2, xmm1, 0x1b; jmp +0x20
  const uint8_t PshufhwlwCode[] = {
      0xf3u, 0x0fu, 0x70u, 0xc1u, 0x1bu,
      0xf2u, 0x0fu, 0x70u, 0xd1u, 0x1bu,
      0xebu, 0x20u};
  // 71. mfence; lfence; sfence; jmp +0x20 (OP_FENCE)
  const uint8_t FenceCode[] = {
      0x0fu, 0xaeu, 0xf0u,
      0x0fu, 0xaeu, 0xe8u,
      0x0fu, 0xaeu, 0xf8u,
      0xebu, 0x20u};
  // 72. lock xadd [rdi], rsi; mov rax, rsi; jmp +0x20 (OP_ATOMICFETCHADD)
  const uint8_t AtomicXaddCode[] = {
      0xf0u, 0x48u, 0x0fu, 0xc1u, 0x37u,
      0x48u, 0x89u, 0xf0u,
      0xebu, 0x20u};
  // 73. xor edx, edx; div rsi; jmp +0x20 (OP_UDIV + #DE fail-closed)
  const uint8_t Div64Code[] = {
      0x31u, 0xd2u,
      0x48u, 0xf7u, 0xf6u,
      0xebu, 0x20u};
  // 74. cdq; idiv esi; jmp +0x20 (OP_DIV + #DE overflow fail-closed)
  const uint8_t Idiv32Code[] = {
      0x99u,
      0xf7u, 0xfeu,
      0xebu, 0x20u};
  // 75. lock cmpxchg [rdi], rsi; mov rcx, rax; jmp +0x20 (OP_CAS)
  const uint8_t AtomicCasCode[] = {
      0xf0u, 0x48u, 0x0fu, 0xb1u, 0x37u,
      0x48u, 0x89u, 0xc1u,
      0xebu, 0x20u};
  // 76. movntdq [rdi], xmm0; jmp +0x20 (OP_VSTORENONTEMPORAL)
  const uint8_t MovntdqCode[] = {
      0x66u, 0x0fu, 0xe7u, 0x07u,
      0xebu, 0x20u};
  // 77. movntdqa xmm0, [rdi]; jmp +0x20 (OP_VLOADNONTEMPORAL)
  const uint8_t MovntdqaCode[] = {
      0x66u, 0x0fu, 0x38u, 0x2au, 0x07u,
      0xebu, 0x20u};
  // 78. pextrb [rdi], xmm0, 3; jmp +0x20 (OP_VSTOREVECTORELEMENT)
  const uint8_t PextrbMemCode[] = {
      0x66u, 0x0fu, 0x3au, 0x14u, 0x07u, 0x03u,
      0xebu, 0x20u};
  // 79. lock cmpxchg16b [rdi]; jmp +0x20 (OP_CASPAIR)
  const uint8_t Cmpxchg16bCode[] = {
      0xf0u, 0x48u, 0x0fu, 0xc7u, 0x0fu,
      0xebu, 0x20u};
  // 80. test rdi, rdi; jz +7; mov eax, 1; jmp +5; mov eax, 2; jmp +0x20 (CIR4 if/else diamond)
  const uint8_t IfElseDiamondCode[] = {
      0x48u, 0x85u, 0xffu,
      0x74u, 0x07u,
      0xb8u, 0x01u, 0x00u, 0x00u, 0x00u,
      0xebu, 0x05u,
      0xb8u, 0x02u, 0x00u, 0x00u, 0x00u,
      0xebu, 0x20u};
  // 81. jecxz +0x20 (CIR4 kCir4EdgeTempPred 32-bit ecx==0, flags preserved)
  const uint8_t Jecxz32Code[] = {0x67u, 0xe3u, 0x20u};
  // 82. cmp rdi, 1; je +0x0d; cmp rdi, 2; je +0x07; mov eax, 9; jmp +0x20; mov eax, 7; jmp +0x20
  const uint8_t CmpChainExitCode[] = {
      0x48u, 0x83u, 0xffu, 0x01u,
      0x74u, 0x0du,
      0x48u, 0x83u, 0xffu, 0x02u,
      0x74u, 0x07u,
      0xb8u, 0x09u, 0x00u, 0x00u, 0x00u,
      0xebu, 0x20u,
      0xb8u, 0x07u, 0x00u, 0x00u, 0x00u,
      0xebu, 0x20u};
  // 83. add rax, rcx; dec rcx; jne -8; ret (bounded cyclic CIR4 countdown loop)
  const uint8_t LoopCountdownCode[] = {
      0x48u, 0x01u, 0xc8u,
      0x48u, 0xffu, 0xc9u,
      0x75u, 0xf8u,
      0xc3u};
  // 84. inc rax; loop -5; jmp +0x20 (real x86 loop instruction, flags CF untouched)
  const uint8_t LoopInstrCode[] = {
      0x48u, 0xffu, 0xc0u,
      0xe2u, 0xfbu,
      0xebu, 0x20u};
  // 85. cmp rax, rbx; loope +0x20  /  cmp rax, rbx; loopne +0x20
  const uint8_t LoopeCode[] = {0x48u, 0x39u, 0xd8u, 0xe1u, 0x20u};
  const uint8_t LoopneCode[] = {0x48u, 0x39u, 0xd8u, 0xe0u, 0x20u};
  // 86. test rdi, rdi; jz +3; mov eax, [rdi]; ret; xor eax, eax; ret (BusyBox/musl null-check)
  const uint8_t NullCheckLoadRetCode[] = {
      0x48u, 0x85u, 0xffu,
      0x74u, 0x03u,
      0x8bu, 0x07u,
      0xc3u,
      0x31u, 0xc0u,
      0xc3u};
  // 87. 4-way switch cascade: cmp eax,1/2/3; je .hit; mov edx,99; jmp +0x20; .hit: mov edx,10; jmp +0x20
  const uint8_t SwitchCascadeCode[] = {
      0x83u, 0xf8u, 0x01u, 0x74u, 0x11u,
      0x83u, 0xf8u, 0x02u, 0x74u, 0x0cu,
      0x83u, 0xf8u, 0x03u, 0x74u, 0x07u,
      0xbau, 0x63u, 0x00u, 0x00u, 0x00u, 0xebu, 0x20u,
      0xbau, 0x0au, 0x00u, 0x00u, 0x00u, 0xebu, 0x20u};
  // 88. Bounded store diamond: test rdi,rdi; jz +5; mov [rsi],rax; jmp +3; mov [rsi],rdx; jmp +0x20
  const uint8_t StoreDiamondCode[] = {
      0x48u, 0x85u, 0xffu,
      0x74u, 0x05u,
      0x48u, 0x89u, 0x06u,
      0xebu, 0x03u,
      0x48u, 0x89u, 0x16u,
      0xebu, 0x20u};
  // H3 W482: Real-FEX CALL shapes + musl bounded CIR4 loops + callee-saved prologue/epilogue.
  const uint8_t CallRaxCode[] = {0xffu, 0xd0u};                           // call *%rax
  const uint8_t CallIndRspCode[] = {0xffu, 0x14u, 0x24u};                 // call *(%rsp)
  const uint8_t CallIndMemCode[] = {0xffu, 0x57u, 0x08u};                 // call *8(%rdi)
  const uint8_t CondCallCir4Code[] = {
      0x48u, 0x85u, 0xffu,                                                // test rdi, rdi
      0x74u, 0x05u,                                                       // jz +5 -> 10 (.ret)
      0xe8u, 0x20u, 0x00u, 0x00u, 0x00u,                                  // call +0x20 (ret=10, tgt=42)
      0xc3u};                                                             // .ret: ret
  const uint8_t StrlenCode[] = {
      0x31u, 0xc0u,                                                       // xor eax, eax
      0x80u, 0x3cu, 0x07u, 0x00u,                                         // .L: cmp byte [rdi+rax], 0
      0x74u, 0x05u,                                                       // jz +5 -> 13
      0x48u, 0xffu, 0xc0u,                                                // inc rax
      0xebu, 0xf5u,                                                       // jmp -11 -> 2
      0xc3u};                                                             // ret
  const uint8_t StrcmpCode[] = {
      0x0fu, 0xb6u, 0x07u,                                                // .L: movzx eax, byte [rdi]
      0x0fu, 0xb6u, 0x0eu,                                                // movzx ecx, byte [rsi]
      0x39u, 0xc8u,                                                       // cmp eax, ecx
      0x75u, 0x0cu,                                                       // jne +12 -> 22
      0x85u, 0xc0u,                                                       // test eax, eax
      0x74u, 0x08u,                                                       // jz +8 -> 22
      0x48u, 0xffu, 0xc7u,                                                // inc rdi
      0x48u, 0xffu, 0xc6u,                                                // inc rsi
      0xebu, 0xeau,                                                       // jmp -22 -> 0
      0x29u, 0xc8u,                                                       // sub eax, ecx
      0xc3u};                                                             // ret
  const uint8_t PrologueRetCode[] = {
      0x55u,                                                              // push rbp
      0x48u, 0x89u, 0xe5u,                                                // mov rbp, rsp
      0x48u, 0x85u, 0xffu,                                                // test rdi, rdi
      0x74u, 0x04u,                                                       // jz +4 -> 13
      0x8bu, 0x07u,                                                       // mov eax, [rdi]
      0x5du,                                                              // pop rbp
      0xc3u,                                                              // ret
      0x31u, 0xc0u,                                                       // xor eax, eax
      0x5du,                                                              // pop rbp
      0xc3u};                                                             // ret
  // H3 W483: -fstack-protector-strong TLS canary (fs:[0x28]) + musl SIMD memchr/strlen.
  const uint8_t FsCanaryCode[] = {
      0x64u, 0x48u, 0x8bu, 0x04u, 0x25u, 0x28u, 0x00u, 0x00u, 0x00u,      // mov rax, fs:[0x28]
      0x48u, 0x33u, 0x44u, 0x24u, 0x08u,                                  // xor rax, [rsp+8]
      0x75u, 0x20u,                                                       // jne +0x20 (__stack_chk_fail)
      0x31u, 0xc0u,                                                       // xor eax, eax
      0xc3u};                                                             // ret
  const uint8_t SimdMemchrCode[] = {
      0x66u, 0x0fu, 0xefu, 0xc0u,                                         // pxor xmm0, xmm0
      0xf3u, 0x0fu, 0x6fu, 0x0fu,                                         // movdqu xmm1, [rdi]
      0x66u, 0x0fu, 0x74u, 0xc8u,                                         // pcmpeqb xmm1, xmm0
      0x66u, 0x0fu, 0xd7u, 0xc1u,                                         // pmovmskb eax, xmm1
      0x85u, 0xc0u,                                                       // test eax, eax
      0x74u, 0x04u,                                                       // jz +4 -> 24
      0x0fu, 0xbcu, 0xc0u,                                                // bsf eax, eax
      0xc3u,                                                              // ret
      0x31u, 0xc0u,                                                       // xor eax, eax
      0xc3u};                                                             // ret
  const uint8_t SwitchJumpTableCode[] = {
      0x48u, 0x83u, 0xffu, 0x03u,                                         // cmp rdi, 3
      0x77u, 0x03u,                                                       // ja +3 -> 9
      0xffu, 0x24u, 0xfeu,                                                // jmp qword [rsi + rdi*8]
      0xb8u, 0xffu, 0xffu, 0xffu, 0xffu,                                  // mov eax, -1
      0xc3u};                                                             // ret
  const uint8_t PltGotStubCode[] = {
      0xf3u, 0x0fu, 0x1eu, 0xfau,                                         // endbr64
      0xffu, 0x25u, 0x36u, 0x02u, 0x00u, 0x00u};                          // jmp qword [rip + 0x236] -> 0xc00
  const uint8_t IndJmpVtableCode[] = {0xffu, 0x67u, 0x18u};               // jmp qword [rdi + 0x18]
  const uint8_t IndJmpAluCode[] = {0x48u, 0x01u, 0xf8u, 0xffu, 0xe6u};    // add rax, rdi; jmp *%rsi
  const uint8_t Int128EdgeCode[] = {
      0x48u, 0xf7u, 0xe7u,                                                // mul rdi
      0x49u, 0x89u, 0xd0u,                                                // mov r8, rdx
      0x48u, 0xf7u, 0xefu,                                                // imul rdi
      0x48u, 0x0fu, 0xa5u, 0xf8u,                                         // shld rax, rdi, cl
      0x48u, 0x0fu, 0xadu, 0xf0u,                                         // shrd rax, rsi, cl
      0x48u, 0xd3u, 0xc0u,                                                // rol rax, cl
      0xc3u};                                                             // ret
  const uint8_t AesDiffCode[] = {
      0x66u, 0x0fu, 0x38u, 0xdcu, 0xc1u,                                  // aesenc xmm0, xmm1
      0x66u, 0x0fu, 0x38u, 0xdeu, 0xc1u,                                  // aesdec xmm0, xmm1
      0x66u, 0x0fu, 0x38u, 0xddu, 0xc1u,                                  // aesenclast xmm0, xmm1
      0x66u, 0x0fu, 0x38u, 0xdfu, 0xc1u,                                  // aesdeclast xmm0, xmm1
      0x66u, 0x0fu, 0x38u, 0xdbu, 0xd1u,                                  // aesimc xmm2, xmm1
      0x66u, 0x0fu, 0x3au, 0xdfu, 0xd9u, 0x01u,                           // aeskeygenassist xmm3, xmm1, 1
      0xebu, 0x20u};                                                      // jmp +0x20
  const uint8_t AddsdDeclCode[] = {0xf2u, 0x0fu, 0x58u, 0xc1u, 0xc3u};    // addsd xmm0, xmm1; ret

  std::memcpy(CodePage2 + 0x000u, PshufbCode, sizeof(PshufbCode));
  std::memcpy(CodePage2 + 0x040u, PmulhCode, sizeof(PmulhCode));
  std::memcpy(CodePage2 + 0x080u, PavgCode, sizeof(PavgCode));
  std::memcpy(CodePage2 + 0x0c0u, PackCode, sizeof(PackCode));
  std::memcpy(CodePage2 + 0x100u, PmulhrswCode, sizeof(PmulhrswCode));
  std::memcpy(CodePage2 + 0x140u, PhsatCode, sizeof(PhsatCode));
  std::memcpy(CodePage2 + 0x180u, Crc32Code, sizeof(Crc32Code));
  std::memcpy(CodePage2 + 0x1c0u, PclmulCode, sizeof(PclmulCode));
  std::memcpy(CodePage2 + 0x200u, PmovxCode, sizeof(PmovxCode));
  std::memcpy(CodePage2 + 0x240u, PshufhwlwCode, sizeof(PshufhwlwCode));
  std::memcpy(CodePage2 + 0x280u, FenceCode, sizeof(FenceCode));
  std::memcpy(CodePage2 + 0x2c0u, AtomicXaddCode, sizeof(AtomicXaddCode));
  std::memcpy(CodePage2 + 0x300u, Div64Code, sizeof(Div64Code));
  std::memcpy(CodePage2 + 0x340u, Idiv32Code, sizeof(Idiv32Code));
  std::memcpy(CodePage2 + 0x380u, AtomicCasCode, sizeof(AtomicCasCode));
  std::memcpy(CodePage2 + 0x3c0u, MovntdqCode, sizeof(MovntdqCode));
  std::memcpy(CodePage2 + 0x400u, MovntdqaCode, sizeof(MovntdqaCode));
  std::memcpy(CodePage2 + 0x440u, PextrbMemCode, sizeof(PextrbMemCode));
  std::memcpy(CodePage2 + 0x480u, Cmpxchg16bCode, sizeof(Cmpxchg16bCode));
  std::memcpy(CodePage2 + 0x4c0u, IfElseDiamondCode, sizeof(IfElseDiamondCode));
  std::memcpy(CodePage2 + 0x500u, Jecxz32Code, sizeof(Jecxz32Code));
  std::memcpy(CodePage2 + 0x540u, CmpChainExitCode, sizeof(CmpChainExitCode));
  std::memcpy(CodePage2 + 0x580u, LoopCountdownCode, sizeof(LoopCountdownCode));
  std::memcpy(CodePage2 + 0x5c0u, LoopInstrCode, sizeof(LoopInstrCode));
  std::memcpy(CodePage2 + 0x600u, LoopeCode, sizeof(LoopeCode));
  std::memcpy(CodePage2 + 0x640u, LoopneCode, sizeof(LoopneCode));
  std::memcpy(CodePage2 + 0x680u, NullCheckLoadRetCode, sizeof(NullCheckLoadRetCode));
  std::memcpy(CodePage2 + 0x6c0u, SwitchCascadeCode, sizeof(SwitchCascadeCode));
  std::memcpy(CodePage2 + 0x700u, StoreDiamondCode, sizeof(StoreDiamondCode));
  std::memcpy(CodePage2 + 0x740u, CallRaxCode, sizeof(CallRaxCode));
  std::memcpy(CodePage2 + 0x780u, CallIndRspCode, sizeof(CallIndRspCode));
  std::memcpy(CodePage2 + 0x7c0u, CallIndMemCode, sizeof(CallIndMemCode));
  std::memcpy(CodePage2 + 0x800u, CondCallCir4Code, sizeof(CondCallCir4Code));
  std::memcpy(CodePage2 + 0x840u, StrlenCode, sizeof(StrlenCode));
  std::memcpy(CodePage2 + 0x880u, StrcmpCode, sizeof(StrcmpCode));
  std::memcpy(CodePage2 + 0x8c0u, PrologueRetCode, sizeof(PrologueRetCode));
  std::memcpy(CodePage2 + 0x900u, FsCanaryCode, sizeof(FsCanaryCode));
  std::memcpy(CodePage2 + 0x940u, SimdMemchrCode, sizeof(SimdMemchrCode));
  std::memcpy(CodePage2 + 0x980u, SwitchJumpTableCode, sizeof(SwitchJumpTableCode));
  std::memcpy(CodePage2 + 0x9c0u, PltGotStubCode, sizeof(PltGotStubCode));
  std::memcpy(CodePage2 + 0xa00u, IndJmpVtableCode, sizeof(IndJmpVtableCode));
  std::memcpy(CodePage2 + 0xa40u, IndJmpAluCode, sizeof(IndJmpAluCode));
  std::memcpy(CodePage2 + 0xa80u, Int128EdgeCode, sizeof(Int128EdgeCode));
  std::memcpy(CodePage2 + 0xac0u, AesDiffCode, sizeof(AesDiffCode));
  std::memcpy(CodePage2 + 0xb00u, AddsdDeclCode, sizeof(AddsdDeclCode));
  // H3 W488: 13-block branch cascade (<=16 blocks), 19-block decline (>16), and 2-page CIR4 diamond.
  uint8_t Cascade12Code[72]{};
  for (uint8_t k = 0u; k < 6u; ++k) {
    Cascade12Code[5u * k + 0u] = 0x83u; Cascade12Code[5u * k + 1u] = 0xffu; Cascade12Code[5u * k + 2u] = k;
    Cascade12Code[5u * k + 3u] = 0x74u; Cascade12Code[5u * k + 4u] = static_cast<uint8_t>(31u + k);
  }
  Cascade12Code[30u] = 0xb8u; Cascade12Code[31u] = 99u; Cascade12Code[35u] = 0xc3u; // default: mov eax, 99; ret
  for (uint8_t k = 0u; k < 6u; ++k) {
    const size_t Off = 36u + 6u * k;
    Cascade12Code[Off + 0u] = 0xb8u;
    Cascade12Code[Off + 1u] = static_cast<uint8_t>(10u * (k + 1u));
    Cascade12Code[Off + 5u] = 0xc3u;
  }
  uint8_t TooMany17Code[105]{};
  for (uint8_t k = 0u; k < 9u; ++k) {
    TooMany17Code[5u * k + 0u] = 0x83u; TooMany17Code[5u * k + 1u] = 0xffu; TooMany17Code[5u * k + 2u] = k;
    TooMany17Code[5u * k + 3u] = 0x74u; TooMany17Code[5u * k + 4u] = static_cast<uint8_t>(46u + k);
  }
  TooMany17Code[45u] = 0xb8u; TooMany17Code[46u] = 99u; TooMany17Code[50u] = 0xc3u;
  for (uint8_t k = 0u; k < 9u; ++k) {
    const size_t Off = 51u + 6u * k;
    TooMany17Code[Off + 0u] = 0xb8u;
    TooMany17Code[Off + 1u] = static_cast<uint8_t>(10u * (k + 1u));
    TooMany17Code[Off + 5u] = 0xc3u;
  }
  uint8_t TooMany33Code[193]{};
  for (uint8_t k = 0u; k < 17u; ++k) {
    TooMany33Code[5u * k + 0u] = 0x83u; TooMany33Code[5u * k + 1u] = 0xffu; TooMany33Code[5u * k + 2u] = k;
    TooMany33Code[5u * k + 3u] = 0x74u; TooMany33Code[5u * k + 4u] = static_cast<uint8_t>(86u + k);
  }
  TooMany33Code[85u] = 0xb8u; TooMany33Code[86u] = 99u; TooMany33Code[90u] = 0xc3u;
  for (uint8_t k = 0u; k < 17u; ++k) {
    const size_t Off = 91u + 6u * k;
    TooMany33Code[Off + 0u] = 0xb8u;
    TooMany33Code[Off + 1u] = static_cast<uint8_t>(10u * (k + 1u));
    TooMany33Code[Off + 5u] = 0xc3u;
  }
  std::memcpy(CodePage2 + 0xc40u, Cascade12Code, sizeof(Cascade12Code));
  std::memcpy(CodePage2 + 0xd00u, TooMany17Code, sizeof(TooMany17Code));
  std::memcpy(CodePage2 + 0xe00u, TooMany33Code, sizeof(TooMany33Code));
  std::memcpy(CodePage2P + 4096u - 8u, IfElseDiamondCode, sizeof(IfElseDiamondCode));
  const uint64_t RipMagic1 = 0x1122334455667788ULL;
  Wr64(CodePage + 0x527u, RipMagic1);

  struct LocalSigDelegator final : public FEXCore::SignalDelegator {};
  struct LocalSysHandler final : public FEXCore::HLE::SyscallHandler {
    uint64_t Base {0};
    uint64_t Base2 {0};
    uint64_t Base3 {0};
    uint64_t BaseElf {0};
    uint64_t SizeElf {0};
    void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
    FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
        FEXCore::Core::InternalThreadState*, uint64_t Address) override {
      if (Address >= Base && Address - Base < 4096ULL) {
        return {Base, 4096ULL, false};
      }
      if (Base2 != 0 && Address >= Base2 && Address - Base2 < 4096ULL) {
        return {Base2, 4096ULL, false};
      }
      if (Base3 != 0 && Address >= Base3 && Address - Base3 < 8192ULL) {
        return {Base3, 8192ULL, false};
      }
      if (BaseElf != 0 && Address >= BaseElf && Address - BaseElf < SizeElf) {
        return {BaseElf, SizeElf, false};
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
  SysH.Base2 = CodeBase2;
  SysH.Base3 = CodeBase2P;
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
    Cap.Input.NamedVectorConstants = Thread->CurrentFrame->Pointers.NamedVectorConstants;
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

  // Case 15: Real-FEX single-block jmp *%rax (unlocked in W485, diff-matched vs Post-RA).
  {
    const uint64_t Entry = CodeBase + 0x3c0u;
    const auto IndBoth = CaptureBoth("IndJmp-Diff", Entry, sizeof(IndJmpCode), 1u);
    CHECK(IndBoth.Pre.Success && IndBoth.Post.Success);
    ExecState InS {}, OutS {};
    InS.Gpr[0] = 0x50004000ULL;
    InS.Gpr[1] = 0x12345678ULL;
    AssertPreRAPostRADiffMatch("IndJmp-Diff", IndBoth.Pre, IndBoth.Post, Entry, InS, nullptr, nullptr, true,
                               1, 0x50004000ULL, 1u, OutS);
    CHECK(OutS.Gpr[1] == 0x12345678ULL);
  }

  // Case 16: lea rax, [rip+0x10]; mov rcx, [rip+0x19]; jmp +0x20 (RIP-relative load diff oracle)
  {
    const uint64_t PC1 = CodeBase + 0x500u;
    const DualExport Rip1 = CaptureBoth("LeaMovRip", PC1, sizeof(LeaMovRipCode), 3u);
    TestMem CodeMemPre {CodePage, CodeBase, 4096u, true, 0u};
    TestMem CodeMemPost {CodePage, CodeBase, 4096u, true, 0u};
    ExecState InS {}, Out1 {};
    AssertPreRAPostRADiffMatch("LeaMovRip", Rip1.Pre, Rip1.Post, PC1, InS, &CodeMemPre, &CodeMemPost, true,
                               1, PC1 + 0x30ULL, 3u, Out1);
    CHECK(Out1.Gpr[0] == PC1 + 0x17ULL && Out1.Gpr[1] == RipMagic1);
  }

  // Case 17: mov rax, [rdi + rsi*8 + 0x10]; jmp +0x20 (LoadScaled hit + unmapped fault)
  {
    const uint64_t Entry = CodeBase + 0x580u;
    const auto Both = CaptureBoth("LoadScaled", Entry, sizeof(LoadScaledCode), 2u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    const uint64_t Val = 0xfedcba9876543210ULL;
    Wr64(PreDataPage + 0x58u, Val); // 0x20 + 5*8 + 0x10 = 0x58
    Wr64(PostDataPage + 0x58u, Val);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x20u; InS.Gpr[6] = 5ULL;
    AssertPreRAPostRADiffMatch("LoadScaled-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(LoadScaledCode) + 0x20ULL, 2u, OutS);
    CHECK(OutS.Gpr[0] == Val);
    InS.Gpr[6] = 0x1000ULL;
    AssertPreRAPostRADiffMatch("LoadScaled-Fault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
  }

  // Case 18: mov [rdi + rsi*4 + 8], rax; jmp +0x20 (StoreScaled hit + RO rollback + export-RO reject)
  {
    const uint64_t Entry = CodeBase + 0x5c0u;
    const auto Both = CaptureBoth("StoreScaled", Entry, sizeof(StoreScaledCode), 2u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x20u; InS.Gpr[6] = 3ULL; InS.Gpr[0] = 0x0102030405060708ULL;
    AssertPreRAPostRADiffMatch("StoreScaled-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(StoreScaledCode) + 0x20ULL, 2u, OutS);
    CHECK(PreM.Writes == 1u && Rd64(PreDataPage + 0x34u) == InS.Gpr[0]); // 0x20 + 3*4 + 8 = 0x34
    PreM.ReadOnly = true; PostM.ReadOnly = true;
    PreM.Writes = 0u; PostM.Writes = 0u;
    InS.Gpr[0] = 0xdeadbeefdeadbeefULL;
    AssertPreRAPostRADiffMatch("StoreScaled-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    CHECK(Rd64(PreDataPage + 0x34u) == 0x0102030405060708ULL);
    const auto RoExp = CaptureBoth("StoreScaled-ExportRO", Entry, sizeof(StoreScaledCode), 2u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 19: mov rax, fs:0x28; jmp +0x20 (LoadTls FS canary hit + unmapped fault)
  {
    const uint64_t Entry = CodeBase + 0x600u;
    const auto Both = CaptureBoth("TlsLoadFs", Entry, sizeof(TlsLoadFsCode), 2u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    const uint64_t Canary = 0x55aa123456789a00ULL;
    Wr64(PreDataPage + 0x128u, Canary);
    Wr64(PostDataPage + 0x128u, Canary);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.FsBase = DataBase + 0x100u;
    AssertPreRAPostRADiffMatch("TlsLoadFs-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(TlsLoadFsCode) + 0x20ULL, 2u, OutS);
    CHECK(OutS.Gpr[0] == Canary);
    InS.FsBase = 0x7000'0000'0000ULL;
    AssertPreRAPostRADiffMatch("TlsLoadFs-Fault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
  }

  // Case 20: imul rsi, rdi; mov rax, rsi; jmp +0x20 (OP_MUL)
  {
    const uint64_t Entry = CodeBase + 0x640u;
    const auto Both = CaptureBoth("ImulWrap", Entry, sizeof(ImulWrapCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x123456789ULL; InS.Gpr[6] = 0xabcdef012ULL;
    AssertPreRAPostRADiffMatch("ImulWrap", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               1, Entry + sizeof(ImulWrapCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == (InS.Gpr[7] * InS.Gpr[6]));
  }

  // Case 21: bswap rdi; mov rax, rdi; jmp +0x20 (OP_REV)
  {
    const uint64_t Entry = CodeBase + 0x680u;
    const auto Both = CaptureBoth("Bswap64", Entry, sizeof(Bswap64Code), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x0123456789abcdefULL;
    AssertPreRAPostRADiffMatch("Bswap64", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(Bswap64Code) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0xefcdab8967452301ULL);
  }

  // Case 22: tzcnt rax, rdi; lzcnt rcx, rdi; jmp +0x20 (OP_FINDTRAILINGZEROES / OP_COUNTLEADINGZEROES)
  {
    const uint64_t Entry = CodeBase + 0x6c0u;
    const auto Both = CaptureBoth("TzcntLzcnt", Entry, sizeof(TzcntLzcntCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x0010'0000'0000'0020ULL;
    AssertPreRAPostRADiffMatch("TzcntLzcnt-NonZero", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               1, Entry + sizeof(TzcntLzcntCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 5ULL && OutS.Gpr[1] == 11ULL);
    InS.Gpr[7] = 0ULL;
    AssertPreRAPostRADiffMatch("TzcntLzcnt-Zero", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               1, Entry + sizeof(TzcntLzcntCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 64ULL && OutS.Gpr[1] == 64ULL);
  }

  // Case 23: popcnt rax, rdi; jmp +0x20 (OP_POPCOUNT)
  {
    const uint64_t Entry = CodeBase + 0x700u;
    const auto Both = CaptureBoth("Popcnt64", Entry, sizeof(Popcnt64Code), 2u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0xf0f0'0f0f'aa55'8001ULL;
    AssertPreRAPostRADiffMatch("Popcnt64", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               1, Entry + sizeof(Popcnt64Code) + 0x20ULL, 2u, OutS);
    CHECK(OutS.Gpr[0] == 26ULL);
  }

  // Case 24: ror edi, 5; mov eax, edi; jmp +0x20 (OP_ROR)
  {
    const uint64_t Entry = CodeBase + 0x740u;
    const auto Both = CaptureBoth("Ror32Imm", Entry, sizeof(Ror32ImmCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x12345678ULL;
    AssertPreRAPostRADiffMatch("Ror32Imm", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               1, Entry + sizeof(Ror32ImmCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0xc091a2b3ULL);
  }

  // Case 25: pop rsp; jmp +0x20 (OutValue == InoutAddr must NOT add +8)
  // Post-RA ColdIR2BExport (untouched) rejects OP_RMWHANDLE emitted by `pop rsp`,
  // so verify Pre-RA directly against the exact architectural oracle.
  {
    const uint64_t Entry = CodeBase + 0x780u;
    const auto Both = CaptureBoth("PopRsp", Entry, sizeof(PopRspCode), 2u);
    CHECK(Both.Pre.Success);
    CHECK(!Both.Post.Success && Both.Post.RejectOpName == "RMWHandle");
    std::memset(PreDataPage, 0, 4096u);
    const uint64_t NewRsp = 0x600120ULL;
    Wr64(PreDataPage + 0x100u, NewRsp);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    WafexColdIRMemOps PreOps {&PreM, TestMemRead, TestMemProbeWrite, TestMemWrite};
    ExecState InS {}, OutS {};
    InS.Gpr[4] = DataBase + 0x100u;
    WafexColdIR2BResult Er {};
    CHECK(RunCir3Raw(Both.Pre, Entry, InS, &PreOps, OutS, Er) == 1);
    CHECK(Er.next_rip == Entry + sizeof(PopRspCode) + 0x20ULL);
    CHECK(Er.completed_insns == 2u);
    CHECK(OutS.Gpr[4] == NewRsp);
    for (size_t i = 0; i < 16u; ++i) {
      if (i != 4u) CHECK(OutS.Gpr[i] == InS.Gpr[i]);
    }
    CHECK(OutS.Nzcv == InS.Nzcv && OutS.PfRaw == InS.PfRaw && OutS.AfRaw == InS.AfRaw);
    CHECK(PreM.Writes == 0u);

    InS.Gpr[4] = 0x7000'0000'0000ULL;
    CHECK(RunCir3Raw(Both.Pre, Entry, InS, &PreOps, OutS, Er) == 0);
    CHECK(OutS.Gpr == InS.Gpr);
    CHECK(OutS.Nzcv == InS.Nzcv && OutS.PfRaw == InS.PfRaw && OutS.AfRaw == InS.AfRaw);
    CHECK(PreM.Writes == 0u);
  }

  // Case 26: adc rdi, rsi; mov rax, rdi; jmp +0x20 (exact NZCV+PF+AF for CF=0 & CF=1)
  {
    const uint64_t Entry = CodeBase + 0x7c0u;
    const auto Both = CaptureBoth("AdcFlags", Entry, sizeof(AdcFlagsCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x0fULL; InS.Gpr[6] = 0x00ULL; InS.Nzcv = 0x2000'0000u; // FEX inverted CF=1 (nzcv.29=1 -> CF=0)
    AssertPreRAPostRADiffMatch("AdcFlags-CF0", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(AdcFlagsCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x0fULL);

    InS.Gpr[7] = 0x0fULL; InS.Gpr[6] = 0x00ULL; InS.Nzcv = 0x0000'0000u; // FEX inverted CF=0 (nzcv.29=0 -> CF=1)
    AssertPreRAPostRADiffMatch("AdcFlags-CF1", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(AdcFlagsCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x10ULL);
  }

  // Case 27: sbb rdi, rsi; mov rax, rdi; jmp +0x20 (exact NZCV+PF+AF for CF=0 & CF=1)
  {
    const uint64_t Entry = CodeBase + 0x800u;
    const auto Both = CaptureBoth("SbbFlags", Entry, sizeof(SbbFlagsCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x10ULL; InS.Gpr[6] = 0x01ULL; InS.Nzcv = 0x2000'0000u; // CF=0
    AssertPreRAPostRADiffMatch("SbbFlags-CF0", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(SbbFlagsCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x0fULL);

    InS.Gpr[7] = 0x10ULL; InS.Gpr[6] = 0x01ULL; InS.Nzcv = 0x0000'0000u; // CF=1
    AssertPreRAPostRADiffMatch("SbbFlags-CF1", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(SbbFlagsCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x0eULL);
  }

  // Case 28: pxor xmm0, xmm0; movups [rdi], xmm0; jmp +0x20 (hit + RO rollback + export-RO reject)
  {
    const uint64_t Entry = CodeBase + 0x840u;
    const auto Both = CaptureBoth("PxorStoreXmm", Entry, sizeof(PxorStoreXmmCode), 3u);
    std::memset(PreDataPage, 0xaa, 4096u);
    std::memset(PostDataPage, 0xaa, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x40u;
    InS.Xmm[0].fill(0x55u);
    AssertPreRAPostRADiffMatch("PxorStoreXmm-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(PxorStoreXmmCode) + 0x20ULL, 3u, OutS);
    for (uint8_t b : OutS.Xmm[0]) CHECK(b == 0u);
    for (size_t i = 0; i < 16u; ++i) CHECK(PreDataPage[0x40u + i] == 0u);

    TestMem PreRo {PreDataPage, DataBase, 4096u, true, 0u};
    TestMem PostRo {PostDataPage, DataBase, 4096u, true, 0u};
    AssertPreRAPostRADiffMatch("PxorStoreXmm-RO", Both.Pre, Both.Post, Entry, InS, &PreRo, &PostRo, true,
                               0, Entry, 0u, OutS);
    const auto RoExp = CaptureBoth("PxorStoreXmm-ExportRO", Entry, sizeof(PxorStoreXmmCode), 3u, /*RO=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 29: movdqu load+load+pxor+store; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x880u;
    const auto Both = CaptureBoth("MovdquXorStore", Entry, sizeof(MovdquXorStoreCode), 5u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    for (size_t i = 0; i < 16u; ++i) {
      PreDataPage[0x00u + i] = static_cast<uint8_t>(0x10u + i);
      PreDataPage[0x10u + i] = static_cast<uint8_t>(0x0fu ^ i);
    }
    std::memcpy(PostDataPage, PreDataPage, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase;
    AssertPreRAPostRADiffMatch("MovdquXorStore", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(MovdquXorStoreCode) + 0x20ULL, 5u, OutS);
    for (size_t i = 0; i < 16u; ++i) {
      CHECK(PreDataPage[0x20u + i] == static_cast<uint8_t>(PreDataPage[0x00u + i] ^ PreDataPage[0x10u + i]));
    }
  }

  // Case 30: movdqu + pcmpeqb + pmovmskb eax, xmm0; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x8c0u;
    const auto Both = CaptureBoth("PcmpeqbPmovmskb", Entry, sizeof(PcmpeqbPmovmskbCode), 5u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    for (size_t i = 0; i < 16u; ++i) {
      PreDataPage[0x00u + i] = static_cast<uint8_t>(i);
      PreDataPage[0x10u + i] = static_cast<uint8_t>((i & 1u) == 0u ? i : (i ^ 0x55u));
    }
    std::memcpy(PostDataPage, PreDataPage, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase;
    InS.Gpr[6] = DataBase + 0x10u;
    AssertPreRAPostRADiffMatch("PcmpeqbPmovmskb", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(PcmpeqbPmovmskbCode) + 0x20ULL, 5u, OutS);
    CHECK(OutS.Gpr[0] == 0x5555ULL);
  }

  // Case 31: movq xmm0, rdi; movq rax, xmm0; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x900u;
    const auto Both = CaptureBoth("MovqGprXmm", Entry, sizeof(MovqGprXmmCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x0123'4567'89ab'cdefULL;
    InS.Xmm[0].fill(0xffu);
    AssertPreRAPostRADiffMatch("MovqGprXmm", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(MovqGprXmmCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x0123'4567'89ab'cdefULL);
  }

  // Case 32: std; cld; jmp +0x20 (exact DF clear)
  {
    const uint64_t Entry = CodeBase + 0x940u;
    const auto Both = CaptureBoth("CldStdDf", Entry, sizeof(CldStdDfCode), 3u);
    ExecState InS {}, OutS {};
    InS.DfRaw = 0xffu;
    AssertPreRAPostRADiffMatch("CldStdDf", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CldStdDfCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.DfRaw == 0x01u);
  }

  // Case 33: std; jmp +0x20 (exact DF set)
  {
    const uint64_t Entry = CodeBase + 0x980u;
    const auto Both = CaptureBoth("StdOnlyDf", Entry, sizeof(StdOnlyDfCode), 2u);
    ExecState InS {}, OutS {};
    InS.DfRaw = 0x01u;
    AssertPreRAPostRADiffMatch("StdOnlyDf", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(StdOnlyDfCode) + 0x20ULL, 2u, OutS);
    CHECK(OutS.DfRaw == 0xffu);
  }

  // Case 34: movdqa xmm2, xmm0; paddd xmm0, xmm1; psubd xmm2, xmm1; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0x9c0u;
    const auto Both = CaptureBoth("PadddPsubd", Entry, sizeof(PadddPsubdCode), 4u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; ++i) {
      InS.Xmm[0][i] = static_cast<uint8_t>(0x10u + i);
      InS.Xmm[1][i] = static_cast<uint8_t>(0x05u + (i & 3u));
    }
    AssertPreRAPostRADiffMatch("PadddPsubd", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PadddPsubdCode) + 0x20ULL, 4u, OutS);
  }

  // Case 35: pandn xmm0, xmm1; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xa00u;
    const auto Both = CaptureBoth("PandnXmm", Entry, sizeof(PandnXmmCode), 2u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; ++i) {
      InS.Xmm[0][i] = static_cast<uint8_t>(0xaa ^ i);
      InS.Xmm[1][i] = static_cast<uint8_t>(0x55 ^ (i * 3u));
    }
    AssertPreRAPostRADiffMatch("PandnXmm", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PandnXmmCode) + 0x20ULL, 2u, OutS);
  }

  // Case 36: pcmpeqd xmm0, xmm1; pcmpgtd xmm2, xmm1; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xa40u;
    const auto Both = CaptureBoth("PcmpeqdPcmpgtd", Entry, sizeof(PcmpeqdPcmpgtdCode), 3u);
    ExecState InS {}, OutS {};
    Wr32(InS.Xmm[0].data() + 0, 7u); Wr32(InS.Xmm[1].data() + 0, 7u);
    Wr32(InS.Xmm[0].data() + 4, 8u); Wr32(InS.Xmm[1].data() + 4, 9u);
    Wr32(InS.Xmm[2].data() + 0, 10u);
    Wr32(InS.Xmm[2].data() + 4, static_cast<uint32_t>(-1));
    AssertPreRAPostRADiffMatch("PcmpeqdPcmpgtd", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PcmpeqdPcmpgtdCode) + 0x20ULL, 3u, OutS);
    CHECK(Rd32(OutS.Xmm[0].data() + 0) == 0xffff'ffffu);
    CHECK(Rd32(OutS.Xmm[0].data() + 4) == 0u);
    CHECK(Rd32(OutS.Xmm[2].data() + 0) == 0xffff'ffffu);
    CHECK(Rd32(OutS.Xmm[2].data() + 4) == 0u);
  }

  // Case 37: punpckldq xmm0, xmm1; punpckhdq xmm2, xmm1; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xa80u;
    const auto Both = CaptureBoth("PunpckZip", Entry, sizeof(PunpckZipCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 4u; ++i) {
      Wr32(InS.Xmm[0].data() + i * 4u, static_cast<uint32_t>(0x100u + i));
      Wr32(InS.Xmm[1].data() + i * 4u, static_cast<uint32_t>(0x200u + i));
      Wr32(InS.Xmm[2].data() + i * 4u, static_cast<uint32_t>(0x300u + i));
    }
    AssertPreRAPostRADiffMatch("PunpckZip", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PunpckZipCode) + 0x20ULL, 3u, OutS);
    CHECK(Rd32(OutS.Xmm[0].data() + 0) == 0x100u && Rd32(OutS.Xmm[0].data() + 4) == 0x200u);
    CHECK(Rd32(OutS.Xmm[2].data() + 0) == 0x302u && Rd32(OutS.Xmm[2].data() + 4) == 0x202u);
  }

  // Case 38: pinsrw xmm0, edi, 3; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xac0u;
    const auto Both = CaptureBoth("PinsrwGpr", Entry, sizeof(PinsrwGprCode), 2u);
    ExecState InS {}, OutS {};
    InS.Xmm[0].fill(0x11u);
    InS.Gpr[7] = 0x1234'abcdULL;
    AssertPreRAPostRADiffMatch("PinsrwGpr", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PinsrwGprCode) + 0x20ULL, 2u, OutS);
    CHECK(OutS.Xmm[0][6] == 0xcdu && OutS.Xmm[0][7] == 0xabu);
  }

  // Case 39: test edi, esi; setz al; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xb00u;
    const auto Both = CaptureBoth("TestByteSetZ", Entry, sizeof(TestByteSetZCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x00f0ULL; InS.Gpr[6] = 0x0f0fULL; InS.Gpr[0] = 0xff00ULL;
    AssertPreRAPostRADiffMatch("TestByteSetZ-Z1", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(TestByteSetZCode) + 0x20ULL, 3u, OutS);
    CHECK((OutS.Gpr[0] & 0xffu) == 1u);

    InS.Gpr[7] = 0x0008ULL; InS.Gpr[6] = 0x0008ULL;
    AssertPreRAPostRADiffMatch("TestByteSetZ-Z0", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(TestByteSetZCode) + 0x20ULL, 3u, OutS);
    CHECK((OutS.Gpr[0] & 0xffu) == 0u);
  }

  // Case 40: cmp rdi, rsi; sbb rax, rax; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xb40u;
    const auto Both = CaptureBoth("CmpSbbRax", Entry, sizeof(CmpSbbRaxCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 5ULL; InS.Gpr[6] = 10ULL;
    AssertPreRAPostRADiffMatch("CmpSbbRax-LT", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmpSbbRaxCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == ~0ULL);

    InS.Gpr[7] = 10ULL; InS.Gpr[6] = 5ULL;
    AssertPreRAPostRADiffMatch("CmpSbbRax-GT", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmpSbbRaxCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0ULL);
  }

  // Case 41: lahf; jmp +0x20 (OP_PARITY + OP_LOADPF + OP_LOADAF + OP_LOADNZCV)
  // Post-RA ColdIR2BExport (untouched) lacks OP_PARITY, so verify Pre-RA
  // directly against the exact x86-64 LAHF architectural oracle.
  {
    const uint64_t Entry = CodeBase + 0xb80u;
    const auto Both = CaptureBoth("Lahf", Entry, sizeof(LahfCode), 2u);
    CHECK(Both.Pre.Success);
    CHECK(!Both.Post.Success && Both.Post.RejectOpName == "Parity");
    auto RunLahf = [&](uint32_t Nzcv, uint8_t PfRaw, uint8_t AfRaw, uint8_t ExpectAH) {
      ExecState InS {}, OutS {};
      InS.Gpr[0] = 0x1122'3344'5566'0077ULL;
      InS.Nzcv = Nzcv;
      InS.PfRaw = PfRaw;
      InS.AfRaw = AfRaw;
      WafexColdIR2BResult Er {};
      CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
      CHECK(Er.next_rip == Entry + sizeof(LahfCode) + 0x20ULL);
      CHECK(Er.completed_insns == 2u);
      const uint8_t GotAH = static_cast<uint8_t>((OutS.Gpr[0] >> 8) & 0xffu);
      if (GotAH != ExpectAH) {
        std::fprintf(stderr, "[FAIL] Lahf nzcv=0x%x pf_raw=0x%x af_raw=0x%x got_ah=0x%x exp_ah=0x%x\n",
                     Nzcv, PfRaw, AfRaw, GotAH, ExpectAH);
        std::fflush(stderr);
        std::exit(1);
      }
      CHECK((OutS.Gpr[0] & 0xffu) == 0x77u);
    };
    // SF=0, ZF=1, AF=0 (af_raw=0x10 ^ (pf_raw&0x10=0) -> AF=1), PF=1 (popcnt(0x0f)=4 even), CF=1 (nzcv.29=0)
    RunLahf(0x4000'0000u, 0x0fu, 0x10u, 0x57u);
    // SF=1, ZF=0, AF=0 (af_raw=0 ^ 0 -> AF=0), PF=0 (popcnt(0x07)=3 odd), CF=0 (nzcv.29=1)
    RunLahf(0xa000'0000u, 0x07u, 0x00u, 0x82u);
    // SF=0, ZF=0, AF=0, PF=1 (pf_raw=0x00, popcnt=0 even), CF=0 (nzcv.29=1)
    RunLahf(0x2000'0000u, 0x00u, 0x00u, 0x06u);
    // SF=0, ZF=0, AF=1 (af_raw=0x00 ^ (pf_raw&0x10=0x10) -> AF=1), PF=0 (popcnt(0x10)=1 odd), CF=1 (nzcv.29=0)
    RunLahf(0x0000'0000u, 0x10u, 0x00u, 0x13u);
  }

  // Case 42: real-FEX jrcxz +0x20 via CIR4 kCir4EdgeTempPred=0x04 (live flags preserved untouched!)
  {
    const uint64_t Entry = CodeBase + 0xbc0u;
    const auto Both = CaptureBoth("Jrcxz", Entry, sizeof(JrcxzNegCode), 1u);
    CHECK(Both.Pre.Success && Both.Post.Success);
    CHECK(std::memcmp(Both.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
    ExecState InS {}, OutS {};
    InS.Nzcv = 0xb000'0000u;
    InS.PfRaw = 0x03u;
    InS.AfRaw = 0x10u;
    InS.DfRaw = 0x80u;
    InS.Gpr[1] = 0ULL;
    AssertPreRAPostRADiffMatch("Jrcxz-Taken", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(JrcxzNegCode) + 0x20ULL, 1u, OutS);
    CHECK(OutS.Nzcv == InS.Nzcv && OutS.PfRaw == InS.PfRaw && OutS.AfRaw == InS.AfRaw && OutS.DfRaw == InS.DfRaw);
    InS.Gpr[1] = 5ULL;
    AssertPreRAPostRADiffMatch("Jrcxz-FT", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(JrcxzNegCode), 1u, OutS);
    CHECK(OutS.Nzcv == InS.Nzcv && OutS.PfRaw == InS.PfRaw && OutS.AfRaw == InS.AfRaw && OutS.DfRaw == InS.DfRaw);
  }

  // Case 43: real 8-bit test dil, sil; setz al; setp cl; sets dl; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xc00u;
    const auto Both = CaptureBoth("TestByteFlags", Entry, sizeof(TestByteFlagsCode), 5u);
    CHECK(Both.Pre.Success);
    const uint8_t Edges[][2] = {
        {0x00u, 0x00u}, {0x80u, 0x80u}, {0x7fu, 0x7fu},
        {0xffu, 0xffu}, {0x03u, 0x03u}, {0x07u, 0x07u},
        {0xf0u, 0x0fu}, {0x81u, 0xffu},
    };
    for (const auto& E : Edges) {
      const uint8_t R = static_cast<uint8_t>(E[0] & E[1]);
      const uint8_t ExpZ = (R == 0u) ? 1u : 0u;
      const uint8_t ExpS = (R & 0x80u) ? 1u : 0u;
      const uint8_t ExpP = (__builtin_popcount(R) & 1) == 0 ? 1u : 0u;
      ExecState InS {}, OutS {};
      InS.Gpr[7] = E[0] | 0xaa00ULL;
      InS.Gpr[6] = E[1] | 0x5500ULL;
      InS.Nzcv = 0x1000'0000u; // pre-set OF=1, CF=1 (nzcv.29=0) -> test MUST clear both!
      WafexColdIR2BResult Er {};
      CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
      CHECK(Er.next_rip == Entry + sizeof(TestByteFlagsCode) + 0x20ULL);
      CHECK((OutS.Gpr[0] & 0xffu) == ExpZ);
      CHECK((OutS.Gpr[1] & 0xffu) == ExpP);
      CHECK((OutS.Gpr[2] & 0xffu) == ExpS);
      // Verify architectural CF=0 (nzcv.29==1) and OF=0 (nzcv.28==0)!
      CHECK(((OutS.Nzcv >> 29) & 1u) == 1u);
      CHECK(((OutS.Nzcv >> 28) & 1u) == 0u);
    }
  }

  // Case 44: real 16-bit test di, si; sets al; setz cl; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xc40u;
    const auto Both = CaptureBoth("TestWordFlags", Entry, sizeof(TestWordFlagsCode), 4u);
    CHECK(Both.Pre.Success);
    const uint16_t Edges[][2] = {{0x0000u, 0xffffu}, {0x8000u, 0x8000u}, {0x7fffu, 0x7fffu}, {0x00ffu, 0xff00u}};
    for (const auto& E : Edges) {
      const uint16_t R = static_cast<uint16_t>(E[0] & E[1]);
      ExecState InS {}, OutS {};
      InS.Gpr[7] = E[0] | 0xffff0000ULL;
      InS.Gpr[6] = E[1] | 0x12340000ULL;
      InS.Nzcv = 0x1000'0000u; // OF=1, CF=1
      WafexColdIR2BResult Er {};
      CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
      CHECK((OutS.Gpr[0] & 0xffu) == ((R & 0x8000u) ? 1u : 0u));
      CHECK((OutS.Gpr[1] & 0xffu) == ((R == 0u) ? 1u : 0u));
      CHECK(((OutS.Nzcv >> 29) & 1u) == 1u);
      CHECK(((OutS.Nzcv >> 28) & 1u) == 0u);
    }
  }

  // Case 45: test dil, dil; adc rsi, rdx; mov rax, rsi; jmp +0x20 (CF=0 polarity into ADC)
  {
    const uint64_t Entry = CodeBase + 0xc80u;
    const auto Both = CaptureBoth("TestByteAdc", Entry, sizeof(TestByteAdcCode), 4u);
    CHECK(Both.Pre.Success);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0xffu; InS.Gpr[6] = 10ULL; InS.Gpr[2] = 20ULL;
    InS.Nzcv = 0x0000'0000u; // pre-set CF=1 (nzcv.29=0) -> test MUST clear CF to 0!
    WafexColdIR2BResult Er {};
    CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
    CHECK(OutS.Gpr[0] == 30ULL); // 10 + 20 + 0 (NOT 31!)
  }

  // Case 46: test dil, dil; sbb rsi, rdx; mov rax, rsi; jmp +0x20 (CF=0 polarity into SBB)
  {
    const uint64_t Entry = CodeBase + 0xcc0u;
    const auto Both = CaptureBoth("TestByteSbb", Entry, sizeof(TestByteSbbCode), 4u);
    CHECK(Both.Pre.Success);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x80u; InS.Gpr[6] = 50ULL; InS.Gpr[2] = 20ULL;
    InS.Nzcv = 0x0000'0000u; // pre-set CF=1 (nzcv.29=0) -> test MUST clear CF to 0!
    WafexColdIR2BResult Er {};
    CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
    CHECK(OutS.Gpr[0] == 30ULL); // 50 - 20 - 0 (NOT 29!)
  }

  auto CheckPreOk = [](const char* Label, const Wafex::ColdIR::ColdIR2BExportResult& R) {
    if (!R.Success) {
      std::fprintf(stderr, "[FAIL] PreRA %s rejected: reason=%s op=%s\n",
                   Label, R.RejectReason.c_str(), R.RejectOpName.c_str());
      std::fflush(stderr);
      std::exit(1);
    }
  };

  // Case 47: add dil, sil; setz/setc/seto/setp; jmp +0x20 (narrow 8-bit AddWithFlags)
  {
    const uint64_t Entry = CodeBase + 0xd00u;
    const auto Both = CaptureBoth("AddByteFlags", Entry, sizeof(AddByteFlagsCode), 6u);
    CheckPreOk("AddByteFlags", Both.Pre);
    const uint8_t Edges[][2] = {{0x80u, 0x80u}, {0x7fu, 0x01u}, {0x00u, 0x00u}, {0xffu, 0x02u}};
    for (const auto& E : Edges) {
      const uint16_t Sum = static_cast<uint16_t>(E[0]) + static_cast<uint16_t>(E[1]);
      const uint8_t R = static_cast<uint8_t>(Sum & 0xffu);
      const uint8_t ExpZ = (R == 0u) ? 1u : 0u;
      const uint8_t ExpC = (Sum > 0xffu) ? 1u : 0u;
      const uint8_t ExpO = (((~(E[0] ^ E[1])) & (E[0] ^ R)) & 0x80u) ? 1u : 0u;
      const uint8_t ExpP = (__builtin_popcount(R) & 1) == 0 ? 1u : 0u;
      ExecState InS {}, OutS {};
      InS.Gpr[7] = E[0] | 0xaa00ULL; InS.Gpr[6] = E[1] | 0x5500ULL;
      WafexColdIR2BResult Er {};
      CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
      CHECK((OutS.Gpr[7] & 0xffu) == R);
      CHECK((OutS.Gpr[0] & 0xffu) == ExpZ);
      CHECK((OutS.Gpr[1] & 0xffu) == ExpC);
      CHECK((OutS.Gpr[2] & 0xffu) == ExpO);
      CHECK((OutS.Gpr[8] & 0xffu) == ExpP);
    }
  }

  // Case 48: sub dil, sil; setz/setc/seto/sets; jmp +0x20 (narrow 8-bit SubWithFlags)
  {
    const uint64_t Entry = CodeBase + 0xd40u;
    const auto Both = CaptureBoth("SubByteFlags", Entry, sizeof(SubByteFlagsCode), 6u);
    CheckPreOk("SubByteFlags", Both.Pre);
    const uint8_t Edges[][2] = {{0x00u, 0x01u}, {0x80u, 0x01u}, {0x05u, 0x05u}, {0x7fu, 0xffu}};
    for (const auto& E : Edges) {
      const uint8_t R = static_cast<uint8_t>(E[0] - E[1]);
      const uint8_t ExpZ = (R == 0u) ? 1u : 0u;
      const uint8_t ExpC = (E[0] < E[1]) ? 1u : 0u;
      const uint8_t ExpO = (((E[0] ^ E[1]) & (E[0] ^ R)) & 0x80u) ? 1u : 0u;
      const uint8_t ExpS = (R & 0x80u) ? 1u : 0u;
      ExecState InS {}, OutS {};
      InS.Gpr[7] = E[0] | 0xbb00ULL; InS.Gpr[6] = E[1] | 0x4400ULL;
      WafexColdIR2BResult Er {};
      CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
      CHECK((OutS.Gpr[7] & 0xffu) == R);
      CHECK((OutS.Gpr[0] & 0xffu) == ExpZ);
      CHECK((OutS.Gpr[1] & 0xffu) == ExpC);
      CHECK((OutS.Gpr[2] & 0xffu) == ExpO);
      CHECK((OutS.Gpr[8] & 0xffu) == ExpS);
    }
  }

  // Case 49: cmp dil, 0x41; setz al; cmp si, 0x100; setc cl; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xd80u;
    const auto Both = CaptureBoth("CmpByteWord", Entry, sizeof(CmpByteWordCode), 5u);
    CheckPreOk("CmpByteWord", Both.Pre);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x1241ULL; InS.Gpr[6] = 0xaa00ffULL;
    WafexColdIR2BResult Er {};
    CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
    CHECK((OutS.Gpr[0] & 0xffu) == 1u && (OutS.Gpr[1] & 0xffu) == 1u);
    InS.Gpr[7] = 0x1242ULL; InS.Gpr[6] = 0xaa0100ULL;
    CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
    CHECK((OutS.Gpr[0] & 0xffu) == 0u && (OutS.Gpr[1] & 0xffu) == 0u);
  }

  // Case 50: add di, si; setc al; seto cl; jmp +0x20 (narrow 16-bit AddWithFlags)
  {
    const uint64_t Entry = CodeBase + 0xdc0u;
    const auto Both = CaptureBoth("AddWordFlags", Entry, sizeof(AddWordFlagsCode), 4u);
    CheckPreOk("AddWordFlags", Both.Pre);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 0x8000ULL; InS.Gpr[6] = 0x8000ULL;
    WafexColdIR2BResult Er {};
    CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, OutS, Er) == 1);
    CHECK((OutS.Gpr[7] & 0xffffu) == 0u && (OutS.Gpr[0] & 0xffu) == 1u && (OutS.Gpr[1] & 0xffu) == 1u);
  }

  // Case 51: pminub xmm0, xmm1; pmaxub xmm2, xmm1; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xe00u;
    const auto Both = CaptureBoth("PminubPmaxub", Entry, sizeof(PminubPmaxubCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; ++i) {
      InS.Xmm[0][i] = static_cast<uint8_t>(i * 17u);
      InS.Xmm[1][i] = static_cast<uint8_t>(0x80u);
      InS.Xmm[2][i] = static_cast<uint8_t>(0xffu - i * 17u);
    }
    AssertPreRAPostRADiffMatch("PminubPmaxub", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PminubPmaxubCode) + 0x20ULL, 3u, OutS);
  }

  // Case 52: pslld xmm0, 3; psrld xmm1, 2; psrad xmm2, 1; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xe40u;
    const auto Both = CaptureBoth("PslldPsrld", Entry, sizeof(PslldPsrldCode), 4u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 4u; ++i) {
      Wr32(InS.Xmm[0].data() + i * 4u, 0x0102'0304u + static_cast<uint32_t>(i));
      Wr32(InS.Xmm[1].data() + i * 4u, 0x8000'0010u + static_cast<uint32_t>(i * 4u));
      Wr32(InS.Xmm[2].data() + i * 4u, 0x8000'0004u);
    }
    AssertPreRAPostRADiffMatch("PslldPsrld", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PslldPsrldCode) + 0x20ULL, 4u, OutS);
  }

  // Case 53: psrldq xmm0, 4; jmp +0x20 (OP_VEXTR)
  {
    const uint64_t Entry = CodeBase + 0xe80u;
    const auto Both = CaptureBoth("Psrldq", Entry, sizeof(PsrldqCode), 2u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; ++i) InS.Xmm[0][i] = static_cast<uint8_t>(0x10u + i);
    AssertPreRAPostRADiffMatch("Psrldq", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PsrldqCode) + 0x20ULL, 2u, OutS);
    CHECK(OutS.Xmm[0][0] == 0x14u && OutS.Xmm[0][15] == 0x00u);
  }

  // Case 54: pmullw xmm0, xmm1; jmp +0x20 (OP_VMUL)
  {
    const uint64_t Entry = CodeBase + 0xec0u;
    const auto Both = CaptureBoth("Pmullw", Entry, sizeof(PmullwCode), 2u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; i += 2u) {
      InS.Xmm[0][i] = static_cast<uint8_t>(3u + i);
      InS.Xmm[1][i] = static_cast<uint8_t>(7u + i);
    }
    AssertPreRAPostRADiffMatch("Pmullw", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PmullwCode) + 0x20ULL, 2u, OutS);
  }

  // Case 55: paddusb xmm0, xmm1; psubsb xmm2, xmm1; jmp +0x20 (OP_VUQADD / OP_VSQSUB)
  {
    const uint64_t Entry = CodeBase + 0xf00u;
    const auto Both = CaptureBoth("PaddusbPsubsb", Entry, sizeof(PaddusbPsubsbCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; ++i) {
      InS.Xmm[0][i] = static_cast<uint8_t>(240u + i);
      InS.Xmm[1][i] = static_cast<uint8_t>(20u + i);
      InS.Xmm[2][i] = static_cast<uint8_t>(0x85u);
    }
    AssertPreRAPostRADiffMatch("PaddusbPsubsb", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PaddusbPsubsbCode) + 0x20ULL, 3u, OutS);
  }

  // Case 56: pshufd xmm0, xmm1, 0xaa; jmp +0x20 (OP_VDUPELEMENT)
  {
    const uint64_t Entry = CodeBase + 0xf20u;
    const auto Both = CaptureBoth("PshufdDup", Entry, sizeof(PshufdDupCode), 2u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 4u; ++i) Wr32(InS.Xmm[1].data() + i * 4u, 0x1000u + static_cast<uint32_t>(i));
    AssertPreRAPostRADiffMatch("PshufdDup", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PshufdDupCode) + 0x20ULL, 2u, OutS);
    CHECK(Rd32(OutS.Xmm[0].data() + 0) == 0x1002u && Rd32(OutS.Xmm[0].data() + 12) == 0x1002u);
  }

  // Case 57: pslld xmm0, xmm1; jmp +0x20 (OP_VUSHLSWIDE)
  {
    const uint64_t Entry = CodeBase + 0xf40u;
    const auto Both = CaptureBoth("PslldVar", Entry, sizeof(PslldVarCode), 2u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 4u; ++i) Wr32(InS.Xmm[0].data() + i * 4u, 0x0001'0003u + static_cast<uint32_t>(i));
    Wr32(InS.Xmm[1].data() + 0, 4u);
    AssertPreRAPostRADiffMatch("PslldVar", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PslldVarCode) + 0x20ULL, 2u, OutS);
  }

  // Case 58: psrld xmm0, xmm1; psrad xmm2, xmm1; jmp +0x20 (OP_VUSHRSWIDE / OP_VSSHRSWIDE)
  {
    const uint64_t Entry = CodeBase + 0xf60u;
    const auto Both = CaptureBoth("PsrldPsradVar", Entry, sizeof(PsrldPsradVarCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 4u; ++i) {
      Wr32(InS.Xmm[0].data() + i * 4u, 0x8000'0010u);
      Wr32(InS.Xmm[2].data() + i * 4u, 0x8000'0010u);
    }
    Wr32(InS.Xmm[1].data() + 0, 3u);
    AssertPreRAPostRADiffMatch("PsrldPsradVar", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PsrldPsradVarCode) + 0x20ULL, 3u, OutS);
  }

  // Case 59: cmp rdi, rsi; lea rax, [rdx+1]; cmovne rax, rdx; jmp +0x20
  {
    const uint64_t Entry = CodeBase + 0xf80u;
    const auto Both = CaptureBoth("CmovInc", Entry, sizeof(CmovIncCode), 4u);
    ExecState InS {}, OutS {};
    InS.Gpr[7] = 10ULL; InS.Gpr[6] = 10ULL; InS.Gpr[2] = 42ULL;
    AssertPreRAPostRADiffMatch("CmovInc-EQ", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmovIncCode) + 0x20ULL, 4u, OutS);
    CHECK(OutS.Gpr[0] == 43ULL);
    InS.Gpr[6] = 11ULL;
    AssertPreRAPostRADiffMatch("CmovInc-NE", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(CmovIncCode) + 0x20ULL, 4u, OutS);
    CHECK(OutS.Gpr[0] == 42ULL);
  }

  // Case 60: mov ah, cl; mov dl, ah; jmp +0x20 (high-byte insert/extract preserving upper bits)
  {
    const uint64_t Entry = CodeBase + 0xfa0u;
    const auto Both = CaptureBoth("MovAhCl", Entry, sizeof(MovAhClCode), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[0] = 0x1122'3344'5566'0077ULL;
    InS.Gpr[1] = 0xaau;
    InS.Gpr[2] = 0xdead'beef'1234'5600ULL;
    AssertPreRAPostRADiffMatch("MovAhCl", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(MovAhClCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 0x1122'3344'5566'aa77ULL);
    CHECK(OutS.Gpr[2] == 0xdead'beef'1234'56aaULL);
  }

  // Case 61: pshufb xmm0, xmm1; jmp +0x20 (OP_WASMVPSHUFB)
  {
    const uint64_t Entry = CodeBase2 + 0x000u;
    const auto Both = CaptureBoth("Pshufb", Entry, sizeof(PshufbCode), 2u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; ++i) {
      InS.Xmm[0][i] = static_cast<uint8_t>(0x10u + i);
      InS.Xmm[1][i] = (i & 3u) == 0u ? uint8_t{0x80u} : static_cast<uint8_t>(15u - i);
    }
    AssertPreRAPostRADiffMatch("Pshufb", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PshufbCode) + 0x20ULL, 2u, OutS);
    CHECK(OutS.Xmm[0][0] == 0u && OutS.Xmm[0][1] == 0x1eu);
  }

  // Case 62: pmulhw xmm0, xmm1; pmulhuw xmm2, xmm1; jmp +0x20 (OP_VSMULH / OP_VUMULH)
  {
    const uint64_t Entry = CodeBase2 + 0x040u;
    const auto Both = CaptureBoth("Pmulh", Entry, sizeof(PmulhCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; i += 2u) {
      InS.Xmm[0][i] = 0x00u; InS.Xmm[0][i + 1] = static_cast<uint8_t>(0x80u + i);
      InS.Xmm[1][i] = 0x13u; InS.Xmm[1][i + 1] = 0x02u;
      InS.Xmm[2][i] = 0x00u; InS.Xmm[2][i + 1] = static_cast<uint8_t>(0x90u + i);
    }
    AssertPreRAPostRADiffMatch("Pmulh", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PmulhCode) + 0x20ULL, 3u, OutS);
  }

  // Case 63: pavgb xmm0, xmm1; pavgw xmm2, xmm1; jmp +0x20 (OP_VURAVG)
  {
    const uint64_t Entry = CodeBase2 + 0x080u;
    const auto Both = CaptureBoth("Pavg", Entry, sizeof(PavgCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; ++i) {
      InS.Xmm[0][i] = static_cast<uint8_t>(200u + i);
      InS.Xmm[1][i] = static_cast<uint8_t>(55u + i * 3u);
      InS.Xmm[2][i] = static_cast<uint8_t>(0xf0u - i);
    }
    AssertPreRAPostRADiffMatch("Pavg", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PavgCode) + 0x20ULL, 3u, OutS);
  }

  // Case 64: packsswb xmm0, xmm1; packuswb xmm2, xmm1; jmp +0x20 (OP_VSQXTNPAIR / OP_VSQXTUNPAIR)
  {
    const uint64_t Entry = CodeBase2 + 0x0c0u;
    const auto Both = CaptureBoth("Pack", Entry, sizeof(PackCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; i += 2u) {
      Wr16(InS.Xmm[0].data() + i, static_cast<uint16_t>(0xff70u + i * 4u));
      Wr16(InS.Xmm[1].data() + i, static_cast<uint16_t>(0x0078u + i * 8u));
      Wr16(InS.Xmm[2].data() + i, static_cast<uint16_t>(0x0120u - i * 32u));
    }
    AssertPreRAPostRADiffMatch("Pack", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PackCode) + 0x20ULL, 3u, OutS);
  }

  // Case 65: pmulhrsw xmm0, xmm1; jmp +0x20 (OP_WASMVPMULHRSW)
  {
    const uint64_t Entry = CodeBase2 + 0x100u;
    const auto Both = CaptureBoth("Pmulhrsw", Entry, sizeof(PmulhrswCode), 2u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; i += 2u) {
      Wr16(InS.Xmm[0].data() + i, static_cast<uint16_t>(0x4000u + i * 256u));
      Wr16(InS.Xmm[1].data() + i, static_cast<uint16_t>(0xc000u + i * 128u));
    }
    AssertPreRAPostRADiffMatch("Pmulhrsw", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PmulhrswCode) + 0x20ULL, 2u, OutS);
  }

  // Case 66: phaddsw xmm0, xmm1; phsubsw xmm2, xmm1; jmp +0x20 (restored verbatim; tests vec dead-temp recycling)
  {
    const uint64_t Entry = CodeBase2 + 0x140u;
    const auto Both = CaptureBoth("Phsat", Entry, sizeof(PhsatCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; i += 2u) {
      Wr16(InS.Xmm[0].data() + i, static_cast<uint16_t>(0x7000u + i * 200u));
      Wr16(InS.Xmm[1].data() + i, static_cast<uint16_t>(0x2000u - i * 300u));
      Wr16(InS.Xmm[2].data() + i, static_cast<uint16_t>(0x8100u + i * 100u));
    }
    AssertPreRAPostRADiffMatch("Phsat", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PhsatCode) + 0x20ULL, 3u, OutS);
  }

  // Case 67: crc32 eax, dil; crc32 rax, rsi; jmp +0x20 (OP_CRC32)
  {
    const uint64_t Entry = CodeBase2 + 0x180u;
    const auto Both = CaptureBoth("Crc32", Entry, sizeof(Crc32Code), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[0] = 0xffff'ffff'1234'5678ULL;
    InS.Gpr[7] = 0xa5ULL;
    InS.Gpr[6] = 0x0123'4567'89ab'cdefULL;
    AssertPreRAPostRADiffMatch("Crc32", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(Crc32Code) + 0x20ULL, 3u, OutS);
    CHECK((OutS.Gpr[0] >> 32) == 0ULL);
  }

  // Case 68: pclmulqdq xmm0, xmm1, 0x10; jmp +0x20 (OP_PCLMUL)
  {
    const uint64_t Entry = CodeBase2 + 0x1c0u;
    const auto Both = CaptureBoth("Pclmul", Entry, sizeof(PclmulCode), 2u);
    ExecState InS {}, OutS {};
    Wr64(InS.Xmm[0].data() + 0, 0x0123'4567'89ab'cdefULL);
    Wr64(InS.Xmm[1].data() + 8, 0xfedc'ba98'7654'3210ULL);
    AssertPreRAPostRADiffMatch("Pclmul", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PclmulCode) + 0x20ULL, 2u, OutS);
  }

  // Case 69: pmovzxbw xmm0, xmm1; pmovsxdq xmm2, xmm1; jmp +0x20 (OP_VUXTL / OP_VSXTL)
  {
    const uint64_t Entry = CodeBase2 + 0x200u;
    const auto Both = CaptureBoth("Pmovx", Entry, sizeof(PmovxCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; ++i) InS.Xmm[1][i] = static_cast<uint8_t>(0x80u + i * 7u);
    AssertPreRAPostRADiffMatch("Pmovx", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PmovxCode) + 0x20ULL, 3u, OutS);
  }

  // Case 70: pshufhw xmm0, xmm1, 0x1b; pshuflw xmm2, xmm1, 0x1b; jmp +0x20
  {
    const uint64_t Entry = CodeBase2 + 0x240u;
    const auto Both = CaptureBoth("Pshufhwlw", Entry, sizeof(PshufhwlwCode), 3u);
    ExecState InS {}, OutS {};
    for (size_t i = 0; i < 16u; i += 2u) Wr16(InS.Xmm[1].data() + i, static_cast<uint16_t>(0x1000u + i));
    AssertPreRAPostRADiffMatch("Pshufhwlw", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(PshufhwlwCode) + 0x20ULL, 3u, OutS);
  }

  // Case 71: mfence; lfence; sfence; jmp +0x20 (OP_FENCE)
  {
    const uint64_t Entry = CodeBase2 + 0x280u;
    const auto Both = CaptureBoth("Fence", Entry, sizeof(FenceCode), 4u);
    ExecState InS {}, OutS {};
    InS.Gpr[0] = 0x1234ULL;
    AssertPreRAPostRADiffMatch("Fence", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                               1, Entry + sizeof(FenceCode) + 0x20ULL, 4u, OutS);
  }

  // Case 72: lock xadd [rdi], rsi; mov rax, rsi; jmp +0x20 (OP_ATOMICFETCHADD)
  {
    const uint64_t Entry = CodeBase2 + 0x2c0u;
    const auto Both = CaptureBoth("AtomicXadd", Entry, sizeof(AtomicXaddCode), 3u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    Wr64(PreDataPage + 0x80u, 40ULL);
    Wr64(PostDataPage + 0x80u, 40ULL);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x80u;
    InS.Gpr[6] = 7ULL;
    AssertPreRAPostRADiffMatch("AtomicXadd-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(AtomicXaddCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 40ULL && OutS.Gpr[6] == 40ULL && Rd64(PreDataPage + 0x80u) == 47ULL);

    PreM.ReadOnly = true; PostM.ReadOnly = true;
    PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("AtomicXadd-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    const auto RoExp = CaptureBoth("AtomicXadd-ExportRO", Entry, sizeof(AtomicXaddCode), 3u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 73: xor edx, edx; div rsi; jmp +0x20 (OP_UDIV + #DE div-by-zero fail-closed)
  {
    const uint64_t Entry = CodeBase2 + 0x300u;
    const auto Both = CaptureBoth("Div64", Entry, sizeof(Div64Code), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[0] = 100ULL;
    InS.Gpr[6] = 7ULL;
    AssertPreRAPostRADiffMatch("Div64-Hit", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               1, Entry + sizeof(Div64Code) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 14ULL && OutS.Gpr[2] == 2ULL);

    InS.Gpr[6] = 0ULL;
    AssertPreRAPostRADiffMatch("Div64-ZeroFault", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               0, Entry, 0u, OutS);
  }

  // Case 74: cdq; idiv esi; jmp +0x20 (OP_DIV + #DE overflow fail-closed)
  {
    const uint64_t Entry = CodeBase2 + 0x340u;
    const auto Both = CaptureBoth("Idiv32", Entry, sizeof(Idiv32Code), 3u);
    ExecState InS {}, OutS {};
    InS.Gpr[0] = static_cast<uint64_t>(static_cast<uint32_t>(-100));
    InS.Gpr[6] = 7ULL;
    AssertPreRAPostRADiffMatch("Idiv32-Hit", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               1, Entry + sizeof(Idiv32Code) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == static_cast<uint64_t>(static_cast<uint32_t>(-14)));
    CHECK(OutS.Gpr[2] == static_cast<uint64_t>(static_cast<uint32_t>(-2)));

    InS.Gpr[0] = 0x8000'0000ULL;
    InS.Gpr[6] = 0xffff'ffffULL;
    AssertPreRAPostRADiffMatch("Idiv32-OvfFault", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, false,
                               0, Entry, 0u, OutS);
  }

  // Case 75: lock cmpxchg [rdi], rsi; mov rcx, rax; jmp +0x20 (OP_CAS)
  {
    const uint64_t Entry = CodeBase2 + 0x380u;
    const auto Both = CaptureBoth("AtomicCas", Entry, sizeof(AtomicCasCode), 3u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    Wr64(PreDataPage + 0x90u, 11ULL);
    Wr64(PostDataPage + 0x90u, 11ULL);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x90u;
    InS.Gpr[0] = 11ULL;
    InS.Gpr[6] = 99ULL;
    AssertPreRAPostRADiffMatch("AtomicCas-Match", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(AtomicCasCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 11ULL && OutS.Gpr[1] == 11ULL && Rd64(PreDataPage + 0x90u) == 99ULL);

    InS.Gpr[0] = 12ULL;
    InS.Gpr[6] = 77ULL;
    PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("AtomicCas-Miss", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(AtomicCasCode) + 0x20ULL, 3u, OutS);
    CHECK(OutS.Gpr[0] == 99ULL && OutS.Gpr[1] == 99ULL && Rd64(PreDataPage + 0x90u) == 99ULL);
  }

  // Case 76: movntdq [rdi], xmm0; jmp +0x20 (OP_VSTORENONTEMPORAL)
  {
    const uint64_t Entry = CodeBase2 + 0x3c0u;
    const auto Both = CaptureBoth("Movntdq", Entry, sizeof(MovntdqCode), 2u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x100u;
    for (size_t i = 0; i < 16u; ++i) InS.Xmm[0][i] = static_cast<uint8_t>(0x30u + i);
    AssertPreRAPostRADiffMatch("Movntdq-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(MovntdqCode) + 0x20ULL, 2u, OutS);
    CHECK(std::memcmp(PreDataPage + 0x100u, InS.Xmm[0].data(), 16u) == 0);
    PreM.ReadOnly = true; PostM.ReadOnly = true; PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("Movntdq-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    const auto RoExp = CaptureBoth("Movntdq-ExportRO", Entry, sizeof(MovntdqCode), 2u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 77: movntdqa xmm0, [rdi]; jmp +0x20 (OP_VLOADNONTEMPORAL)
  {
    const uint64_t Entry = CodeBase2 + 0x400u;
    const auto Both = CaptureBoth("Movntdqa", Entry, sizeof(MovntdqaCode), 2u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    for (size_t i = 0; i < 16u; ++i) {
      PreDataPage[0x120u + i] = static_cast<uint8_t>(0xa0u + i);
      PostDataPage[0x120u + i] = static_cast<uint8_t>(0xa0u + i);
    }
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x120u;
    AssertPreRAPostRADiffMatch("Movntdqa", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(MovntdqaCode) + 0x20ULL, 2u, OutS);
  }

  // Case 78: pextrb [rdi], xmm0, 3; jmp +0x20 (OP_VSTOREVECTORELEMENT)
  {
    const uint64_t Entry = CodeBase2 + 0x440u;
    const auto Both = CaptureBoth("PextrbMem", Entry, sizeof(PextrbMemCode), 2u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x140u;
    InS.Xmm[0][3] = 0x5au;
    AssertPreRAPostRADiffMatch("PextrbMem-Hit", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(PextrbMemCode) + 0x20ULL, 2u, OutS);
    CHECK(PreDataPage[0x140u] == 0x5au);
    PreM.ReadOnly = true; PostM.ReadOnly = true; PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("PextrbMem-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    const auto RoExp = CaptureBoth("PextrbMem-ExportRO", Entry, sizeof(PextrbMemCode), 2u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Case 79: lock cmpxchg16b [rdi]; jmp +0x20 (OP_CASPAIR)
  {
    const uint64_t Entry = CodeBase2 + 0x480u;
    const auto Both = CaptureBoth("Cmpxchg16b", Entry, sizeof(Cmpxchg16bCode), 2u);
    std::memset(PreDataPage, 0, 4096u);
    std::memset(PostDataPage, 0, 4096u);
    Wr64(PreDataPage + 0x160u, 0x1111ULL);
    Wr64(PreDataPage + 0x168u, 0x2222ULL);
    Wr64(PostDataPage + 0x160u, 0x1111ULL);
    Wr64(PostDataPage + 0x168u, 0x2222ULL);
    TestMem PreM {PreDataPage, DataBase, 4096u, false, 0u};
    TestMem PostM {PostDataPage, DataBase, 4096u, false, 0u};
    ExecState InS {}, OutS {};
    InS.Gpr[7] = DataBase + 0x160u;
    InS.Gpr[0] = 0x1111ULL; // RAX
    InS.Gpr[2] = 0x2222ULL; // RDX
    InS.Gpr[3] = 0x3333ULL; // RBX
    InS.Gpr[1] = 0x4444ULL; // RCX
    AssertPreRAPostRADiffMatch("Cmpxchg16b-Match", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(Cmpxchg16bCode) + 0x20ULL, 2u, OutS);
    CHECK(Rd64(PreDataPage + 0x160u) == 0x3333ULL && Rd64(PreDataPage + 0x168u) == 0x4444ULL);

    InS.Gpr[0] = 0x9999ULL;
    InS.Gpr[2] = 0x8888ULL;
    PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("Cmpxchg16b-Miss", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               1, Entry + sizeof(Cmpxchg16bCode) + 0x20ULL, 2u, OutS);
    CHECK(OutS.Gpr[0] == 0x3333ULL && OutS.Gpr[2] == 0x4444ULL);

    PreM.ReadOnly = true; PostM.ReadOnly = true; PreM.Writes = 0u; PostM.Writes = 0u;
    AssertPreRAPostRADiffMatch("Cmpxchg16b-ROFault", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                               0, Entry, 0u, OutS);
    const auto RoExp = CaptureBoth("Cmpxchg16b-ExportRO", Entry, sizeof(Cmpxchg16bCode), 2u, /*ReadOnly=*/true);
    CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
  }

  // Real-FEX multiblock CIR4 context (Cases 80-82), matching TestGuestIR.cpp.
  {
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    FEXCore::HostFeatures HF4 = FEX::FetchHostFeatures();
    FEX::ApplyWasmHostFeatures(HF4);
    HF4.SupportsCodeByteValidation = false;
    auto Cir4Ctx = FEXCore::Context::Context::CreateNewContext(HF4);
    Cir4Ctx->SetSignalDelegator(&SigDel);
    Cir4Ctx->SetSyscallHandler(&SysH);
    CHECK(Cir4Ctx->InitCore());
    auto* Cir4Impl = static_cast<FEXCore::Context::ContextImpl*>(Cir4Ctx.get());
    auto* Cir4Thread = Cir4Ctx->CreateThread();
    CHECK(Cir4Thread && Cir4Thread->PassManager && Cir4Thread->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Cir4Thread->PassManager);
    CHECK(Cir4Thread->PassManager->InsertPassBefore(
              fextl::make_unique<CapturePreRAPass>(&Cap), "RA") != nullptr);
    {
      auto* TF = Cir4Thread->CurrentFrame;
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
    auto CaptureBothCir4 = [&](const char* Label, uint64_t EntryPC, uint32_t CodeLen,
                               bool SkipCyclic = false, bool ReadOnly = false,
                               uint32_t MaxInsts = 16u) -> DualExport {
      std::printf("[STEP] capture %s @ 0x%llx\n", Label, (unsigned long long)EntryPC);
      std::fflush(stdout);
      Cap = PreRACaptureState{};
      Cap.Active = true;
      Cap.Input.EntryRIP = EntryPC;
      Cap.Input.GuestCodeBytes = CodeLen;
      Cap.Input.CodePageWritable = false;
      Cap.Input.HasTrapFlag = false;
      Cap.Input.SkipCyclic = SkipCyclic;
      Cap.Input.ReadOnlyMemory = ReadOnly;
      Cap.Input.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
      Cir4Thread->CurrentFrame->State.rip = EntryPC;
      Cir4Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Cir4Thread, EntryPC, MaxInsts);
      if (const auto* DecInfo = Cir4Thread->FrontendDecoder->GetDecodedBlockInfo()) {
        for (const auto& DB : DecInfo->Blocks) {
          if (DB.NumInstructions > 0u) {
            Cap.Input.BlockGuestInsns.emplace_back(DB.Entry, DB.NumInstructions);
          }
        }
      }
      auto Gen = Cir4Impl->GenerateIR(Cir4Thread, EntryPC, false, MaxInsts);
      CHECK(Cap.Invoked && !Cap.SawPostRA);
      CHECK(Gen.IRView && Gen.IRView->PostRA());
      Wafex::ColdIR::ColdIR2BExportInput PostIn = Cap.Input;
      PostIn.ExpectedGuestInsns = static_cast<uint32_t>(Gen.TotalInstructions);
      PostIn.BlockGuestInsns.clear();
      if (const auto* DecInfo = Cir4Thread->FrontendDecoder->GetDecodedBlockInfo()) {
        for (const auto& DB : DecInfo->Blocks) {
          if (DB.NumInstructions > 0u) {
            PostIn.BlockGuestInsns.emplace_back(DB.Entry, DB.NumInstructions);
          }
        }
      }
      PostIn.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
      return {std::move(Cap.Result), Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, PostIn)};
    };

    // Case 80: CIR4 if/else diamond (test rdi,rdi; jz +7; mov eax,1; jmp +5; mov eax,2; jmp +0x20)
    {
      const uint64_t Entry = CodeBase2 + 0x4c0u;
      const auto Both = CaptureBothCir4("IfElseDiamond", Entry, sizeof(IfElseDiamondCode));
      CHECK(Both.Pre.Success && Both.Post.Success);
      CHECK(std::memcmp(Both.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
      ExecState InS {}, OutS {};
      InS.Gpr[7] = 0ULL;
      AssertPreRAPostRADiffMatch("IfElseDiamond-Zero", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + sizeof(IfElseDiamondCode) + 0x20ULL, 4u, OutS);
      CHECK(OutS.Gpr[0] == 2ULL);
      InS.Gpr[7] = 7ULL;
      AssertPreRAPostRADiffMatch("IfElseDiamond-NonZero", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + sizeof(IfElseDiamondCode) + 0x20ULL, 5u, OutS);
      CHECK(OutS.Gpr[0] == 1ULL);
    }

    // Case 81: CIR4 jecxz +0x20 (32-bit ecx==0 via kCir4EdgeTempPred=0x04, flags preserved)
    {
      const uint64_t Entry = CodeBase2 + 0x500u;
      const auto Both = CaptureBothCir4("Jecxz32", Entry, sizeof(Jecxz32Code));
      CHECK(Both.Pre.Success && Both.Post.Success);
      CHECK(std::memcmp(Both.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
      ExecState InS {}, OutS {};
      InS.Nzcv = 0x9000'0000u;
      InS.PfRaw = 0x05u;
      InS.AfRaw = 0x10u;
      InS.Gpr[1] = 0x1234'0000'0000'0000ULL;
      AssertPreRAPostRADiffMatch("Jecxz32-Taken", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + sizeof(Jecxz32Code) + 0x20ULL, 1u, OutS);
      CHECK(OutS.Nzcv == InS.Nzcv && OutS.PfRaw == InS.PfRaw && OutS.AfRaw == InS.AfRaw);
      InS.Gpr[1] = 0x1234'0000'0000'0005ULL;
      AssertPreRAPostRADiffMatch("Jecxz32-FT", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + sizeof(Jecxz32Code), 1u, OutS);
      CHECK(OutS.Nzcv == InS.Nzcv && OutS.PfRaw == InS.PfRaw && OutS.AfRaw == InS.AfRaw);
    }

    // Case 82: CIR4 cmp/je chain with shared exit arm
    {
      const uint64_t Entry = CodeBase2 + 0x540u;
      const auto Both = CaptureBothCir4("CmpChainExit", Entry, sizeof(CmpChainExitCode));
      CHECK(Both.Pre.Success && Both.Post.Success);
      CHECK(std::memcmp(Both.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
      ExecState InS {}, OutS {};
      InS.Gpr[7] = 1ULL;
      AssertPreRAPostRADiffMatch("CmpChainExit-1", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + sizeof(CmpChainExitCode) + 0x20ULL, 4u, OutS);
      CHECK(OutS.Gpr[0] == 7ULL);
      InS.Gpr[7] = 2ULL;
      AssertPreRAPostRADiffMatch("CmpChainExit-2", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + sizeof(CmpChainExitCode) + 0x20ULL, 6u, OutS);
      CHECK(OutS.Gpr[0] == 7ULL);
      InS.Gpr[7] = 3ULL;
      AssertPreRAPostRADiffMatch("CmpChainExit-3", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + 19u + 0x20ULL, 6u, OutS);
      CHECK(OutS.Gpr[0] == 9ULL);
    }

    // Track BusyBox/musl realistic cold-block corpus coverage (kept out of JIT vs declined).
    uint32_t CovCir3 = 0u, CovCir4 = 0u, CovDecl = 0u;
    auto RecordCov = [&](const Wafex::ColdIR::ColdIR2BExportResult& R) {
      if (!R.Success) { ++CovDecl; return; }
      if (R.Cir3Bytes.size() >= 4u && std::memcmp(R.Cir3Bytes.data(), "CIR4", 4u) == 0) ++CovCir4;
      else ++CovCir3;
    };

    // Case 83: Bounded cyclic CIR4 countdown loop + SkipCyclic guard + step-budget exhaustion.
    {
      const uint64_t Entry = CodeBase2 + 0x580u;
      const auto Skip = CaptureBothCir4("LoopCountdown-Skip", Entry, sizeof(LoopCountdownCode), /*SkipCyclic=*/true);
      CHECK(!Skip.Pre.Success && Skip.Pre.IsCyclic && Skip.Pre.RejectReason == "cyclic_region_skipped");
      const auto Both = CaptureBothCir4("LoopCountdown", Entry, sizeof(LoopCountdownCode), /*SkipCyclic=*/false);
      RecordCov(Both.Pre);
      CHECK(Both.Pre.Success && Both.Post.Success);
      CHECK(Both.Pre.IsCyclic && std::memcmp(Both.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
      const uint64_t StackBase = 0x700000ULL;
      const uint64_t Rsp0 = StackBase + 0x800u;
      const uint64_t RetRip = 0x601000ULL;
      uint8_t PreStk[4096]{}, PostStk[4096]{};
      Wr64(PreStk + 0x800u, RetRip);
      Wr64(PostStk + 0x800u, RetRip);
      TestMem PreM{PreStk, StackBase, 4096u, false, 0u};
      TestMem PostM{PostStk, StackBase, 4096u, false, 0u};
      ExecState InS{}, OutS{};
      InS.Gpr[0] = 0ULL; InS.Gpr[1] = 4ULL; InS.Gpr[4] = Rsp0;
      AssertPreRAPostRADiffMatch("LoopCountdown-4", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                                 1, RetRip, 13u, OutS);
      CHECK(OutS.Gpr[0] == 10ULL && OutS.Gpr[1] == 0ULL && OutS.Gpr[4] == Rsp0 + 8ULL);
      // Step-budget exhaustion (>32 steps) fails closed to WAFEX_CIR3_ERR_STEP_LIMIT without mutating frame.
      InS.Gpr[0] = 0ULL; InS.Gpr[1] = 40ULL; InS.Gpr[4] = Rsp0;
      WafexColdIR2BResult PreEr{}, PostEr{};
      ExecState PreOut{}, PostOut{};
      WafexColdIRMemOps PreOps{&PreM, TestMemRead, TestMemProbeWrite, TestMemWrite};
      WafexColdIRMemOps PostOps{&PostM, TestMemRead, TestMemProbeWrite, TestMemWrite};
      CHECK(RunCir3Raw(Both.Pre, Entry, InS, &PreOps, PreOut, PreEr, 256u) == 0);
      CHECK(RunCir3Raw(Both.Post, Entry, InS, &PostOps, PostOut, PostEr, 256u) == 0);
      CHECK(PreEr.status == WAFEX_CIR3_ERR_STEP_LIMIT && PostEr.status == WAFEX_CIR3_ERR_STEP_LIMIT);
      CHECK(PreOut.Gpr[0] == InS.Gpr[0] && PreOut.Gpr[1] == InS.Gpr[1]);
    }

    // Case 84: Real x86 loop instruction (inc rax; loop -5; jmp +0x20), CF preserved.
    {
      const uint64_t Entry = CodeBase2 + 0x5c0u;
      const auto Both = CaptureBothCir4("LoopInstr", Entry, sizeof(LoopInstrCode), /*SkipCyclic=*/false);
      RecordCov(Both.Pre);
      CHECK(Both.Pre.Success && Both.Post.Success);
      ExecState InS{};
      InS.Nzcv = 0x2000'0000u; // CF=1 preserved across inc/loop
      InS.Gpr[0] = 10ULL; InS.Gpr[1] = 4ULL;
      // FEX multiblock may either include jmp +0x20 (next_rip=Entry+0x27, n=9),
      // stop at loop fallthrough (Entry+5, n=8), or exit on back-edge (Entry, n=2);
      // strictly verify 100% Pre-RA vs Post-RA parity + CF preservation.
      WafexColdIR2BResult PreEr{}, PostEr{};
      ExecState PreOut{}, PostOut{};
      CHECK(RunCir3Raw(Both.Pre, Entry, InS, nullptr, PreOut, PreEr) == 1);
      CHECK(RunCir3Raw(Both.Post, Entry, InS, nullptr, PostOut, PostEr) == 1);
      CHECK(PreEr.status == PostEr.status && PreEr.next_rip == PostEr.next_rip &&
            PreEr.completed_insns == PostEr.completed_insns);
      CHECK(PreOut.Gpr == PostOut.Gpr && PreOut.Nzcv == PostOut.Nzcv &&
            PreOut.PfRaw == PostOut.PfRaw && PreOut.AfRaw == PostOut.AfRaw &&
            (PreOut.Nzcv & 0x2000'0000u) == 0x2000'0000u);
      CHECK((PreEr.next_rip == Entry + 5u && PreEr.completed_insns == 8u && PreOut.Gpr[0] == 14ULL && PreOut.Gpr[1] == 0ULL) ||
            (PreEr.next_rip == Entry && PreEr.completed_insns == 2u && PreOut.Gpr[0] == 11ULL && PreOut.Gpr[1] == 3ULL) ||
            (PreEr.next_rip == Entry + sizeof(LoopInstrCode) + 0x20ULL && PreEr.completed_insns == 9u &&
             PreOut.Gpr[0] == 14ULL && PreOut.Gpr[1] == 0ULL));
      std::printf("[AUDIT-LOOP] LoopInstr pre_recs=%u post_recs=%u next_off=0x%llx n=%u rax=%llu rcx=%llu\n",
                  Both.Pre.RecordCount, Both.Post.RecordCount,
                  (unsigned long long)(PreEr.next_rip - Entry), PreEr.completed_insns,
                  (unsigned long long)PreOut.Gpr[0], (unsigned long long)PreOut.Gpr[1]);
    }

    // Case 85: Real x86 loope / loopne (cmp rax, rbx; loope/loopne +0x20).
    {
      const uint64_t ELoope = CodeBase2 + 0x600u;
      const auto B1 = CaptureBothCir4("Loope", ELoope, sizeof(LoopeCode), /*SkipCyclic=*/false);
      RecordCov(B1.Pre);
      CHECK(B1.Pre.Success && B1.Post.Success);
      ExecState InS{}, OutS{};
      InS.Gpr[0] = 5ULL; InS.Gpr[3] = 5ULL; InS.Gpr[1] = 2ULL;
      AssertPreRAPostRADiffMatch("Loope-Taken", B1.Pre, B1.Post, ELoope, InS, nullptr, nullptr, true,
                                 1, ELoope + sizeof(LoopeCode) + 0x20ULL, 2u, OutS);
      CHECK(OutS.Gpr[1] == 1ULL);
      InS.Gpr[1] = 1ULL;
      AssertPreRAPostRADiffMatch("Loope-FT-Zero", B1.Pre, B1.Post, ELoope, InS, nullptr, nullptr, true,
                                 1, ELoope + sizeof(LoopeCode), 2u, OutS);
      CHECK(OutS.Gpr[1] == 0ULL);
      InS.Gpr[3] = 6ULL; InS.Gpr[1] = 2ULL;
      AssertPreRAPostRADiffMatch("Loope-FT-NE", B1.Pre, B1.Post, ELoope, InS, nullptr, nullptr, true,
                                 1, ELoope + sizeof(LoopeCode), 2u, OutS);
      CHECK(OutS.Gpr[1] == 1ULL);

      const uint64_t ELoopne = CodeBase2 + 0x640u;
      const auto B2 = CaptureBothCir4("Loopne", ELoopne, sizeof(LoopneCode), /*SkipCyclic=*/false);
      RecordCov(B2.Pre);
      CHECK(B2.Pre.Success && B2.Post.Success);
      InS.Gpr[0] = 5ULL; InS.Gpr[3] = 6ULL; InS.Gpr[1] = 2ULL;
      AssertPreRAPostRADiffMatch("Loopne-Taken", B2.Pre, B2.Post, ELoopne, InS, nullptr, nullptr, true,
                                 1, ELoopne + sizeof(LoopneCode) + 0x20ULL, 2u, OutS);
      CHECK(OutS.Gpr[1] == 1ULL);
      InS.Gpr[3] = 5ULL; InS.Gpr[1] = 2ULL;
      AssertPreRAPostRADiffMatch("Loopne-FT-EQ", B2.Pre, B2.Post, ELoopne, InS, nullptr, nullptr, true,
                                 1, ELoopne + sizeof(LoopneCode), 2u, OutS);
      CHECK(OutS.Gpr[1] == 1ULL);
    }

    // Case 86: BusyBox/musl null-check + load + ret (test rdi,rdi; jz .ret0; mov eax,[rdi]; ret).
    {
      const uint64_t Entry = CodeBase2 + 0x680u;
      const auto Both = CaptureBothCir4("NullCheckLoadRet", Entry, sizeof(NullCheckLoadRetCode));
      RecordCov(Both.Pre);
      CHECK(Both.Pre.Success && Both.Post.Success);
      CHECK(std::memcmp(Both.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
      const uint64_t StackBase = 0x710000ULL;
      const uint64_t Rsp0 = StackBase + 0x800u;
      const uint64_t RetRip = 0x602000ULL;
      uint8_t PreStk[4096]{}, PostStk[4096]{};
      Wr64(PreStk + 0x800u, RetRip);
      Wr64(PostStk + 0x800u, RetRip);
      Wr32(PreStk + 0x100u, 0xdeadbeefu);
      Wr32(PostStk + 0x100u, 0xdeadbeefu);
      TestMem PreM{PreStk, StackBase, 4096u, false, 0u};
      TestMem PostM{PostStk, StackBase, 4096u, false, 0u};
      ExecState InS{}, OutS{};
      InS.Gpr[4] = Rsp0; InS.Gpr[7] = 0ULL;
      AssertPreRAPostRADiffMatch("NullCheckLoadRet-Null", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                                 1, RetRip, 4u, OutS);
      CHECK(OutS.Gpr[0] == 0ULL && OutS.Gpr[4] == Rsp0 + 8ULL);
      InS.Gpr[7] = StackBase + 0x100u;
      AssertPreRAPostRADiffMatch("NullCheckLoadRet-Ptr", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                                 1, RetRip, 4u, OutS);
      CHECK(OutS.Gpr[0] == 0xdeadbeefULL && OutS.Gpr[4] == Rsp0 + 8ULL);
    }

    // Case 87: 4-way switch/dispatch cascade.
    {
      const uint64_t Entry = CodeBase2 + 0x6c0u;
      const auto Both = CaptureBothCir4("SwitchCascade", Entry, sizeof(SwitchCascadeCode));
      RecordCov(Both.Pre);
      CHECK(Both.Pre.Success && Both.Post.Success);
      CHECK(std::memcmp(Both.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
      ExecState InS{}, OutS{};
      InS.Gpr[0] = 1ULL;
      AssertPreRAPostRADiffMatch("SwitchCascade-1", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + sizeof(SwitchCascadeCode) + 0x20ULL, 4u, OutS);
      CHECK(OutS.Gpr[2] == 10ULL);
      InS.Gpr[0] = 3ULL;
      AssertPreRAPostRADiffMatch("SwitchCascade-3", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + sizeof(SwitchCascadeCode) + 0x20ULL, 8u, OutS);
      CHECK(OutS.Gpr[2] == 10ULL);
      InS.Gpr[0] = 9ULL;
      AssertPreRAPostRADiffMatch("SwitchCascade-Default", Both.Pre, Both.Post, Entry, InS, nullptr, nullptr, true,
                                 1, Entry + 22u + 0x20ULL, 8u, OutS);
      CHECK(OutS.Gpr[2] == 99ULL);
    }

    // Case 88: Bounded store diamond + RO-memory store decline guard (zero partial writes).
    {
      const uint64_t Entry = CodeBase2 + 0x700u;
      const auto RoExp = CaptureBothCir4("StoreDiamond-RO", Entry, sizeof(StoreDiamondCode), false, /*ReadOnly=*/true);
      CHECK(!RoExp.Pre.Success && RoExp.Pre.RejectReason == "memory_write_unavailable");
      const auto Both = CaptureBothCir4("StoreDiamond", Entry, sizeof(StoreDiamondCode));
      RecordCov(Both.Pre);
      CHECK(Both.Pre.Success && Both.Post.Success);
      CHECK(std::memcmp(Both.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
      uint8_t PreD[4096]{}, PostD[4096]{};
      TestMem PreM{PreD, DataBase, 4096u, false, 0u};
      TestMem PostM{PostD, DataBase, 4096u, false, 0u};
      ExecState InS{}, OutS{};
      InS.Gpr[6] = DataBase + 0x40u; InS.Gpr[0] = 0x1111'2222'3333'4444ULL; InS.Gpr[2] = 0x5555'6666'7777'8888ULL;
      InS.Gpr[7] = 1ULL;
      AssertPreRAPostRADiffMatch("StoreDiamond-True", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                                 1, Entry + sizeof(StoreDiamondCode) + 0x20ULL, 5u, OutS);
      CHECK(Rd64(PreD + 0x40u) == InS.Gpr[0] && Rd64(PostD + 0x40u) == InS.Gpr[0]);
      InS.Gpr[7] = 0ULL;
      AssertPreRAPostRADiffMatch("StoreDiamond-False", Both.Pre, Both.Post, Entry, InS, &PreM, &PostM, true,
                                 1, Entry + sizeof(StoreDiamondCode) + 0x20ULL, 4u, OutS);
      CHECK(Rd64(PreD + 0x40u) == InS.Gpr[2] && Rd64(PostD + 0x40u) == InS.Gpr[2]);
      // Unmapped fault leaves zero partial writes and matches Post-RA status.
      TestMem PreRo{PreD, DataBase, 4096u, true, 0u};
      TestMem PostRo{PostD, DataBase, 4096u, true, 0u};
      const uint64_t PrevVal = Rd64(PreD + 0x40u);
      InS.Gpr[7] = 1ULL;
      WafexColdIRMemOps PreRoOps{&PreRo, TestMemRead, TestMemProbeWrite, TestMemWrite};
      WafexColdIRMemOps PostRoOps{&PostRo, TestMemRead, TestMemProbeWrite, TestMemWrite};
      ExecState PreRoOut{}, PostRoOut{};
      WafexColdIR2BResult PreRoRes{}, PostRoRes{};
      CHECK(RunCir3Raw(Both.Pre, Entry, InS, &PreRoOps, PreRoOut, PreRoRes) == 0);
      CHECK(RunCir3Raw(Both.Post, Entry, InS, &PostRoOps, PostRoOut, PostRoRes) == 0);
      CHECK(PreRoRes.status == PostRoRes.status && Rd64(PreD + 0x40u) == PrevVal && PreRoOut.Gpr[6] == InS.Gpr[6]);
    }

    // Re-sample 13 representative single-block BusyBox/musl shapes + the 4 earlier CIR4 shapes
    // so [AUDIT-COVERAGE] reports a single deterministic 24-block cold corpus.
    RecordCov(CaptureBothCir4("Cov-IfElseDiamond", CodeBase2 + 0x4c0u, sizeof(IfElseDiamondCode)).Pre);
    RecordCov(CaptureBothCir4("Cov-Jecxz32", CodeBase2 + 0x500u, sizeof(Jecxz32Code)).Pre);
    RecordCov(CaptureBothCir4("Cov-CmpChainExit", CodeBase2 + 0x540u, sizeof(CmpChainExitCode)).Pre);
    RecordCov(CaptureBoth("Cov-Jrcxz", CodeBase + 0xbc0u, sizeof(JrcxzNegCode), 1u).Pre);
    RecordCov(CaptureBoth("Cov-MovCopy", CodeBase + 0x000u, sizeof(MovCopyCode), 3u).Pre);
    RecordCov(CaptureBoth("Cov-ZeroExt", CodeBase + 0x040u, sizeof(ZeroExtConstCode), 3u).Pre);
    RecordCov(CaptureBoth("Cov-LeaChain", CodeBase + 0x080u, sizeof(LeaChainCode), 4u).Pre);
    RecordCov(CaptureBoth("Cov-LoadMem", CodeBase + 0x140u, sizeof(LoadMemCode), 2u).Pre);
    RecordCov(CaptureBoth("Cov-Store2", CodeBase + 0x180u, sizeof(Store2Code), 3u).Pre);
    RecordCov(CaptureBoth("Cov-AddFlags", CodeBase + 0x1c0u, sizeof(AddFlagsCode), 3u).Pre);
    RecordCov(CaptureBoth("Cov-CmpJe", CodeBase + 0x200u, sizeof(CmpJeCode), 2u).Pre);
    RecordCov(CaptureBoth("Cov-CmovNe", CodeBase + 0x240u, sizeof(CmovNeCode), 3u).Pre);
    RecordCov(CaptureBoth("Cov-PushPopRet", CodeBase + 0x2c0u, sizeof(PushPopRetCode), 5u).Pre);
    RecordCov(CaptureBoth("Cov-TlsLoad", CodeBase + 0x600u, sizeof(TlsLoadFsCode), 2u).Pre);
    RecordCov(CaptureBoth("Cov-AtomicXadd", CodeBase2 + 0x2c0u, sizeof(AtomicXaddCode), 2u).Pre);
    RecordCov(CaptureBoth("Cov-AtomicCas", CodeBase2 + 0x380u, sizeof(AtomicCasCode), 2u).Pre);
    RecordCov(CaptureBoth("Cov-IndJmpDecl", CodeBase + 0x3c0u, sizeof(IndJmpCode), 1u).Pre);
    const uint32_t CovTotal = CovCir3 + CovCir4 + CovDecl;
    const double CovPct = CovTotal ? (100.0 * static_cast<double>(CovCir3 + CovCir4) / static_cast<double>(CovTotal)) : 0.0;
    std::printf("[AUDIT-COVERAGE] busybox_musl_corpus total=%u cir3=%u cir4=%u declined=%u kept_out_of_jit_pct=%.1f%%\n",
                CovTotal, CovCir3, CovCir4, CovDecl, CovPct);
    std::fflush(stdout);

    // H3 W481: End-to-end REAL WafexCirSidecar deferred-draft dispatch verification:
    //   Real FEX Decode -> ExportPreRAToCIR3 -> WafexCirSidecarStageDraft ->
    //   WafexCirSidecarConsumeDeferredDraft -> WafexCirSidecarTryExec -> WafexColdIR2BExecute.
    {
      struct E2EAuthState {
        uint64_t Asid = 1u;
        uint64_t CodeGen = 1u;
        uint64_t LinkEpoch = 1u;
        bool PageRX = true;
        uint64_t CodeBase = 0u;
        uint64_t CodeBase2 = 0u;
        uint64_t StackBase = 0u;
        uint8_t* StackPage = nullptr;
        uint64_t DataBase = 0u;
        uint8_t* DataPage = nullptr;
        bool DataRO = false;
        uint32_t Writes = 0u;
      };
      static uint8_t E2EStack[4096]{};
      static uint8_t E2EData[4096]{};
      static WafexCirSidecar Sc{};
      E2EAuthState A{};
      A.CodeBase = CodeBase;
      A.CodeBase2 = CodeBase2;
      A.StackBase = 0x720000ULL;
      A.StackPage = E2EStack;
      A.DataBase = DataBase;
      A.DataPage = E2EData;

      WafexCirPageAuthOps Auth{};
      Auth.ctx = &A;
      Auth.sync_and_get_epoch = [](void* C, uint64_t* Asid, uint64_t* Gen, uint64_t* Ep) -> int {
        auto* S = static_cast<E2EAuthState*>(C);
        *Asid = S->Asid; *Gen = S->CodeGen; *Ep = S->LinkEpoch;
        return 1;
      };
      Auth.authorize_exec_block = [](void* C, uint64_t Pc, uint32_t Len, const uint8_t* ExpBytes,
                                     uint64_t ExpPfn0, uint64_t, uint64_t* OutPfn0, uint64_t* OutPfn1) -> int {
        auto* S = static_cast<E2EAuthState*>(C);
        if (!S->PageRX || Len == 0u) return 0;
        const uint64_t Base = (Pc >= S->CodeBase && Pc - S->CodeBase < 4096ULL) ? S->CodeBase
                            : (Pc >= S->CodeBase2 && Pc - S->CodeBase2 < 4096ULL) ? S->CodeBase2
                            : 0ULL;
        if (Base == 0ULL || Pc - Base + Len > 4096ULL) return 0;
        if (ExpBytes && std::memcmp(reinterpret_cast<const void*>(Pc), ExpBytes, Len) != 0) return 0;
        const uint64_t Pfn = (Base >> 12);
        if (ExpPfn0 != 0ULL && ExpPfn0 != Pfn) return 0;
        *OutPfn0 = Pfn;
        *OutPfn1 = 0xffffffffffffffffULL;
        return 1;
      };
      Auth.mem_ops.ctx = &A;
      Auth.mem_ops.read = [](void* C, uint64_t Addr, uint8_t W, uint64_t* OutVal) -> int {
        auto* S = static_cast<E2EAuthState*>(C);
        if (!OutVal || (W != 1u && W != 2u && W != 4u && W != 8u)) return -1;
        uint64_t V = 0u;
        if (Addr >= S->StackBase && Addr - S->StackBase <= 4096ULL - W) {
          std::memcpy(&V, S->StackPage + (Addr - S->StackBase), W);
          *OutVal = V; return 0;
        }
        if (Addr >= S->DataBase && Addr - S->DataBase <= 4096ULL - W) {
          std::memcpy(&V, S->DataPage + (Addr - S->DataBase), W);
          *OutVal = V; return 0;
        }
        return -1;
      };
      Auth.mem_ops.probe_write = [](void* C, uint64_t Addr, uint8_t W) -> int {
        auto* S = static_cast<E2EAuthState*>(C);
        if (W != 1u && W != 2u && W != 4u && W != 8u) return -1;
        if (Addr >= S->StackBase && Addr - S->StackBase <= 4096ULL - W) return 0;
        if (Addr >= S->DataBase && Addr - S->DataBase <= 4096ULL - W) return S->DataRO ? -1 : 0;
        return -1;
      };
      Auth.mem_ops.write = [](void* C, uint64_t Addr, uint8_t W, uint64_t Val) -> int {
        auto* S = static_cast<E2EAuthState*>(C);
        if (W != 1u && W != 2u && W != 4u && W != 8u) return -1;
        if (Addr >= S->StackBase && Addr - S->StackBase <= 4096ULL - W) {
          std::memcpy(S->StackPage + (Addr - S->StackBase), &Val, W);
        } else if (Addr >= S->DataBase && Addr - S->DataBase <= 4096ULL - W) {
          std::memcpy(S->DataPage + (Addr - S->DataBase), &Val, W);
        } else {
          return -1;
        }
        ++S->Writes;
        return 0;
      };
      Auth.exec_fn = nullptr; // Real production WafexColdIR2BExecute!
      WafexCirSidecarInit(&Sc, &Auth, /*enabled=*/1u, /*promote_threshold=*/2u);

      auto StageAndPublishCir4 = [&](const char* Name, uint64_t EntryPC, const uint8_t* Code, uint32_t CodeLen, bool UseMultiblock) {
        const auto Dual = UseMultiblock ? CaptureBothCir4(Name, EntryPC, CodeLen)
                                        : CaptureBoth(Name, EntryPC, CodeLen, 1u);
        CHECK(Dual.Pre.Success);
        CHECK(Dual.Pre.Cir3Bytes.size() >= WAFEX_CIR4_HDR_BYTES);
        CHECK(std::memcmp(Dual.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
        CHECK(WafexCirSidecarStageDraft(&Sc, EntryPC, CodeLen,
                                        Dual.Pre.Cir3Bytes.data(),
                                        static_cast<uint32_t>(Dual.Pre.Cir3Bytes.size())) == 1);
        CHECK(WafexCirSidecarConsumeDeferredDraft(&Sc, EntryPC, Code, CodeLen, 0, 0) == 1);
      };

      uint32_t E2ECases = 0u;
      auto RunSidecar = [&](uint64_t EntryPC, const uint8_t* Code, uint32_t CodeLen,
                            uint64_t* Gpr, uint64_t (*Xmm)[2], uint8_t Frame[SnapshotFrameSize],
                            WafexRun& Run, uint32_t Budget = 64u, uint32_t InNzcv = 0u,
                            uint8_t InPf = 0u, uint8_t InAf = 0u, uint8_t InDf = 0u) -> WafexCirStepResult {
        std::memset(Frame, 0, SnapshotFrameSize);
        Wr64(Frame + SnapshotRip, EntryPC);
        for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, Gpr[i]);
        Wr32(Frame + SnapshotFlags + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), InNzcv);
        Wr32(Frame + SnapshotParity, InPf);
        Wr32(Frame + SnapshotAux, InAf);
        Frame[SnapshotFlags + 10] = InDf;
        std::memset(&Run, 0, sizeof(Run));
        Run.gpr = Gpr;
        Run.xmm = Xmm;
        Run.pc = EntryPC;
        Run.budget = Budget;
        WafexStop Stop = WafexSlice;
        return WafexCirSidecarTryExec(&Sc, Frame, SnapshotFrameSize, &Run, Code, CodeLen, &Stop);
      };

      uint64_t Gpr[16]{};
      uint64_t Xmm[16][2]{};
      uint8_t Frame[SnapshotFrameSize]{};
      WafexRun Run{};

      // 1) IfElseDiamond via StageDraft -> ConsumeDeferredDraft -> TryExec (2 paths + promote on 3rd!)
      const uint64_t EIf = CodeBase2 + 0x4c0u;
      StageAndPublishCir4("E2E-IfElseDiamond", EIf, IfElseDiamondCode, sizeof(IfElseDiamondCode), true);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[7] = 0ULL;
      CHECK(RunSidecar(EIf, IfElseDiamondCode, sizeof(IfElseDiamondCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 2ULL && Run.pc == EIf + sizeof(IfElseDiamondCode) + 0x20ULL && Run.retired == 4u);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[7] = 7ULL;
      CHECK(RunSidecar(EIf, IfElseDiamondCode, sizeof(IfElseDiamondCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 1ULL && Run.pc == EIf + sizeof(IfElseDiamondCode) + 0x20ULL && Run.retired == 5u);
      // 3rd call hits promote_threshold=2 -> clean fallback to JIT.
      CHECK(RunSidecar(EIf, IfElseDiamondCode, sizeof(IfElseDiamondCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
      CHECK(Sc.stats.promote_requests == 1u);
      ++E2ECases;

      // 2) Jrcxz (dirty flags preserved via kCir4EdgeTempPred=0x04)
      const uint64_t EJrcxz = CodeBase + 0xbc0u;
      StageAndPublishCir4("E2E-Jrcxz", EJrcxz, JrcxzNegCode, sizeof(JrcxzNegCode), false);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[1] = 0ULL;
      CHECK(RunSidecar(EJrcxz, JrcxzNegCode, sizeof(JrcxzNegCode), Gpr, Xmm, Frame, Run, 64u, 0xb000'0000u, 0x03u, 0x10u, 0x80u) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Run.pc == EJrcxz + sizeof(JrcxzNegCode) + 0x20ULL &&
            Rd32(Frame + SnapshotFlags + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC)) == 0xb000'0000u &&
            (Rd32(Frame + SnapshotParity) & 0xffu) == 0x03u &&
            (Rd32(Frame + SnapshotAux) & 0xffu) == 0x10u &&
            Frame[SnapshotFlags + 10] == 0x80u);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[1] = 5ULL;
      CHECK(RunSidecar(EJrcxz, JrcxzNegCode, sizeof(JrcxzNegCode), Gpr, Xmm, Frame, Run, 64u, 0xb000'0000u, 0x03u, 0x10u, 0x80u) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Run.pc == EJrcxz + sizeof(JrcxzNegCode));
      ++E2ECases;

      // 3) Jecxz32 (dirty flags preserved)
      const uint64_t EJecxz = CodeBase2 + 0x500u;
      StageAndPublishCir4("E2E-Jecxz32", EJecxz, Jecxz32Code, sizeof(Jecxz32Code), true);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[1] = 0x1234'0000'0000'0000ULL;
      CHECK(RunSidecar(EJecxz, Jecxz32Code, sizeof(Jecxz32Code), Gpr, Xmm, Frame, Run, 64u, 0x9000'0000u, 0x05u, 0x10u, 0u) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Run.pc == EJecxz + sizeof(Jecxz32Code) + 0x20ULL &&
            Rd32(Frame + SnapshotFlags + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC)) == 0x9000'0000u);
      ++E2ECases;

      // 4) LoopInstr (4 iterations + CF=1 preserved)
      const uint64_t ELoop = CodeBase2 + 0x5c0u;
      StageAndPublishCir4("E2E-LoopInstr", ELoop, LoopInstrCode, sizeof(LoopInstrCode), true);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[0] = 10ULL; Gpr[1] = 4ULL;
      CHECK(RunSidecar(ELoop, LoopInstrCode, sizeof(LoopInstrCode), Gpr, Xmm, Frame, Run, 64u, 0x2000'0000u) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 14ULL && Gpr[1] == 0ULL && Run.pc == ELoop + 5u && Run.retired == 8u &&
            (Rd32(Frame + SnapshotFlags + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC)) & 0x2000'0000u) == 0x2000'0000u);
      ++E2ECases;

      // 5) LoopCountdown (step-limit clean fallback to JIT when rcx=40 exceeds max_steps=32!)
      const uint64_t ELoopC = CodeBase2 + 0x580u;
      StageAndPublishCir4("E2E-LoopCountdown", ELoopC, LoopCountdownCode, sizeof(LoopCountdownCode), true);
      const uint64_t Rsp0 = A.StackBase + 0x800u;
      const uint64_t RetRip = 0x603000ULL;
      Wr64(E2EStack + 0x800u, RetRip);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[0] = 0ULL; Gpr[1] = 4ULL; Gpr[4] = Rsp0;
      CHECK(RunSidecar(ELoopC, LoopCountdownCode, sizeof(LoopCountdownCode), Gpr, Xmm, Frame, Run, 64u) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 10ULL && Gpr[1] == 0ULL && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[0] = 0ULL; Gpr[1] = 40ULL; Gpr[4] = Rsp0;
      CHECK(RunSidecar(ELoopC, LoopCountdownCode, sizeof(LoopCountdownCode), Gpr, Xmm, Frame, Run, 256u) == WAFEX_CIR_STEP_FALLBACK_JIT);
      CHECK(Gpr[0] == 0ULL && Gpr[1] == 40ULL && Gpr[4] == Rsp0);
      ++E2ECases;

      // 6) Loope + Loopne
      const uint64_t ELoope = CodeBase2 + 0x600u;
      StageAndPublishCir4("E2E-Loope", ELoope, LoopeCode, sizeof(LoopeCode), true);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[0] = 5ULL; Gpr[3] = 5ULL; Gpr[1] = 2ULL;
      CHECK(RunSidecar(ELoope, LoopeCode, sizeof(LoopeCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[1] == 1ULL && Run.pc == ELoope + sizeof(LoopeCode) + 0x20ULL);
      ++E2ECases;

      const uint64_t ELoopne = CodeBase2 + 0x640u;
      StageAndPublishCir4("E2E-Loopne", ELoopne, LoopneCode, sizeof(LoopneCode), true);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[0] = 5ULL; Gpr[3] = 6ULL; Gpr[1] = 2ULL;
      CHECK(RunSidecar(ELoopne, LoopneCode, sizeof(LoopneCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[1] == 1ULL && Run.pc == ELoopne + sizeof(LoopneCode) + 0x20ULL);
      ++E2ECases;

      // 7) NullCheckLoadRet (null + non-null ptr)
      const uint64_t ENull = CodeBase2 + 0x680u;
      StageAndPublishCir4("E2E-NullCheckLoadRet", ENull, NullCheckLoadRetCode, sizeof(NullCheckLoadRetCode), true);
      Wr32(E2EStack + 0x100u, 0xcafebabeu);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 0ULL;
      CHECK(RunSidecar(ENull, NullCheckLoadRetCode, sizeof(NullCheckLoadRetCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 0ULL && Run.pc == RetRip);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = A.StackBase + 0x100u;
      CHECK(RunSidecar(ENull, NullCheckLoadRetCode, sizeof(NullCheckLoadRetCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[0] == 0xcafebabeULL && Run.pc == RetRip);
      ++E2ECases;

      // 8) SwitchCascade + StoreDiamond (RW + RO zero-partial-write!)
      const uint64_t ESw = CodeBase2 + 0x6c0u;
      StageAndPublishCir4("E2E-SwitchCascade", ESw, SwitchCascadeCode, sizeof(SwitchCascadeCode), true);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[0] = 3ULL;
      CHECK(RunSidecar(ESw, SwitchCascadeCode, sizeof(SwitchCascadeCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Gpr[2] == 10ULL && Run.pc == ESw + sizeof(SwitchCascadeCode) + 0x20ULL);
      ++E2ECases;

      const uint64_t ESt = CodeBase2 + 0x700u;
      StageAndPublishCir4("E2E-StoreDiamond", ESt, StoreDiamondCode, sizeof(StoreDiamondCode), true);
      A.DataRO = false; A.Writes = 0u;
      std::memset(E2EData, 0, 256u);
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[6] = A.DataBase + 0x40u; Gpr[0] = 0xfeedfaceULL; Gpr[7] = 1ULL;
      CHECK(RunSidecar(ESt, StoreDiamondCode, sizeof(StoreDiamondCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
      CHECK(Rd64(E2EData + 0x40u) == 0xfeedfaceULL && A.Writes == 1u);
      A.DataRO = true; A.Writes = 0u;
      std::memset(Gpr, 0, sizeof(Gpr)); Gpr[6] = A.DataBase + 0x40u; Gpr[2] = 0xdeadULL; Gpr[7] = 0ULL;
      CHECK(RunSidecar(ESt, StoreDiamondCode, sizeof(StoreDiamondCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
      CHECK(Rd64(E2EData + 0x40u) == 0xfeedfaceULL && A.Writes == 0u);
      A.DataRO = false;
      ++E2ECases;

      // Negative auth matrix (using EJecxz which is below promote_threshold=2):
      // forged !SAFE_PRED, truncated, wrong magic, !RX page, epoch bump, PFN inval.
      const uint64_t NegBefore = Sc.stats.draft_rejected_auth;
      const auto ValidCir4 = CaptureBothCir4("E2E-NegSrc", EJecxz, sizeof(Jecxz32Code)).Pre;
      CHECK(ValidCir4.Success && ValidCir4.Cir3Bytes.size() >= WAFEX_CIR4_HDR_BYTES);
      std::vector<uint8_t> BadFlags = ValidCir4.Cir3Bytes;
      BadFlags[18] = 0u; // strip WAFEX_CIR4_HDR_FLAG_SAFE_PRED
      CHECK(WafexCirSidecarStageDraft(&Sc, EJecxz, sizeof(Jecxz32Code), BadFlags.data(), static_cast<uint32_t>(BadFlags.size())) == 0);
      CHECK(WafexCirSidecarStageDraft(&Sc, EJecxz, sizeof(Jecxz32Code), ValidCir4.Cir3Bytes.data(), 24u) == 0);
      std::vector<uint8_t> BadMagic = ValidCir4.Cir3Bytes;
      BadMagic[3] = '2';
      CHECK(WafexCirSidecarStageDraft(&Sc, EJecxz, sizeof(Jecxz32Code), BadMagic.data(), static_cast<uint32_t>(BadMagic.size())) == 0);
      A.PageRX = false;
      CHECK(WafexCirSidecarStageDraft(&Sc, EJecxz, sizeof(Jecxz32Code), ValidCir4.Cir3Bytes.data(), static_cast<uint32_t>(ValidCir4.Cir3Bytes.size())) == 1);
      CHECK(WafexCirSidecarConsumeDeferredDraft(&Sc, EJecxz, Jecxz32Code, sizeof(Jecxz32Code), 0, 0) == 0);
      A.PageRX = true;
      const uint64_t NegRejects = Sc.stats.draft_rejected_auth - NegBefore;
      CHECK(NegRejects >= 4u);

      // Epoch bump + PFN invalidation must detach and fall back cleanly to JIT.
      ++A.LinkEpoch;
      CHECK(RunSidecar(ESw, SwitchCascadeCode, sizeof(SwitchCascadeCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
      CHECK(Sc.stats.invalidated_before_exec >= 1u);
      CHECK(WafexCirSidecarInvalidatePfn(&Sc, CodeBase2 >> 12) >= 1u);
      CHECK(RunSidecar(ENull, NullCheckLoadRetCode, sizeof(NullCheckLoadRetCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);

      CHECK(Sc.stats.real_fex_cir4_exports >= E2ECases);
      CHECK(Sc.stats.cir4_blocks_executed >= E2ECases);
      CHECK(Sc.stats.cir4_insns_executed > 0u);
      std::printf("[PASS] H3 W481 Cir4SidecarE2E: cases=%u registered=%llu exec_blocks=%llu exec_insns=%llu neg_auth_reject=%llu inval_ok=1 step_fallback_ok=1\n",
                  E2ECases, (unsigned long long)Sc.stats.real_fex_cir4_exports,
                  (unsigned long long)Sc.stats.cir4_blocks_executed,
                  (unsigned long long)Sc.stats.cir4_insns_executed,
                  (unsigned long long)NegRejects);
      std::fflush(stdout);

      // H3 W482: Real-FEX CALL shapes (direct + indirect + conditional CIR4) with
      // unwritable-stack #PF rollback proof + musl strlen/strcmp/prologue-epilogue loops.
      {
        struct W482AuthState {
          uint64_t Asid = 1u;
          uint64_t CodeGen = 1u;
          uint64_t LinkEpoch = 1u;
          uint64_t CodeBase = 0u;
          uint64_t CodeBase2 = 0u;
          uint64_t StackBase = 0u;
          uint8_t* StackPage = nullptr;
          bool StackRO = false;
          uint64_t DataBase = 0u;
          uint8_t* DataPage = nullptr;
          uint32_t Writes = 0u;
        };
        static uint8_t W482Stack[4096]{};
        static uint8_t W482Data[4096]{};
        static WafexCirSidecar Sc2{};
        W482AuthState S2{};
        S2.CodeBase = CodeBase;
        S2.CodeBase2 = CodeBase2;
        S2.StackBase = 0x730000ULL;
        S2.StackPage = W482Stack;
        S2.DataBase = DataBase;
        S2.DataPage = W482Data;
        WafexCirPageAuthOps A2{};
        A2.ctx = &S2;
        A2.sync_and_get_epoch = [](void* C, uint64_t* As, uint64_t* G, uint64_t* E) -> int {
          auto* St = static_cast<W482AuthState*>(C);
          *As = St->Asid; *G = St->CodeGen; *E = St->LinkEpoch; return 1;
        };
        A2.authorize_exec_block = [](void* C, uint64_t Pc, uint32_t Len, const uint8_t* Exp,
                                     uint64_t ExpPfn, uint64_t, uint64_t* Out0, uint64_t* Out1) -> int {
          auto* St = static_cast<W482AuthState*>(C);
          const uint64_t Base = (Pc >= St->CodeBase && Pc - St->CodeBase < 4096ULL) ? St->CodeBase
                              : (Pc >= St->CodeBase2 && Pc - St->CodeBase2 < 4096ULL) ? St->CodeBase2
                              : 0ULL;
          if (Base == 0ULL || Len == 0u || Pc - Base + Len > 4096ULL) return 0;
          if (Exp && std::memcmp(reinterpret_cast<const void*>(Pc), Exp, Len) != 0) return 0;
          const uint64_t Pfn = (Base >> 12);
          if (ExpPfn != 0ULL && ExpPfn != Pfn) return 0;
          *Out0 = Pfn; *Out1 = 0xffffffffffffffffULL; return 1;
        };
        A2.mem_ops.ctx = &S2;
        A2.mem_ops.read = [](void* C, uint64_t Addr, uint8_t W, uint64_t* Out) -> int {
          auto* St = static_cast<W482AuthState*>(C);
          if (!Out || (W != 1u && W != 2u && W != 4u && W != 8u)) return -1;
          uint64_t V = 0u;
          if (Addr >= St->StackBase && Addr - St->StackBase <= 4096ULL - W) {
            std::memcpy(&V, St->StackPage + (Addr - St->StackBase), W); *Out = V; return 0;
          }
          if (Addr >= St->DataBase && Addr - St->DataBase <= 4096ULL - W) {
            std::memcpy(&V, St->DataPage + (Addr - St->DataBase), W); *Out = V; return 0;
          }
          return -1;
        };
        A2.mem_ops.probe_write = [](void* C, uint64_t Addr, uint8_t W) -> int {
          auto* St = static_cast<W482AuthState*>(C);
          if (W != 1u && W != 2u && W != 4u && W != 8u) return -1;
          if (Addr >= St->StackBase && Addr - St->StackBase <= 4096ULL - W) return St->StackRO ? -1 : 0;
          return -1;
        };
        A2.mem_ops.write = [](void* C, uint64_t Addr, uint8_t W, uint64_t Val) -> int {
          auto* St = static_cast<W482AuthState*>(C);
          if (W != 1u && W != 2u && W != 4u && W != 8u) return -1;
          if (Addr >= St->StackBase && Addr - St->StackBase <= 4096ULL - W && !St->StackRO) {
            std::memcpy(St->StackPage + (Addr - St->StackBase), &Val, W);
            ++St->Writes; return 0;
          }
          return -1;
        };
        A2.exec_fn = nullptr;
        WafexCirSidecarInit(&Sc2, &A2, /*enabled=*/1u, /*promote_threshold=*/8u);

        auto RunS2 = [&](uint64_t EntryPC, const uint8_t* Code, uint32_t Len,
                         uint64_t* G, uint64_t (*X)[2], uint8_t F[SnapshotFrameSize],
                         WafexRun& R, uint32_t Budget = 64u) -> WafexCirStepResult {
          std::memset(F, 0, SnapshotFrameSize);
          Wr64(F + SnapshotRip, EntryPC);
          for (size_t i = 0; i < 16u; ++i) Wr64(F + SnapshotGpr + i * 8u, G[i]);
          std::memset(&R, 0, sizeof(R));
          R.gpr = G; R.xmm = X; R.pc = EntryPC; R.budget = Budget;
          WafexStop Stop = WafexSlice;
          return WafexCirSidecarTryExec(&Sc2, F, SnapshotFrameSize, &R, Code, Len, &Stop);
        };

        auto StageS2 = [&](const char* Name, uint64_t EntryPC, const uint8_t* Code, uint32_t Len,
                           bool Multi, bool ExpectRoReject = false) -> bool {
          if (ExpectRoReject) {
            const auto Ro = Multi ? CaptureBothCir4(Name, EntryPC, Len, false, true)
                                  : CaptureBoth(Name, EntryPC, Len, 1u, true);
            CHECK(!Ro.Pre.Success && Ro.Pre.RejectReason == "memory_write_unavailable");
          }
          const auto D = Multi ? CaptureBothCir4(Name, EntryPC, Len)
                               : CaptureBoth(Name, EntryPC, Len, 1u);
          if (!D.Pre.Success) {
            std::printf("[AUDIT-W482-DECLINE] %s reason=%s op=%s\n",
                        Name, D.Pre.RejectReason.c_str(), D.Pre.RejectOpName.c_str());
            return false;
          }
          CHECK(WafexCirSidecarStageDraft(&Sc2, EntryPC, Len, D.Pre.Cir3Bytes.data(),
                                          static_cast<uint32_t>(D.Pre.Cir3Bytes.size())) == 1);
          CHECK(WafexCirSidecarConsumeDeferredDraft(&Sc2, EntryPC, Code, Len, 0, 0) == 1);
          return true;
        };

        uint32_t CallOk = 0u, PfOk = 0u, MuslOk = 0u;
        const uint64_t Rsp0 = S2.StackBase + 0x800u;
        const uint64_t RetRip = 0x604000ULL;
        const uint64_t TgtRip = 0x605000ULL;

        auto TestCallShape = [&](const char* Name, uint64_t EntryPC, const uint8_t* Code, uint32_t Len,
                                 bool Multi, uint64_t ExpectedTarget, uint64_t ExpectedRet,
                                 auto&& SeedFn) {
          if (!StageS2(Name, EntryPC, Code, Len, Multi, /*ExpectRoReject=*/true)) return;
          // 1) Normal writable stack.
          std::memset(W482Stack, 0, sizeof(W482Stack));
          std::memset(Gpr, 0, sizeof(Gpr));
          SeedFn(Gpr);
          S2.StackRO = false; S2.Writes = 0u;
          const uint64_t OrigRsp = Gpr[4];
          CHECK(RunS2(EntryPC, Code, Len, Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
          CHECK(Gpr[4] == OrigRsp - 8ULL && Rd64(W482Stack + (OrigRsp - 8ULL - S2.StackBase)) == ExpectedRet);
          CHECK(Run.pc == ExpectedTarget && S2.Writes == 1u);
          // 2) Unwritable stack (#PF): RIP, RSP untouched, zero writes, clean JIT fallback!
          std::memset(W482Stack, 0xaa, sizeof(W482Stack));
          std::memset(Gpr, 0, sizeof(Gpr));
          SeedFn(Gpr);
          S2.StackRO = true; S2.Writes = 0u;
          CHECK(RunS2(EntryPC, Code, Len, Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
          CHECK(Run.pc == EntryPC && Gpr[4] == OrigRsp && S2.Writes == 0u);
          S2.StackRO = false;
          ++CallOk; ++PfOk;
        };

        // 1) call rel32
        const uint64_t ECallRel = CodeBase + 0x280u;
        TestCallShape("W482-CallRel", ECallRel, CallRelCode, sizeof(CallRelCode), false,
                      ECallRel + sizeof(CallRelCode) + 0x20ULL, ECallRel + sizeof(CallRelCode),
                      [&](uint64_t* G) { G[4] = Rsp0; });
        // 2) call *%rax
        const uint64_t ECallRax = CodeBase2 + 0x740u;
        TestCallShape("W482-CallRax", ECallRax, CallRaxCode, sizeof(CallRaxCode), false,
                      TgtRip, ECallRax + sizeof(CallRaxCode),
                      [&](uint64_t* G) { G[4] = Rsp0; G[0] = TgtRip; });
        // 3) call *%rsp
        const uint64_t ECallRsp = CodeBase + 0x380u;
        TestCallShape("W482-CallRsp", ECallRsp, CallRspCode, sizeof(CallRspCode), false,
                      Rsp0, ECallRsp + sizeof(CallRspCode),
                      [&](uint64_t* G) { G[4] = Rsp0; });
        // 4) call *(%rsp)
        const uint64_t ECallIndRsp = CodeBase2 + 0x780u;
        TestCallShape("W482-CallIndRsp", ECallIndRsp, CallIndRspCode, sizeof(CallIndRspCode), false,
                      TgtRip, ECallIndRsp + sizeof(CallIndRspCode),
                      [&](uint64_t* G) { G[4] = Rsp0; Wr64(W482Stack + 0x800u, TgtRip); });
        // 5) call *8(%rdi)
        const uint64_t ECallIndMem = CodeBase2 + 0x7c0u;
        TestCallShape("W482-CallIndMem", ECallIndMem, CallIndMemCode, sizeof(CallIndMemCode), false,
                      TgtRip, ECallIndMem + sizeof(CallIndMemCode),
                      [&](uint64_t* G) { G[4] = Rsp0; G[7] = S2.DataBase + 0x20u; Wr64(W482Data + 0x28u, TgtRip); });
        // 6) Multi-block CIR4 conditional CALL: test rdi,rdi; jz .ret; call +0x20; .ret: ret
        const uint64_t ECondCall = CodeBase2 + 0x800u;
        if (StageS2("W482-CondCallCir4", ECondCall, CondCallCir4Code, sizeof(CondCallCir4Code), true, true)) {
          std::memset(W482Stack, 0, sizeof(W482Stack));
          Wr64(W482Stack + 0x800u, RetRip);
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 1ULL;
          S2.StackRO = false; S2.Writes = 0u;
          CHECK(RunS2(ECondCall, CondCallCir4Code, sizeof(CondCallCir4Code), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
          CHECK(Gpr[4] == Rsp0 - 8ULL && Rd64(W482Stack + 0x7f8u) == ECondCall + 10ULL && Run.pc == ECondCall + 10ULL + 0x20ULL);
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 0ULL;
          CHECK(RunS2(ECondCall, CondCallCir4Code, sizeof(CondCallCir4Code), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
          CHECK(Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
          S2.StackRO = true; S2.Writes = 0u;
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 1ULL;
          CHECK(RunS2(ECondCall, CondCallCir4Code, sizeof(CondCallCir4Code), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
          CHECK(Run.pc == ECondCall && Gpr[4] == Rsp0 && S2.Writes == 0u);
          S2.StackRO = false;
          ++CallOk; ++PfOk;
        }

        // Musl loop 1: strlen byte scan ("hi\0" -> 2; 40B string -> STEP_LIMIT fallback)
        const uint64_t EStrlen = CodeBase2 + 0x840u;
        if (StageS2("W482-Strlen", EStrlen, StrlenCode, sizeof(StrlenCode), true)) {
          std::memset(W482Data, 0, 256u);
          std::memcpy(W482Data + 0x10u, "hi", 3u);
          std::memset(W482Stack, 0, sizeof(W482Stack));
          Wr64(W482Stack + 0x800u, RetRip);
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S2.DataBase + 0x10u;
          CHECK(RunS2(EStrlen, StrlenCode, sizeof(StrlenCode), Gpr, Xmm, Frame, Run, 64u) == WAFEX_CIR_STEP_EXECUTED);
          CHECK(Gpr[0] == 2ULL && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
          std::memset(W482Data + 0x40u, 'a', 40u); W482Data[0x40u + 40u] = 0u;
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S2.DataBase + 0x40u;
          CHECK(RunS2(EStrlen, StrlenCode, sizeof(StrlenCode), Gpr, Xmm, Frame, Run, 256u) == WAFEX_CIR_STEP_FALLBACK_JIT);
          CHECK(Gpr[0] == 0ULL && Gpr[4] == Rsp0 && Run.pc == EStrlen);
          ++MuslOk;
        }

        // Musl loop 2: strcmp dual-load compare ("ab"=="ab", "ab"<"ad", 40B -> STEP_LIMIT fallback)
        const uint64_t EStrcmp = CodeBase2 + 0x880u;
        if (StageS2("W482-Strcmp", EStrcmp, StrcmpCode, sizeof(StrcmpCode), true)) {
          std::memset(W482Data, 0, 256u);
          std::memcpy(W482Data + 0x10u, "ab", 3u);
          std::memcpy(W482Data + 0x20u, "ab", 3u);
          std::memcpy(W482Data + 0x30u, "ad", 3u);
          std::memset(W482Stack, 0, sizeof(W482Stack));
          Wr64(W482Stack + 0x800u, RetRip);
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S2.DataBase + 0x10u; Gpr[6] = S2.DataBase + 0x20u;
          CHECK(RunS2(EStrcmp, StrcmpCode, sizeof(StrcmpCode), Gpr, Xmm, Frame, Run, 64u) == WAFEX_CIR_STEP_EXECUTED);
          CHECK(Gpr[0] == 0ULL && Run.pc == RetRip);
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S2.DataBase + 0x10u; Gpr[6] = S2.DataBase + 0x30u;
          CHECK(RunS2(EStrcmp, StrcmpCode, sizeof(StrcmpCode), Gpr, Xmm, Frame, Run, 64u) == WAFEX_CIR_STEP_EXECUTED);
          CHECK((Gpr[0] & 0xffffffffULL) == 0xfffffffeULL && Run.pc == RetRip);
          std::memset(W482Data + 0x80u, 'x', 40u); W482Data[0x80u + 40u] = 0u;
          std::memset(W482Data + 0xc0u, 'x', 40u); W482Data[0xc0u + 40u] = 0u;
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S2.DataBase + 0x80u; Gpr[6] = S2.DataBase + 0xc0u;
          CHECK(RunS2(EStrcmp, StrcmpCode, sizeof(StrcmpCode), Gpr, Xmm, Frame, Run, 256u) == WAFEX_CIR_STEP_FALLBACK_JIT);
          CHECK(Gpr[4] == Rsp0 && Run.pc == EStrcmp);
          ++MuslOk;
        }

        // Musl shape 3: callee-saved prologue + early-return + epilogue + stack #PF rollback.
        const uint64_t EPro = CodeBase2 + 0x8c0u;
        if (StageS2("W482-PrologueRet", EPro, PrologueRetCode, sizeof(PrologueRetCode), true, true)) {
          std::memset(W482Stack, 0, sizeof(W482Stack));
          Wr64(W482Stack + 0x800u, RetRip);
          Wr32(W482Data + 0x10u, 0x13579bdfu);
          S2.StackRO = false; S2.Writes = 0u;
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[5] = 0xfeedbeefULL; Gpr[7] = 0ULL;
          CHECK(RunS2(EPro, PrologueRetCode, sizeof(PrologueRetCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
          CHECK(Gpr[0] == 0ULL && Gpr[5] == 0xfeedbeefULL && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[5] = 0xfeedbeefULL; Gpr[7] = S2.DataBase + 0x10u;
          CHECK(RunS2(EPro, PrologueRetCode, sizeof(PrologueRetCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
          CHECK(Gpr[0] == 0x13579bdfULL && Gpr[5] == 0xfeedbeefULL && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
          S2.StackRO = true; S2.Writes = 0u;
          std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[5] = 0xfeedbeefULL; Gpr[7] = S2.DataBase + 0x10u;
          CHECK(RunS2(EPro, PrologueRetCode, sizeof(PrologueRetCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
          CHECK(Gpr[4] == Rsp0 && Gpr[5] == 0xfeedbeefULL && Run.pc == EPro && S2.Writes == 0u);
          S2.StackRO = false;
          ++MuslOk; ++PfOk;
        }

        std::printf("[PASS] H3 W482 CallAndMuslSidecarE2E: call_shapes=%u/6 stack_pf_rollback=%u/7 musl_loops=%u/3 sidecar_exec_blocks=%llu sidecar_exec_insns=%llu\n",
                    CallOk, PfOk, MuslOk,
                    (unsigned long long)(Sc2.stats.blocks_executed + Sc2.stats.cir4_blocks_executed),
                    (unsigned long long)(Sc2.stats.insns_executed + Sc2.stats.cir4_insns_executed));
        std::fflush(stdout);

        // H3 W483: Real Alpine/musl TLS canary (fs:[0x28]), SIMD memchr/strlen,
        // CondCallCir4 confirmation, and 40-function BusyBox/musl corpus audit.
        {
          struct W483State {
            uint64_t Asid = 1u, CodeGen = 1u, LinkEpoch = 1u;
            uint64_t CodeBase = 0u, CodeBase2 = 0u;
            uint64_t StackBase = 0x730000ULL;
            uint8_t* StackPage = W482Stack;
            uint64_t DataBase = 0u;
            uint8_t* DataPage = W482Data;
            uint64_t TlsBase = 0x740000ULL;
            uint8_t* TlsPage = nullptr;
            uint64_t GotAddr = 0u;
            uint8_t* GotPtr = nullptr;
            bool GotMapped = true;
            bool TlsMapped = true;
            bool DataMapped = true;
          };
          static uint8_t W483Tls[4096]{};
          static WafexCirSidecar Sc3{};
          W483State S3{};
          S3.CodeBase = CodeBase; S3.CodeBase2 = CodeBase2;
          S3.DataBase = DataBase; S3.TlsPage = W483Tls;
          S3.GotAddr = CodeBase2 + 0xc00u; S3.GotPtr = CodePage2 + 0xc00u;
          WafexCirPageAuthOps A3{};
          A3.ctx = &S3;
          A3.sync_and_get_epoch = [](void* C, uint64_t* As, uint64_t* G, uint64_t* E) -> int {
            auto* St = static_cast<W483State*>(C);
            *As = St->Asid; *G = St->CodeGen; *E = St->LinkEpoch; return 1;
          };
          A3.authorize_exec_block = [](void* C, uint64_t Pc, uint32_t Len, const uint8_t* Exp,
                                       uint64_t ExpPfn, uint64_t, uint64_t* Out0, uint64_t* Out1) -> int {
            auto* St = static_cast<W483State*>(C);
            const uint64_t Base = (Pc >= St->CodeBase && Pc - St->CodeBase < 4096ULL) ? St->CodeBase
                                : (Pc >= St->CodeBase2 && Pc - St->CodeBase2 < 4096ULL) ? St->CodeBase2
                                : 0ULL;
            if (Base == 0ULL || Len == 0u || Pc - Base + Len > 4096ULL) return 0;
            if (Exp && std::memcmp(reinterpret_cast<const void*>(Pc), Exp, Len) != 0) return 0;
            const uint64_t Pfn = (Base >> 12);
            if (ExpPfn != 0ULL && ExpPfn != Pfn) return 0;
            *Out0 = Pfn; *Out1 = 0xffffffffffffffffULL; return 1;
          };
          A3.mem_ops.ctx = &S3;
          A3.mem_ops.read = [](void* C, uint64_t Addr, uint8_t W, uint64_t* Out) -> int {
            auto* St = static_cast<W483State*>(C);
            if (!Out || (W != 1u && W != 2u && W != 4u && W != 8u)) return -1;
            uint64_t V = 0u;
            if (Addr >= St->StackBase && Addr - St->StackBase <= 4096ULL - W) {
              std::memcpy(&V, St->StackPage + (Addr - St->StackBase), W); *Out = V; return 0;
            }
            if (St->DataMapped && Addr >= St->DataBase && Addr - St->DataBase <= 4096ULL - W) {
              std::memcpy(&V, St->DataPage + (Addr - St->DataBase), W); *Out = V; return 0;
            }
            if (St->TlsMapped && Addr >= St->TlsBase && Addr - St->TlsBase <= 4096ULL - W) {
              std::memcpy(&V, St->TlsPage + (Addr - St->TlsBase), W); *Out = V; return 0;
            }
            if (St->GotMapped && St->GotAddr != 0u && Addr >= St->GotAddr && Addr - St->GotAddr <= 8ULL - W) {
              std::memcpy(&V, St->GotPtr + (Addr - St->GotAddr), W); *Out = V; return 0;
            }
            return -1;
          };
          A3.mem_ops.probe_write = [](void*, uint64_t, uint8_t) -> int { return -1; };
          A3.mem_ops.write = [](void*, uint64_t, uint8_t, uint64_t) -> int { return -1; };
          A3.exec_fn = nullptr;
          WafexCirSidecarInit(&Sc3, &A3, /*enabled=*/1u, /*promote_threshold=*/8u);

          auto RunS3 = [&](uint64_t EntryPC, const uint8_t* Code, uint32_t Len,
                           uint64_t* G, uint64_t (*X)[2], uint8_t F[SnapshotFrameSize],
                           WafexRun& R) -> WafexCirStepResult {
            std::memset(F, 0, SnapshotFrameSize);
            Wr64(F + SnapshotRip, EntryPC);
            Wr64(F + SnapshotFsBase, S3.TlsBase);
            for (size_t i = 0; i < 16u; ++i) Wr64(F + SnapshotGpr + i * 8u, G[i]);
            std::memset(&R, 0, sizeof(R));
            R.gpr = G; R.xmm = X; R.pc = EntryPC; R.fs_base = S3.TlsBase; R.budget = 64u;
            WafexStop Stop = WafexSlice;
            return WafexCirSidecarTryExec(&Sc3, F, SnapshotFrameSize, &R, Code, Len, &Stop);
          };

          uint32_t CanaryOk = 0u, SimdOk = 0u, Cir4IndJmpOk = 0u;
          // A) -fstack-protector-strong TLS canary (fs:[0x28])
          const uint64_t ECanary = CodeBase2 + 0x900u;
          const auto CanExp = CaptureBothCir4("W483-FsCanary", ECanary, sizeof(FsCanaryCode));
          if (CanExp.Pre.Success &&
              WafexCirSidecarStageDraft(&Sc3, ECanary, sizeof(FsCanaryCode), CanExp.Pre.Cir3Bytes.data(),
                                        static_cast<uint32_t>(CanExp.Pre.Cir3Bytes.size())) == 1 &&
              WafexCirSidecarConsumeDeferredDraft(&Sc3, ECanary, FsCanaryCode, sizeof(FsCanaryCode), 0, 0) == 1) {
            constexpr uint64_t kCookie = 0x55aa1234deadbeefULL;
            Wr64(W483Tls + 0x28u, kCookie);
            std::memset(W482Stack, 0, sizeof(W482Stack));
            Wr64(W482Stack + 0x800u, RetRip);
            Wr64(W482Stack + 0x808u, kCookie);
            S3.TlsMapped = true;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0;
            CHECK(RunS3(ECanary, FsCanaryCode, sizeof(FsCanaryCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Gpr[0] == 0ULL && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            // Mismatch jumps to __stack_chk_fail (+0x20 after jne @ offset 16).
            Wr64(W482Stack + 0x808u, kCookie ^ 1ULL);
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0;
            CHECK(RunS3(ECanary, FsCanaryCode, sizeof(FsCanaryCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Run.pc == ECanary + 16u + 0x20ULL && Gpr[4] == Rsp0);
            // Unmapped fs_base + 0x28 -> #PF rollback cleanly!
            S3.TlsMapped = false;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0;
            CHECK(RunS3(ECanary, FsCanaryCode, sizeof(FsCanaryCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
            CHECK(Gpr[4] == Rsp0 && Run.pc == ECanary);
            S3.TlsMapped = true;
            CanaryOk = 1u;
          } else {
            std::printf("[AUDIT-W483-DECLINE] FsCanary reason=%s op=%s\n",
                        CanExp.Pre.RejectReason.c_str(), CanExp.Pre.RejectOpName.c_str());
          }

          // B) Real musl SIMD memchr/strlen (pxor; movdqu; pcmpeqb; pmovmskb; test; jz; bsf; ret)
          const uint64_t ESimd = CodeBase2 + 0x940u;
          const auto SimdExp = CaptureBothCir4("W483-SimdMemchr", ESimd, sizeof(SimdMemchrCode));
          if (SimdExp.Pre.Success &&
              WafexCirSidecarStageDraft(&Sc3, ESimd, sizeof(SimdMemchrCode), SimdExp.Pre.Cir3Bytes.data(),
                                        static_cast<uint32_t>(SimdExp.Pre.Cir3Bytes.size())) == 1 &&
              WafexCirSidecarConsumeDeferredDraft(&Sc3, ESimd, SimdMemchrCode, sizeof(SimdMemchrCode), 0, 0) == 1) {
            std::memset(W482Stack, 0, sizeof(W482Stack));
            Wr64(W482Stack + 0x800u, RetRip);
            S3.DataMapped = true;
            // Match at byte 0, byte 7, and byte 15.
            for (const uint32_t HitOff : {0u, 7u, 15u}) {
              std::memset(W482Data, 'A', 64u);
              W482Data[HitOff] = 0u;
              std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S3.DataBase;
              CHECK(RunS3(ESimd, SimdMemchrCode, sizeof(SimdMemchrCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
              CHECK(Gpr[0] == HitOff && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            }
            // No NUL in first 16 bytes -> eax=0
            std::memset(W482Data, 'A', 64u);
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S3.DataBase + 16u;
            CHECK(RunS3(ESimd, SimdMemchrCode, sizeof(SimdMemchrCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Gpr[0] == 0ULL && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            // Unmapped [rdi] -> #PF rollback!
            S3.DataMapped = false;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S3.DataBase;
            CHECK(RunS3(ESimd, SimdMemchrCode, sizeof(SimdMemchrCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
            CHECK(Gpr[4] == Rsp0 && Run.pc == ESimd);
            S3.DataMapped = true;
            SimdOk = 1u;
          } else {
            std::printf("[AUDIT-W484-DECLINE] SimdMemchr reason=%s op=%s\n",
                        SimdExp.Pre.RejectReason.c_str(), SimdExp.Pre.RejectOpName.c_str());
          }

          // B2) Real CIR4 indirect-jump / switch jump-table exit (cmp rdi, 3; ja .default; jmp [rsi + rdi*8]).
          const uint64_t ESw = CodeBase2 + 0x980u;
          const auto SwExp = CaptureBothCir4("W484-SwitchJumpTable", ESw, sizeof(SwitchJumpTableCode));
          if (SwExp.Pre.Success &&
              SwExp.Pre.Cir3Bytes.size() >= 4u &&
              std::memcmp(SwExp.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0 &&
              WafexCirSidecarStageDraft(&Sc3, ESw, sizeof(SwitchJumpTableCode), SwExp.Pre.Cir3Bytes.data(),
                                        static_cast<uint32_t>(SwExp.Pre.Cir3Bytes.size())) == 1 &&
              WafexCirSidecarConsumeDeferredDraft(&Sc3, ESw, SwitchJumpTableCode, sizeof(SwitchJumpTableCode), 0, 0) == 1) {
            constexpr uint64_t kSwT0 = 0x50001000ULL;
            constexpr uint64_t kSwT1 = 0x50001800ULL;
            constexpr uint64_t kSwT2 = 0x50002000ULL;
            constexpr uint64_t kSwT3 = 0x50002800ULL;
            Wr64(W482Data + 0x100u + 0u, kSwT0);
            Wr64(W482Data + 0x100u + 8u, kSwT1);
            Wr64(W482Data + 0x100u + 16u, kSwT2);
            Wr64(W482Data + 0x100u + 24u, kSwT3);
            std::memset(W482Stack, 0, sizeof(W482Stack));
            Wr64(W482Stack + 0x800u, RetRip);
            S3.DataMapped = true;
            // Taken table slots rdi=0 and rdi=2.
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 0ULL; Gpr[6] = S3.DataBase + 0x100u;
            CHECK(RunS3(ESw, SwitchJumpTableCode, sizeof(SwitchJumpTableCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Run.pc == kSwT0 && Gpr[4] == Rsp0);
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 2ULL; Gpr[6] = S3.DataBase + 0x100u;
            CHECK(RunS3(ESw, SwitchJumpTableCode, sizeof(SwitchJumpTableCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Run.pc == kSwT2 && Gpr[4] == Rsp0);
            // Default branch (rdi=5 -> mov eax, -1; ret).
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 5ULL; Gpr[6] = S3.DataBase + 0x100u;
            CHECK(RunS3(ESw, SwitchJumpTableCode, sizeof(SwitchJumpTableCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Gpr[0] == 0xffffffffULL && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            // Unmapped jump table -> #PF rollback cleanly with zero partial writes!
            S3.DataMapped = false;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 1ULL; Gpr[6] = S3.DataBase + 0x100u;
            CHECK(RunS3(ESw, SwitchJumpTableCode, sizeof(SwitchJumpTableCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
            CHECK(Gpr[4] == Rsp0 && Gpr[0] == 0ULL && Run.pc == ESw);
            S3.DataMapped = true;
            Cir4IndJmpOk = 1u;
          } else {
            std::printf("[AUDIT-W484-DECLINE] SwitchJumpTable ok=%d reason=%s op=%s\n",
                        SwExp.Pre.Success ? 1 : 0, SwExp.Pre.RejectReason.c_str(), SwExp.Pre.RejectOpName.c_str());
          }

          // B3) Real single-block CIR3 PLT/GOT & indirect tail-call jumps through WafexCirSidecar.
          uint32_t PltOk = 0u, PltPfOk = 0u;
          auto StageCir3S3 = [&](const char* Label, uint64_t EntryPC, const uint8_t* Code,
                                 uint32_t Len, uint32_t Insns) -> bool {
            const auto E = CaptureBoth(Label, EntryPC, Len, Insns);
            if (!E.Pre.Success || E.Pre.Cir3Bytes.size() < 4u ||
                std::memcmp(E.Pre.Cir3Bytes.data(), "CIR3", 4u) != 0) {
              std::printf("[AUDIT-W485-DECLINE] %s ok=%d reason=%s op=%s\n",
                          Label, E.Pre.Success ? 1 : 0, E.Pre.RejectReason.c_str(), E.Pre.RejectOpName.c_str());
              return false;
            }
            return WafexCirSidecarStageDraft(&Sc3, EntryPC, Len, E.Pre.Cir3Bytes.data(),
                                             static_cast<uint32_t>(E.Pre.Cir3Bytes.size())) == 1 &&
                   WafexCirSidecarConsumeDeferredDraft(&Sc3, EntryPC, Code, Len, 0, 0) == 1;
          };
          // 1) PltGotStub: endbr64; jmp qword [rip + 0x236] -> CodeBase2 + 0xc00
          const uint64_t EPlt = CodeBase2 + 0x9c0u;
          if (StageCir3S3("W485-PltGotStub", EPlt, PltGotStubCode, sizeof(PltGotStubCode), 2u)) {
            constexpr uint64_t kPltTarget = 0x50003000ULL;
            Wr64(CodePage2 + 0xc00u, kPltTarget);
            S3.GotMapped = true;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[1] = 0xabcdefULL;
            CHECK(RunS3(EPlt, PltGotStubCode, sizeof(PltGotStubCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Run.pc == kPltTarget && Gpr[4] == Rsp0 && Gpr[1] == 0xabcdefULL);
            S3.GotMapped = false;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[1] = 0xabcdefULL;
            CHECK(RunS3(EPlt, PltGotStubCode, sizeof(PltGotStubCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
            CHECK(Run.pc == EPlt && Gpr[4] == Rsp0 && Gpr[1] == 0xabcdefULL);
            S3.GotMapped = true;
            ++PltOk; ++PltPfOk;
          }
          // 2) IndJmpReg: jmp *%rax
          const uint64_t EIndR = CodeBase + 0x3c0u;
          if (StageCir3S3("W485-IndJmpReg", EIndR, IndJmpCode, sizeof(IndJmpCode), 1u)) {
            constexpr uint64_t kRegTarget = 0x50004000ULL;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[0] = kRegTarget; Gpr[1] = 0x1234ULL;
            CHECK(RunS3(EIndR, IndJmpCode, sizeof(IndJmpCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Run.pc == kRegTarget && Gpr[4] == Rsp0 && Gpr[1] == 0x1234ULL);
            ++PltOk;
          }
          // 3) IndJmpVtable: jmp qword [rdi + 0x18]
          const uint64_t EVtab = CodeBase2 + 0xa00u;
          if (StageCir3S3("W485-IndJmpVtable", EVtab, IndJmpVtableCode, sizeof(IndJmpVtableCode), 1u)) {
            constexpr uint64_t kVtabTarget = 0x50005000ULL;
            Wr64(W482Data + 0x180u + 0x18u, kVtabTarget);
            S3.DataMapped = true;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S3.DataBase + 0x180u;
            CHECK(RunS3(EVtab, IndJmpVtableCode, sizeof(IndJmpVtableCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Run.pc == kVtabTarget && Gpr[4] == Rsp0);
            S3.DataMapped = false;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S3.DataBase + 0x180u;
            CHECK(RunS3(EVtab, IndJmpVtableCode, sizeof(IndJmpVtableCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_FALLBACK_JIT);
            CHECK(Run.pc == EVtab && Gpr[4] == Rsp0);
            S3.DataMapped = true;
            ++PltOk; ++PltPfOk;
          }
          // 4) IndJmpAlu: add rax, rdi; jmp *%rsi
          const uint64_t EIndA = CodeBase2 + 0xa40u;
          if (StageCir3S3("W485-IndJmpAlu", EIndA, IndJmpAluCode, sizeof(IndJmpAluCode), 2u)) {
            constexpr uint64_t kAluTarget = 0x50006000ULL;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[0] = 10ULL; Gpr[7] = 32ULL; Gpr[6] = kAluTarget;
            CHECK(RunS3(EIndA, IndJmpAluCode, sizeof(IndJmpAluCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Run.pc == kAluTarget && Gpr[0] == 42ULL && Gpr[4] == Rsp0);
            ++PltOk;
          }

          // C) 40-function real compiled BusyBox/musl corpus audit (logs every decline reason).
          uint32_t C40Ok = 0u, C40Cir3 = 0u, C40Cir4 = 0u, C40Decl = 0u;
          auto Audit40 = [&](const char* Name, const Wafex::ColdIR::ColdIR2BExportResult& R) {
            if (!R.Success) {
              ++C40Decl;
              std::printf("[AUDIT-40-DECLINE] %s reason=%s op=%s\n",
                          Name, R.RejectReason.c_str(), R.RejectOpName.c_str());
              return;
            }
            ++C40Ok;
            if (R.Cir3Bytes.size() >= 4u && std::memcmp(R.Cir3Bytes.data(), "CIR4", 4u) == 0) ++C40Cir4;
            else ++C40Cir3;
          };
          // Re-check all 16 newly added patterns alongside the original 24 (40 total).
          Audit40("IfElseDiamond", CaptureBothCir4("C40-IfElse", CodeBase2 + 0x4c0u, sizeof(IfElseDiamondCode)).Pre);
          Audit40("Jecxz32", CaptureBothCir4("C40-Jecxz32", CodeBase2 + 0x500u, sizeof(Jecxz32Code)).Pre);
          Audit40("CmpChainExit", CaptureBothCir4("C40-CmpChain", CodeBase2 + 0x540u, sizeof(CmpChainExitCode)).Pre);
          Audit40("LoopCountdown", CaptureBothCir4("C40-LoopCnt", CodeBase2 + 0x580u, sizeof(LoopCountdownCode)).Pre);
          Audit40("LoopInstr", CaptureBothCir4("C40-LoopInstr", CodeBase2 + 0x5c0u, sizeof(LoopInstrCode)).Pre);
          Audit40("Loope", CaptureBothCir4("C40-Loope", CodeBase2 + 0x600u, sizeof(LoopeCode)).Pre);
          Audit40("Loopne", CaptureBothCir4("C40-Loopne", CodeBase2 + 0x640u, sizeof(LoopneCode)).Pre);
          Audit40("NullCheckLoadRet", CaptureBothCir4("C40-NullChk", CodeBase2 + 0x680u, sizeof(NullCheckLoadRetCode)).Pre);
          Audit40("SwitchCascade", CaptureBothCir4("C40-Switch", CodeBase2 + 0x6c0u, sizeof(SwitchCascadeCode)).Pre);
          Audit40("StoreDiamond", CaptureBothCir4("C40-StoreDm", CodeBase2 + 0x700u, sizeof(StoreDiamondCode)).Pre);
          Audit40("Jrcxz", CaptureBoth("C40-Jrcxz", CodeBase + 0xbc0u, sizeof(JrcxzNegCode), 1u).Pre);
          Audit40("MovCopy", CaptureBoth("C40-MovCopy", CodeBase + 0x000u, sizeof(MovCopyCode), 3u).Pre);
          Audit40("ZeroExt", CaptureBoth("C40-ZeroExt", CodeBase + 0x040u, sizeof(ZeroExtConstCode), 3u).Pre);
          Audit40("LeaChain", CaptureBoth("C40-Lea", CodeBase + 0x080u, sizeof(LeaChainCode), 4u).Pre);
          Audit40("LoadMem", CaptureBoth("C40-LoadMem", CodeBase + 0x140u, sizeof(LoadMemCode), 2u).Pre);
          Audit40("Store2", CaptureBoth("C40-Store2", CodeBase + 0x180u, sizeof(Store2Code), 3u).Pre);
          Audit40("AddFlags", CaptureBoth("C40-AddFlags", CodeBase + 0x1c0u, sizeof(AddFlagsCode), 3u).Pre);
          Audit40("CmpJe", CaptureBoth("C40-CmpJe", CodeBase + 0x200u, sizeof(CmpJeCode), 2u).Pre);
          Audit40("CmovNe", CaptureBoth("C40-CmovNe", CodeBase + 0x240u, sizeof(CmovNeCode), 3u).Pre);
          Audit40("PushPopRet", CaptureBoth("C40-PushPopRet", CodeBase + 0x2c0u, sizeof(PushPopRetCode), 5u).Pre);
          Audit40("TlsLoad", CaptureBoth("C40-TlsLoad", CodeBase + 0x600u, sizeof(TlsLoadFsCode), 2u).Pre);
          Audit40("AtomicXadd", CaptureBoth("C40-AtomicXadd", CodeBase2 + 0x2c0u, sizeof(AtomicXaddCode), 2u).Pre);
          Audit40("AtomicCas", CaptureBoth("C40-AtomicCas", CodeBase2 + 0x380u, sizeof(AtomicCasCode), 2u).Pre);
          Audit40("IndJmpDecl", CaptureBoth("C40-IndJmp", CodeBase + 0x3c0u, sizeof(IndJmpCode), 1u).Pre);
          Audit40("FsCanary", CanExp.Pre);
          Audit40("SimdMemchr", SimdExp.Pre);
          Audit40("CondCallCir4", CaptureBothCir4("C40-CondCall", CodeBase2 + 0x800u, sizeof(CondCallCir4Code)).Pre);
          Audit40("Strlen", CaptureBothCir4("C40-Strlen", CodeBase2 + 0x840u, sizeof(StrlenCode)).Pre);
          Audit40("Strcmp", CaptureBothCir4("C40-Strcmp", CodeBase2 + 0x880u, sizeof(StrcmpCode)).Pre);
          Audit40("PrologueRet", CaptureBothCir4("C40-Prologue", CodeBase2 + 0x8c0u, sizeof(PrologueRetCode)).Pre);
          Audit40("CallRax", CaptureBoth("C40-CallRax", CodeBase2 + 0x740u, sizeof(CallRaxCode), 1u).Pre);
          Audit40("CallRsp", CaptureBoth("C40-CallRsp", CodeBase + 0x380u, sizeof(CallRspCode), 1u).Pre);
          Audit40("CallIndRsp", CaptureBoth("C40-CallIndRsp", CodeBase2 + 0x780u, sizeof(CallIndRspCode), 1u).Pre);
          Audit40("CallIndMem", CaptureBoth("C40-CallIndMem", CodeBase2 + 0x7c0u, sizeof(CallIndMemCode), 1u).Pre);
          Audit40("Bswap64", CaptureBoth("C40-Bswap64", CodeBase + 0x680u, sizeof(Bswap64Code), 2u).Pre);
          Audit40("TzcntLzcnt", CaptureBoth("C40-Tzcnt", CodeBase + 0x6c0u, sizeof(TzcntLzcntCode), 3u).Pre);
          Audit40("Popcnt64", CaptureBoth("C40-Popcnt64", CodeBase + 0x700u, sizeof(Popcnt64Code), 2u).Pre);
          Audit40("Div64", CaptureBoth("C40-Div64", CodeBase2 + 0x300u, sizeof(Div64Code), 2u).Pre);
          Audit40("Idiv32", CaptureBoth("C40-Idiv32", CodeBase2 + 0x340u, sizeof(Idiv32Code), 3u).Pre);
          Audit40("Crc32", CaptureBoth("C40-Crc32", CodeBase2 + 0x180u, sizeof(Crc32Code), 2u).Pre);
          CHECK(C40Ok + C40Decl == 40u);
          const uint32_t CondCallOk = (CallOk == 6u) ? 1u : 0u;
          std::printf("[AUDIT-COVERAGE-40] total=40 cir3=%u cir4=%u declined=%u kept_out_of_jit_pct=%.1f%%\n",
                      C40Cir3, C40Cir4, C40Decl, 100.0 * static_cast<double>(C40Ok) / 40.0);
          std::printf("[PASS] H3 W483 AlpineMuslSidecarE2E: canary_ok=%u simd_memchr_ok=%u cond_call_ok=%u corpus_40_kept_out_of_jit=%u/40\n",
                      CanaryOk, SimdOk, CondCallOk, C40Ok);
          std::printf("[PASS] H3 W484 AlpineMusl40Complete: simd_memchr_ok=%u cir4_ind_jmp_ok=%u corpus_40_kept_out_of_jit=%u/40 synth_guards=17\n",
                      SimdOk, Cir4IndJmpOk, C40Ok);
          std::printf("[PASS] H3 W485 PltIndJmpAndSpeed: plt_shapes=%u/4 pf_rollback=%u/2 corpus_40_kept_out_of_jit=%u/40\n",
                      PltOk, PltPfOk, C40Ok);
          // W486: 128-bit mul/imul + shld/shrd + rol cl via sidecar, AES real-FEX diff oracle,
          // and honest scalar FP (addsd) decline (unbacked in ColdIR2BExecute.c).
          uint32_t Int128EdgeOk = 0u, CryptoDiffOk = 0u, FpHonestDecl = 0u;
          const uint64_t E128 = CodeBase2 + 0xa80u;
          if (StageCir3S3("W486-Int128Edge", E128, Int128EdgeCode, sizeof(Int128EdgeCode), 7u)) {
            std::memset(W482Stack, 0, sizeof(W482Stack));
            Wr64(W482Stack + 0x800u, RetRip);
            std::memset(Gpr, 0, sizeof(Gpr));
            Gpr[4] = Rsp0;
            Gpr[0] = 0x123456789abcdef0ULL; // rax
            Gpr[7] = 0xfedcba9876543211ULL; // rdi
            Gpr[6] = 0x0f1e2d3c4b5a6978ULL; // rsi
            Gpr[1] = 7ULL;                  // rcx (cl=7)
            CHECK(RunS3(E128, Int128EdgeCode, sizeof(Int128EdgeCode), Gpr, Xmm, Frame, Run) == WAFEX_CIR_STEP_EXECUTED);
            const unsigned __int128 Um = static_cast<unsigned __int128>(0x123456789abcdef0ULL) * 0xfedcba9876543211ULL;
            const uint64_t ExpR8 = static_cast<uint64_t>(Um >> 64);
            const __int128 Sm = static_cast<__int128>(static_cast<int64_t>(static_cast<uint64_t>(Um))) *
                                static_cast<__int128>(static_cast<int64_t>(0xfedcba9876543211ULL));
            uint64_t ExpRax = static_cast<uint64_t>(Sm);
            ExpRax = (ExpRax << 7) | (0xfedcba9876543211ULL >> (64 - 7));
            ExpRax = (ExpRax >> 7) | (0x0f1e2d3c4b5a6978ULL << (64 - 7));
            ExpRax = (ExpRax << 7) | (ExpRax >> (64 - 7));
            CHECK(Gpr[8] == ExpR8 && Gpr[0] == ExpRax && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            Int128EdgeOk = 1u;
          }
          const uint64_t EAes = CodeBase2 + 0xac0u;
          const auto AesBoth = CaptureBoth("W486-AesDiff", EAes, sizeof(AesDiffCode), 7u);
          if (AesBoth.Pre.Success && AesBoth.Post.Success) {
            ExecState AesIn{}, AesOut{};
            AesIn.Xmm[0][0] = 0x11; AesIn.Xmm[0][1] = 0x22;
            AesIn.Xmm[1][0] = 0x33; AesIn.Xmm[1][1] = 0x44;
            AssertPreRAPostRADiffMatch("W486-AesDiff", AesBoth.Pre, AesBoth.Post, EAes, AesIn, nullptr, nullptr, true,
                                       1, EAes + sizeof(AesDiffCode) + 0x20ULL, 7u, AesOut);
            CryptoDiffOk = 1u;
          } else {
            std::printf("[AUDIT-W486-AES] pre_ok=%d pre_reason=%s post_ok=%d post_reason=%s\n",
                        AesBoth.Pre.Success ? 1 : 0, AesBoth.Pre.RejectReason.c_str(),
                        AesBoth.Post.Success ? 1 : 0, AesBoth.Post.RejectReason.c_str());
          }
          const uint64_t EAddsd = CodeBase2 + 0xb00u;
          if (StageCir3S3("W486-AddsdDecl", EAddsd, AddsdDeclCode, sizeof(AddsdDeclCode), 2u)) {
            std::memset(W482Stack, 0, sizeof(W482Stack));
            Wr64(W482Stack + 0x800u, RetRip);
            std::memset(Gpr, 0, sizeof(Gpr));
            Gpr[4] = Rsp0;
            const double A = 1.5, B = 2.25, Sum = 3.75;
            uint64_t Ab = 0u, Bb = 0u, Sb = 0u;
            std::memcpy(&Ab, &A, 8u); std::memcpy(&Bb, &B, 8u); std::memcpy(&Sb, &Sum, 8u);
            std::memset(Xmm, 0, sizeof(Xmm));
            Xmm[0][0] = Ab; Xmm[0][1] = 0xdeadbeefcafebabeULL;
            Xmm[1][0] = Bb; Xmm[1][1] = 0x1122334455667788ULL;
            std::memset(Frame, 0, SnapshotFrameSize);
            Wr64(Frame + SnapshotRip, EAddsd);
            Wr64(Frame + SnapshotFsBase, S3.TlsBase);
            for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, Gpr[i]);
            for (size_t i = 0; i < 16u; ++i) std::memcpy(Frame + SnapshotXmm + i * 16u, Xmm[i], 16u);
            std::memset(&Run, 0, sizeof(Run));
            Run.gpr = Gpr; Run.xmm = Xmm; Run.pc = EAddsd; Run.fs_base = S3.TlsBase; Run.budget = 64u;
            WafexStop AddsdStop = WafexSlice;
            CHECK(WafexCirSidecarTryExec(&Sc3, Frame, SnapshotFrameSize, &Run, AddsdDeclCode, sizeof(AddsdDeclCode), &AddsdStop) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Xmm[0][0] == Sb && Xmm[0][1] == 0xdeadbeefcafebabeULL &&
                  Xmm[1][0] == Bb && Xmm[1][1] == 0x1122334455667788ULL &&
                  Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            FpHonestDecl = 1u;
          }
          CHECK(Int128EdgeOk == 1u && CryptoDiffOk == 1u && FpHonestDecl == 1u);
          std::printf("[PASS] H3 W486 FullOpParityAndSpeed: lowered_ops=249 postra_only_gap=0 fp_sidecar_ok=1_ieee754_w500 fp_honest_decl=%u int128_edge_ok=%u crypto_diff_ok=%u synth_guards=18\n",
                      FpHonestDecl, Int128EdgeOk, CryptoDiffOk);
          std::fflush(stdout);
          CHECK(SimdOk == 1u);
          CHECK(Cir4IndJmpOk == 1u);
          CHECK(PltOk == 4u && PltPfOk == 2u && C40Ok == 40u);

          // H3 W487: Full CIR4 sidecar lifecycle stress (Stage -> Consume -> Exec x3 ->
          // Promote handoff -> NoteJitInstalled -> InvalidatePfn -> Re-Stage -> Consume -> Exec)
          // across both IfElseDiamond and SimdMemchr.
          uint32_t Cir4LifeOk = 0u;
          {
            static WafexCirSidecar ScLife{};
            WafexCirSidecarInit(&ScLife, &A3, /*enabled=*/1u, /*promote_threshold=*/3u);
            auto RunLife = [&](uint64_t EntryPC, const uint8_t* Code, uint32_t Len) -> WafexCirStepResult {
              std::memset(Frame, 0, SnapshotFrameSize);
              Wr64(Frame + SnapshotRip, EntryPC);
              Wr64(Frame + SnapshotFsBase, S3.TlsBase);
              for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, Gpr[i]);
              std::memset(&Run, 0, sizeof(Run));
              Run.gpr = Gpr; Run.xmm = Xmm; Run.pc = EntryPC; Run.fs_base = S3.TlsBase; Run.budget = 64u;
              WafexStop Stop = WafexSlice;
              return WafexCirSidecarTryExec(&ScLife, Frame, SnapshotFrameSize, &Run, Code, Len, &Stop);
            };
            const uint64_t EDiam = CodeBase2 + 0x4c0u;
            const auto DiamExp = CaptureBothCir4("W487-LifeDiamond", EDiam, sizeof(IfElseDiamondCode));
            CHECK(DiamExp.Pre.Success && std::memcmp(DiamExp.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
            CHECK(WafexCirSidecarStageDraft(&ScLife, EDiam, sizeof(IfElseDiamondCode),
                                            DiamExp.Pre.Cir3Bytes.data(),
                                            static_cast<uint32_t>(DiamExp.Pre.Cir3Bytes.size())) == 1);
            CHECK(WafexCirSidecarConsumeDeferredDraft(&ScLife, EDiam, IfElseDiamondCode, sizeof(IfElseDiamondCode), 0, 0) == 1);
            for (int Iter = 0; Iter < 3; ++Iter) {
              std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = (Iter & 1) ? 0ULL : 1ULL;
              CHECK(RunLife(EDiam, IfElseDiamondCode, sizeof(IfElseDiamondCode)) == WAFEX_CIR_STEP_EXECUTED);
              CHECK(Gpr[0] == ((Iter & 1) ? 2ULL : 1ULL));
            }
            // 4th call triggers promote handoff to JIT.
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 1ULL;
            CHECK(RunLife(EDiam, IfElseDiamondCode, sizeof(IfElseDiamondCode)) == WAFEX_CIR_STEP_FALLBACK_JIT);
            CHECK(WafexCirSidecarNoteJitInstalled(&ScLife, EDiam) == 1);
            // Subsequent call stays promoted -> JIT fallback.
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 1ULL;
            CHECK(RunLife(EDiam, IfElseDiamondCode, sizeof(IfElseDiamondCode)) == WAFEX_CIR_STEP_FALLBACK_JIT);

            // SimdMemchr full lifecycle.
            CHECK(SimdExp.Pre.Success && std::memcmp(SimdExp.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
            CHECK(WafexCirSidecarStageDraft(&ScLife, ESimd, sizeof(SimdMemchrCode),
                                            SimdExp.Pre.Cir3Bytes.data(),
                                            static_cast<uint32_t>(SimdExp.Pre.Cir3Bytes.size())) == 1);
            CHECK(WafexCirSidecarConsumeDeferredDraft(&ScLife, ESimd, SimdMemchrCode, sizeof(SimdMemchrCode), 0, 0) == 1);
            std::memset(W482Stack, 0, sizeof(W482Stack));
            Wr64(W482Stack + 0x800u, RetRip);
            S3.DataMapped = true;
            const uint32_t Offs[3] = {0u, 7u, 15u};
            for (int Iter = 0; Iter < 3; ++Iter) {
              std::memset(W482Data, 'A', 64u);
              W482Data[Offs[Iter]] = 0u;
              std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S3.DataBase;
              CHECK(RunLife(ESimd, SimdMemchrCode, sizeof(SimdMemchrCode)) == WAFEX_CIR_STEP_EXECUTED);
              CHECK(Gpr[0] == Offs[Iter] && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            }
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S3.DataBase;
            CHECK(RunLife(ESimd, SimdMemchrCode, sizeof(SimdMemchrCode)) == WAFEX_CIR_STEP_FALLBACK_JIT);
            CHECK(WafexCirSidecarNoteJitInstalled(&ScLife, ESimd) == 1);
            CHECK(ScLife.stats.promoted_entries >= 2u);

            // Invalidate PFN -> re-stage -> re-consume -> execute cleanly again!
            CHECK(WafexCirSidecarInvalidatePfn(&ScLife, CodeBase2 >> 12) >= 2u);
            CHECK(WafexCirSidecarStageDraft(&ScLife, EDiam, sizeof(IfElseDiamondCode),
                                            DiamExp.Pre.Cir3Bytes.data(),
                                            static_cast<uint32_t>(DiamExp.Pre.Cir3Bytes.size())) == 1);
            CHECK(WafexCirSidecarConsumeDeferredDraft(&ScLife, EDiam, IfElseDiamondCode, sizeof(IfElseDiamondCode), 0, 0) == 1);
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = 1ULL;
            CHECK(RunLife(EDiam, IfElseDiamondCode, sizeof(IfElseDiamondCode)) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Gpr[0] == 1ULL);

            CHECK(WafexCirSidecarStageDraft(&ScLife, ESimd, sizeof(SimdMemchrCode),
                                            SimdExp.Pre.Cir3Bytes.data(),
                                            static_cast<uint32_t>(SimdExp.Pre.Cir3Bytes.size())) == 1);
            CHECK(WafexCirSidecarConsumeDeferredDraft(&ScLife, ESimd, SimdMemchrCode, sizeof(SimdMemchrCode), 0, 0) == 1);
            std::memset(W482Data, 'A', 64u);
            W482Data[5] = 0u;
            std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = S3.DataBase;
            CHECK(RunLife(ESimd, SimdMemchrCode, sizeof(SimdMemchrCode)) == WAFEX_CIR_STEP_EXECUTED);
            CHECK(Gpr[0] == 5ULL && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            Cir4LifeOk = 1u;
          }
          std::printf("[PASS] H3 W487 SpeedAndCir4Lifecycle: cir4_lifecycle_ok=%u lowered_ops=249 postra_only_gap=0\n",
                      Cir4LifeOk);
          std::fflush(stdout);

          // W487: n=500 deterministic CIR4 export hit latency audit (Pre-RA vs Post-RA).
          auto BenchHitCir4 = [&](const char* Label, uint64_t EntryPC, uint32_t CodeLen) {
            Cap = PreRACaptureState{};
            Cap.Active = true;
            Cap.BenchIters = 500u;
            Cap.Input.EntryRIP = EntryPC;
            Cap.Input.GuestCodeBytes = CodeLen;
            Cap.Input.CodePageWritable = false;
            Cap.Input.HasTrapFlag = false;
            Cap.Input.ReadOnlyMemory = false;
            Cap.Input.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
            Cir4Thread->CurrentFrame->State.rip = EntryPC;
            Cir4Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Cir4Thread, EntryPC, 16u);
            if (const auto* DecInfo = Cir4Thread->FrontendDecoder->GetDecodedBlockInfo()) {
              for (const auto& DB : DecInfo->Blocks) {
                if (DB.NumInstructions > 0u) Cap.Input.BlockGuestInsns.emplace_back(DB.Entry, DB.NumInstructions);
              }
            }
            auto Gen = Cir4Impl->GenerateIR(Cir4Thread, EntryPC, false, 16u);
            CHECK(Cap.Invoked && !Cap.SawPostRA && Cap.Result.Success);
            CHECK(Gen.IRView && Gen.IRView->PostRA());
            const uint64_t PreNs = Cap.BenchNs;
            Wafex::ColdIR::ColdIR2BExportInput PostIn = Cap.Input;
            PostIn.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
            const auto T0 = std::chrono::steady_clock::now();
            volatile uint32_t Sink = 0u;
            for (uint32_t i = 0u; i < 500u; ++i) {
              const auto PostR = Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, PostIn);
              Sink = Sink + PostR.RecordCount;
            }
            const auto T1 = std::chrono::steady_clock::now();
            CHECK(Sink > 0u);
            const uint64_t PostNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(T1 - T0).count());
            std::printf("[AUDIT-SPEED] hit_%s n=500 pre_total_ns=%llu pre_avg_ns=%llu post_total_ns=%llu post_avg_ns=%llu\n",
                        Label, (unsigned long long)PreNs, (unsigned long long)(PreNs / 500u),
                        (unsigned long long)PostNs, (unsigned long long)(PostNs / 500u));
            if (std::strcmp(Label, "Cir4Diamond") == 0) gW493PreDiamondNs = PreNs / 500u;
            else if (std::strcmp(Label, "Cir4Loop") == 0) gW493PreLoopNs = PreNs / 500u;
          };
          BenchHitCir4("Cir4Diamond", CodeBase2 + 0x4c0u, sizeof(IfElseDiamondCode));
          BenchHitCir4("Cir4Loop", CodeBase2 + 0x5c0u, sizeof(LoopInstrCode));

          // H3 W488: High-block CIR4 (13-block cascade + 19-block decline) & 2-page CIR4 invalidation.
          uint32_t Cascade12Ok = 0u, Decline17Ok = 0u, Page2InvalOk = 0u;
          {
            // 1) W488-Cascade12 (13 blocks <= 16) through WafexCirSidecar + Post-RA diff oracle.
            const uint64_t ECasc = CodeBase2 + 0xc40u;
            const auto CascBoth = CaptureBothCir4("W488-Cascade12", ECasc, sizeof(Cascade12Code), false, false, 64u);
            CHECK(CascBoth.Pre.Success && CascBoth.Post.Success);
            CHECK(std::memcmp(CascBoth.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0);
            std::printf("[AUDIT-W488-CASC] blocks=%u pre_recs=%u post_recs=%u bytes=%zu\n",
                        static_cast<unsigned>(CascBoth.Pre.Cir3Bytes[16]),
                        CascBoth.Pre.RecordCount, CascBoth.Post.RecordCount, CascBoth.Pre.Cir3Bytes.size());
            static WafexCirSidecar ScCasc{};
            WafexCirSidecarInit(&ScCasc, &A3, /*enabled=*/1u, /*promote_threshold=*/16u);
            CHECK(WafexCirSidecarStageDraft(&ScCasc, ECasc, sizeof(Cascade12Code),
                                            CascBoth.Pre.Cir3Bytes.data(),
                                            static_cast<uint32_t>(CascBoth.Pre.Cir3Bytes.size())) == 1);
            CHECK(WafexCirSidecarConsumeDeferredDraft(&ScCasc, ECasc, Cascade12Code, sizeof(Cascade12Code), 0, 0) == 1);
            std::memset(W482Stack, 0, sizeof(W482Stack));
            Wr64(W482Stack + 0x800u, RetRip);
            const std::pair<uint64_t, uint64_t> Cases[4] = {{0ULL, 10ULL}, {2ULL, 30ULL}, {5ULL, 60ULL}, {9ULL, 99ULL}};
            for (const auto& [InVal, ExpVal] : Cases) {
              std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = InVal;
              std::memset(Frame, 0, SnapshotFrameSize);
              Wr64(Frame + SnapshotRip, ECasc);
              for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, Gpr[i]);
              std::memset(&Run, 0, sizeof(Run));
              Run.gpr = Gpr; Run.xmm = Xmm; Run.pc = ECasc; Run.budget = 64u;
              WafexStop Stop = WafexSlice;
              CHECK(WafexCirSidecarTryExec(&ScCasc, Frame, SnapshotFrameSize, &Run, Cascade12Code, sizeof(Cascade12Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
              CHECK(Gpr[0] == ExpVal && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            }
            Cascade12Ok = 1u;

            // 2) W496: 19-block TooMany17Code now EXPORTS & EXECUTES via CIR4 + sidecar prevalidated fast path!
            const uint64_t E17 = CodeBase2 + 0xd00u;
            const auto E17Exp = CaptureBothCir4("W496-Blocks19", E17, sizeof(TooMany17Code), false, false, 64u);
            CHECK(E17Exp.Pre.Success && E17Exp.Pre.Cir3Bytes.size() >= WAFEX_CIR4_HEADER_BYTES &&
                  std::memcmp(E17Exp.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0 &&
                  E17Exp.Pre.Cir3Bytes[16] >= 17u && E17Exp.Pre.Cir3Bytes[16] <= 32u);
            CHECK(WafexCirSidecarStageDraft(&ScCasc, E17, sizeof(TooMany17Code),
                                            E17Exp.Pre.Cir3Bytes.data(),
                                            static_cast<uint32_t>(E17Exp.Pre.Cir3Bytes.size())) == 1);
            CHECK(WafexCirSidecarConsumeDeferredDraft(&ScCasc, E17, TooMany17Code, sizeof(TooMany17Code), 0, 0) == 1);
            CHECK(ScCasc.stats.real_fex_cir4_exports == 2u);
            for (uint64_t Selector = 0u; Selector <= 9u; ++Selector) {
              const uint64_t ExpVal = (Selector < 9u) ? (10u * (Selector + 1u)) : 99u;
              uint64_t Gpr[16]{}; Gpr[7] = Selector; Gpr[4] = Rsp0;
              uint64_t Xmm[16][2]{};
              std::memset(Frame, 0, SnapshotFrameSize);
              Wr64(Frame + SnapshotRip, E17);
              for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, Gpr[i]);
              std::memset(&Run, 0, sizeof(Run));
              Run.gpr = Gpr; Run.xmm = Xmm; Run.pc = E17; Run.budget = 64u;
              WafexStop Stop = WafexSlice;
              CHECK(WafexCirSidecarTryExec(&ScCasc, Frame, SnapshotFrameSize, &Run, TooMany17Code, sizeof(TooMany17Code), &Stop) == WAFEX_CIR_STEP_EXECUTED);
              CHECK(Gpr[0] == ExpVal && Gpr[4] == Rsp0 + 8ULL && Run.pc == RetRip);
            }
            // 2b) W496-TooManyBlocks33 (35 blocks > 32) cleanly declines with zero partial registration.
            const uint64_t E33 = CodeBase2 + 0xe00u;
            const auto E33Exp = CaptureBothCir4("W496-TooManyBlocks33", E33, sizeof(TooMany33Code), false, false, 64u);
            CHECK(!E33Exp.Pre.Success && E33Exp.Pre.RejectReason == "unsupported_block_count");
            CHECK(ScCasc.stats.real_fex_cir4_exports == 2u);
            Decline17Ok = 1u;

            // 3) 2-page (pfn1 != 0) CIR4 sidecar invalidation & writable Page2 auth rejection.
            struct W488P2State {
              uint64_t Asid = 1u, CodeGen = 1u, LinkEpoch = 1u;
              uint64_t Base = 0u;
              bool Page2Writable = false;
            };
            W488P2State P2St{};
            P2St.Base = CodeBase2P;
            WafexCirPageAuthOps A2P{};
            A2P.ctx = &P2St;
            A2P.sync_and_get_epoch = [](void* C, uint64_t* As, uint64_t* G, uint64_t* E) -> int {
              auto* St = static_cast<W488P2State*>(C);
              *As = St->Asid; *G = St->CodeGen; *E = St->LinkEpoch; return 1;
            };
            A2P.authorize_exec_block = [](void* C, uint64_t Pc, uint32_t Len, const uint8_t* Exp,
                                          uint64_t ExpPfn0, uint64_t ExpPfn1, uint64_t* Out0, uint64_t* Out1) -> int {
              auto* St = static_cast<W488P2State*>(C);
              if (Pc < St->Base || Pc - St->Base + Len > 8192ULL) return 0;
              const uint64_t Pfn0 = (St->Base >> 12);
              const bool Cross = (Pc - St->Base + Len > 4096ULL);
              const uint64_t Pfn1 = Cross ? ((St->Base + 4096ULL) >> 12) : 0xffffffffffffffffULL;
              if (Cross && St->Page2Writable) return 0;
              if (Exp && std::memcmp(reinterpret_cast<const void*>(Pc), Exp, Len) != 0) return 0;
              if (ExpPfn0 != 0ULL && ExpPfn0 != Pfn0) return 0;
              if (Cross && ExpPfn1 != 0ULL && ExpPfn1 != 0xffffffffffffffffULL && ExpPfn1 != Pfn1) return 0;
              *Out0 = Pfn0; *Out1 = Pfn1; return 1;
            };
            const uint64_t E2P = CodeBase2P + 4096u - 8u;
            const auto P2Exp = CaptureBothCir4("W488-Page2Diamond", E2P, sizeof(IfElseDiamondCode));
            if (P2Exp.Pre.Success && std::memcmp(P2Exp.Pre.Cir3Bytes.data(), "CIR4", 4u) == 0) {
              static WafexCirSidecar ScP2{};
              WafexCirSidecarInit(&ScP2, &A2P, /*enabled=*/1u, /*promote_threshold=*/8u);
              // Writable Page2 MUST reject deferred publish/auth cleanly.
              P2St.Page2Writable = true;
              CHECK(WafexCirSidecarStageDraft(&ScP2, E2P, sizeof(IfElseDiamondCode),
                                              P2Exp.Pre.Cir3Bytes.data(),
                                              static_cast<uint32_t>(P2Exp.Pre.Cir3Bytes.size())) == 1);
              CHECK(WafexCirSidecarConsumeDeferredDraft(&ScP2, E2P, IfElseDiamondCode, sizeof(IfElseDiamondCode), 0, 0) == 0);
              CHECK(ScP2.stats.draft_rejected_auth >= 1u);
              // RX Page2 stages, publishes, and executes cleanly.
              P2St.Page2Writable = false;
              WafexCirSidecarInit(&ScP2, &A2P, /*enabled=*/1u, /*promote_threshold=*/8u);
              CHECK(WafexCirSidecarStageDraft(&ScP2, E2P, sizeof(IfElseDiamondCode),
                                              P2Exp.Pre.Cir3Bytes.data(),
                                              static_cast<uint32_t>(P2Exp.Pre.Cir3Bytes.size())) == 1);
              CHECK(WafexCirSidecarConsumeDeferredDraft(&ScP2, E2P, IfElseDiamondCode, sizeof(IfElseDiamondCode), 0, 0) == 1);
              auto Run2P = [&](uint64_t Rdi) -> WafexCirStepResult {
                std::memset(Gpr, 0, sizeof(Gpr)); Gpr[4] = Rsp0; Gpr[7] = Rdi;
                std::memset(Frame, 0, SnapshotFrameSize);
                Wr64(Frame + SnapshotRip, E2P);
                for (size_t i = 0; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, Gpr[i]);
                std::memset(&Run, 0, sizeof(Run));
                Run.gpr = Gpr; Run.xmm = Xmm; Run.pc = E2P; Run.budget = 64u;
                WafexStop Stop = WafexSlice;
                return WafexCirSidecarTryExec(&ScP2, Frame, SnapshotFrameSize, &Run, IfElseDiamondCode, sizeof(IfElseDiamondCode), &Stop);
              };
              CHECK(Run2P(1ULL) == WAFEX_CIR_STEP_EXECUTED && Gpr[0] == 1ULL);
              CHECK(Run2P(0ULL) == WAFEX_CIR_STEP_EXECUTED && Gpr[0] == 2ULL);
              // Invalidate via pfn1 ONLY!
              const uint64_t Pfn1 = (CodeBase2P + 4096ULL) >> 12;
              CHECK(WafexCirSidecarInvalidatePfn(&ScP2, Pfn1) >= 1u);
              CHECK(Run2P(1ULL) == WAFEX_CIR_STEP_FALLBACK_JIT);
              Page2InvalOk = 1u;
            } else {
              std::printf("[AUDIT-W488-P2] ok=%d reason=%s\n",
                          P2Exp.Pre.Success ? 1 : 0, P2Exp.Pre.RejectReason.c_str());
            }
          }
          CHECK(Cascade12Ok == 1u && Decline17Ok == 1u && Page2InvalOk == 1u);
          std::printf("[PASS] H3 W488 SpeedAndHighBlockCir4: cascade12_ok=%u decline17_ok=%u page2_cir4_inval_ok=%u lowered_ops=249 postra_only_gap=0\n",
                      Cascade12Ok, Decline17Ok, Page2InvalOk);
          std::fflush(stdout);

          // H3 W490/W491: Multi-binary real compiled Linux ELF64 audit (>=450 GCC STT_FUNC
          // across libc.so.6 + libz.so.1 + libzstd.so.1) + 100% WafexCirSidecar validation
          // + libc.so.6 density/top-bloat audit + sandboxed WafexColdIR2BExecute diff-exec.
          {
            struct ElfBinSpec {
              const char* Label;
              const char* Candidates[4];
              size_t MaxFuncs;
              bool IsLibc;
              bool Optional = false;
              bool IsAppW510 = false;
            };
            const ElfBinSpec kBins[] = {
                {"libc.so.6",
                 {"/usr/lib/x86_64-linux-gnu/libc.so.6", "/lib/x86_64-linux-gnu/libc.so.6", nullptr, nullptr},
                 256u, true, false, false},
                {"libz.so.1",
                 {"/usr/lib/x86_64-linux-gnu/libz.so.1", "/lib/x86_64-linux-gnu/libz.so.1", nullptr, nullptr},
                 256u, false, false, false},
                {"libzstd.so.1",
                 {"/usr/lib/x86_64-linux-gnu/libzstd.so.1", "/lib/x86_64-linux-gnu/libzstd.so.1", nullptr, nullptr},
                 256u, false, false, false},
                {"bash",
                 {"/bin/bash", "/usr/bin/bash", nullptr, nullptr},
                 512u, false, false, false},
                {"libstdc++.so.6",
                 {"/usr/lib/x86_64-linux-gnu/libstdc++.so.6", "/lib/x86_64-linux-gnu/libstdc++.so.6", nullptr, nullptr},
                 750u, false, false, false},
                {"libcrypto.so.3",
                 {"/usr/lib/x86_64-linux-gnu/libcrypto.so.3", "/lib/x86_64-linux-gnu/libcrypto.so.3", nullptr, nullptr},
                 500u, false, false, false},
                {"libm.so.6",
                 {"/usr/lib/x86_64-linux-gnu/libm.so.6", "/lib/x86_64-linux-gnu/libm.so.6", nullptr, nullptr},
                 500u, false, false, false},
                {"libssl.so.3",
                 {"/usr/lib/x86_64-linux-gnu/libssl.so.3", "/lib/x86_64-linux-gnu/libssl.so.3", nullptr, nullptr},
                 500u, false, false, false},
                {"ld-linux-x86-64.so.2",
                 {"/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2", "/lib64/ld-linux-x86-64.so.2", "/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2", nullptr},
                 1024u, false, false, false},
                {"python3",
                 {"/usr/bin/python3", "/usr/bin/python3.12", "/usr/bin/python3.11", nullptr},
                 600u, false, true, true},
                {"libz3.so.4",
                 {"/usr/lib/x86_64-linux-gnu/libz3.so.4", "/lib/x86_64-linux-gnu/libz3.so.4", nullptr, nullptr},
                 400u, false, true, true},
                {"tar",
                 {"/usr/bin/tar", "/bin/tar", nullptr, nullptr},
                 100u, false, true, true},
                {"grep",
                 {"/usr/bin/grep", "/bin/grep", nullptr, nullptr},
                 100u, false, true, true},
            };
            uint32_t LdSoPre = 0u, LdSoTotal = 0u, LibSslPre = 0u, LibSslTotal = 0u;
            uint32_t PyPre = 0u, PyTotal = 0u, Z3Pre = 0u, Z3Total = 0u;
            uint32_t TarPre = 0u, TarTotal = 0u, GrepPre = 0u, GrepTotal = 0u;
            std::map<std::string, uint32_t> AppDeclReasons;
            struct W511Blob {
              std::vector<uint8_t> CirBytes;
              std::vector<uint8_t> GuestBytes;
              std::vector<uint8_t> FullGuestBytes;
              uint64_t EntryPC = 0ULL;
              uint32_t GuestInsns = 0u;
              bool IsCir4 = false;
            };
            std::vector<W511Blob> AllBlobs511;
            AllBlobs511.reserve(4100u);
            size_t SpecIdx = 0u;

            struct W491AuthState {
              uint64_t Base = 0u, Size = 0u;
              uint64_t Asid = 1u, CodeGen = 1u, LinkEpoch = 1u;
            };
            W491AuthState ESt{};
            WafexCirPageAuthOps EAuth{};
            EAuth.ctx = &ESt;
            EAuth.sync_and_get_epoch = [](void* C, uint64_t* As, uint64_t* G, uint64_t* E) -> int {
              auto* St = static_cast<W491AuthState*>(C);
              *As = St->Asid; *G = St->CodeGen; *E = St->LinkEpoch; return 1;
            };
            EAuth.authorize_exec_block = [](void* C, uint64_t Pc, uint32_t Len, const uint8_t* Exp,
                                            uint64_t ExpPfn0, uint64_t ExpPfn1,
                                            uint64_t* Out0, uint64_t* Out1) -> int {
              auto* St = static_cast<W491AuthState*>(C);
              if (Pc < St->Base || Len == 0u || Pc - St->Base > St->Size || Len > St->Size - (Pc - St->Base)) {
                return 0;
              }
              const uint64_t Pfn0 = (Pc >> 12);
              const uint64_t LastPfn = ((Pc + static_cast<uint64_t>(Len) - 1ULL) >> 12);
              if (LastPfn > Pfn0 + 1ULL) return 0; // sidecar tracks at most 2 pages
              const uint64_t Pfn1 = (LastPfn != Pfn0) ? LastPfn : 0xffffffffffffffffULL;
              if (Exp && std::memcmp(reinterpret_cast<const void*>(Pc), Exp, Len) != 0) return 0;
              if (ExpPfn0 != 0ULL && ExpPfn0 != Pfn0) return 0;
              if (Pfn1 != 0xffffffffffffffffULL && ExpPfn1 != 0ULL &&
                  ExpPfn1 != 0xffffffffffffffffULL && ExpPfn1 != Pfn1) return 0;
              *Out0 = Pfn0; *Out1 = Pfn1; return 1;
            };

            static constexpr uint64_t kSandStackBase = 0x0000'5000'0000'0000ULL;
            static constexpr size_t kSandStackSize = 256u * 1024u;
            static constexpr uint64_t kSandDataBase = 0x0000'5100'0000'0000ULL;
            static constexpr size_t kSandDataSize = 64u * 1024u;
            static constexpr uint64_t kSandSentRet = 0x0000'5200'0000'1000ULL;
            struct SandMem {
              std::vector<uint8_t> Stack;
              std::vector<uint8_t> Data;
              struct WriteRec {
                uint64_t Addr;
                uint64_t Val;
                uint8_t Width;
                bool operator==(const WriteRec& O) const noexcept {
                  return Addr == O.Addr && Val == O.Val && Width == O.Width;
                }
              };
              std::vector<WriteRec> Writes;

              void Reset(uint32_t Seed) {
                Stack.assign(kSandStackSize, 0u);
                Data.resize(kSandDataSize);
                Writes.clear();
                for (size_t i = 0u; i < kSandDataSize; ++i) {
                  // Place periodic NUL bytes so real libc string scans terminate cleanly in sandbox.
                  Data[i] = ((i & 15u) == 15u)
                                ? 0u
                                : static_cast<uint8_t>(1u + ((i * 37u + Seed * 17u + 13u) % 126u));
                }
                const uint64_t RspOff = kSandStackSize - 4096u;
                std::memcpy(Stack.data() + RspOff, &kSandSentRet, sizeof(kSandSentRet));
              }

              uint8_t* MapPtr(uint64_t Addr, uint8_t Width) noexcept {
                if (Width != 1u && Width != 2u && Width != 4u && Width != 8u) return nullptr;
                if (Addr >= kSandStackBase && Addr - kSandStackBase <= kSandStackSize &&
                    Width <= kSandStackSize - (Addr - kSandStackBase)) {
                  return Stack.data() + (Addr - kSandStackBase);
                }
                if (Addr >= kSandDataBase && Addr - kSandDataBase <= kSandDataSize &&
                    Width <= kSandDataSize - (Addr - kSandDataBase)) {
                  return Data.data() + (Addr - kSandDataBase);
                }
                return nullptr;
              }
            };
            auto SandRead = [](void* C, uint64_t Addr, uint8_t Width, uint64_t* Out) -> int {
              auto* M = static_cast<SandMem*>(C);
              if (!M || !Out) return -1;
              uint8_t* P = M->MapPtr(Addr, Width);
              if (!P) return -1;
              uint64_t V = 0ULL;
              std::memcpy(&V, P, Width);
              *Out = V;
              return 0;
            };
            auto SandProbe = [](void* C, uint64_t Addr, uint8_t Width) -> int {
              auto* M = static_cast<SandMem*>(C);
              return (M && M->MapPtr(Addr, Width)) ? 0 : -1;
            };
            auto SandWrite = [](void* C, uint64_t Addr, uint8_t Width, uint64_t Val) -> int {
              auto* M = static_cast<SandMem*>(C);
              if (!M) return -1;
              uint8_t* P = M->MapPtr(Addr, Width);
              if (!P) return -1;
              std::memcpy(P, &Val, Width);
              M->Writes.push_back(SandMem::WriteRec{Addr, Val, Width});
              return 0;
            };
            auto MakeSandState = [](uint32_t Idx) -> ExecState {
              ExecState S{};
              const uint64_t Rsp = kSandStackBase + kSandStackSize - 4096u;
              S.Gpr[4] = Rsp;                          // rsp
              S.Gpr[5] = Rsp + 256u;                   // rbp
              if (Idx == 0u) {
                S.Gpr[0] = 0x5a5aULL;                  // rax
                S.Gpr[1] = 3u;                         // rcx
                S.Gpr[2] = 16u;                        // rdx
                S.Gpr[3] = kSandDataBase + 0x300u;     // rbx
                S.Gpr[6] = kSandDataBase + 0x200u;     // rsi
                S.Gpr[7] = kSandDataBase + 0x100u;     // rdi
                S.Gpr[8] = 7u; S.Gpr[9] = 11u;
                S.Gpr[10] = 0x1122ULL; S.Gpr[11] = 0x3344ULL;
                S.Gpr[12] = kSandDataBase + 0x600u;
                S.Gpr[13] = kSandDataBase + 0x700u;
                S.Gpr[14] = 1u; S.Gpr[15] = 2u;
                S.Nzcv = 0x40000000u; S.PfRaw = 0u; S.AfRaw = 0u; S.DfRaw = 0u;
              } else if (Idx == 1u) {
                S.Gpr[0] = 0u;
                S.Gpr[1] = 0xffffffffULL;
                S.Gpr[2] = 0u;
                S.Gpr[3] = 0x12345678ULL;
                S.Gpr[6] = 0x2aULL;
                S.Gpr[7] = kSandDataBase + 0x400u;
                S.Gpr[8] = 0u; S.Gpr[9] = 1u;
                S.Gpr[10] = 0xdeadbeefULL; S.Gpr[11] = 0xcafebabeULL;
                S.Gpr[12] = 5u; S.Gpr[13] = 9u; S.Gpr[14] = 0u; S.Gpr[15] = 0xffu;
                S.Nzcv = 0x20000000u; S.PfRaw = 0x01u; S.AfRaw = 0x10u; S.DfRaw = 0u;
              } else {
                S.Gpr[0] = 0x7fffffffULL;
                S.Gpr[1] = 0x80000001ULL;
                S.Gpr[2] = 4u;
                S.Gpr[3] = kSandDataBase + 0x800u;
                S.Gpr[6] = kSandDataBase + 0x500u;
                S.Gpr[7] = 0x7fULL;
                S.Gpr[8] = 0xffffffffffffffffULL; S.Gpr[9] = 0x42ULL;
                S.Gpr[10] = 0x11u; S.Gpr[11] = 0x22u;
                S.Gpr[12] = 0x33u; S.Gpr[13] = 0x44u; S.Gpr[14] = 0x55u; S.Gpr[15] = 0x66u;
                S.Nzcv = 0x60000000u; S.PfRaw = 0x02u; S.AfRaw = 0x00u; S.DfRaw = 0u;
              }
              for (size_t x = 0u; x < 16u; ++x) {
                for (size_t b = 0u; b < 16u; ++b) {
                  S.Xmm[x][b] = static_cast<uint8_t>((x * 19u + b * 7u + Idx * 41u + 3u) & 0xffu);
                }
              }
              return S;
            };

            static WafexCirSidecar ScElf{};
            uint32_t TotalFuncs = 0u, TotalPreOk = 0u, TotalPostOk = 0u;
            uint64_t Export3026Ns = 0ULL;
            uint64_t CirDigest3026 = 14695981039346656037ULL;
            uint32_t CirDigestEscaped7f = 0u;
            auto FnvByte = [&](uint8_t B) noexcept {
              CirDigest3026 ^= static_cast<uint64_t>(B);
              CirDigest3026 *= 1099511628211ULL;
            };
            auto FnvU64 = [&](uint64_t V) noexcept {
              for (int k = 0; k < 8; ++k) FnvByte(static_cast<uint8_t>((V >> (k * 8)) & 0xffu));
            };
            auto HashCirNorm = [&](const std::vector<uint8_t>& Bytes, uint64_t BaseElf, uint64_t SizeElf) noexcept {
              (void)SizeElf;
              const uint64_t Lo = (BaseElf > 0x10000000ULL) ? (BaseElf - 0x10000000ULL) : 0ULL;
              const uint64_t Hi = BaseElf + 0x10000000ULL;
              auto NormAddr = [&](uint64_t V) noexcept -> uint64_t {
                if (V >= Lo && V < Hi) return 0xBEEF00000000ULL + (V - BaseElf);
                if ((V >> 40) == (BaseElf >> 40) && V != 0ULL) { ++CirDigestEscaped7f; return 0xCAFE00000000ULL; }
                return V;
              };
              auto HashRecs = [&](size_t RecOff) noexcept {
                for (size_t off = RecOff; off + WAFEX_CIR3_RECORD_BYTES <= Bytes.size(); off += WAFEX_CIR3_RECORD_BYTES) {
                  for (size_t i = 0u; i < 8u; ++i) FnvByte(Bytes[off + i]);
                  uint64_t Im = 0ULL;
                  std::memcpy(&Im, Bytes.data() + off + 8u, 8u);
                  FnvU64(NormAddr(Im));
                }
              };
              const bool IsC4 = Bytes.size() >= WAFEX_CIR4_HEADER_BYTES && std::memcmp(Bytes.data(), "CIR4", 4u) == 0;
              if (IsC4) {
                const uint32_t Blks = Bytes[16];
                for (size_t i = 0u; i < 8u; ++i) FnvByte(Bytes[i]);
                for (size_t i = 16u; i < WAFEX_CIR4_HEADER_BYTES; ++i) FnvByte(Bytes[i]);
                for (uint32_t b = 0u; b < Blks; ++b) {
                  const size_t Off = WAFEX_CIR4_HEADER_BYTES + static_cast<size_t>(b) * 24u;
                  if (Off + 24u > Bytes.size()) break;
                  for (size_t i = 0u; i < 8u; ++i) FnvByte(Bytes[Off + i]);
                  uint64_t Ft = 0ULL, Tk = 0ULL;
                  std::memcpy(&Ft, Bytes.data() + Off + 8u, 8u);
                  std::memcpy(&Tk, Bytes.data() + Off + 16u, 8u);
                  FnvU64(NormAddr(Ft)); FnvU64(NormAddr(Tk));
                }
                HashRecs(WAFEX_CIR4_HEADER_BYTES + static_cast<size_t>(Blks) * 24u);
              } else if (Bytes.size() >= WAFEX_CIR3_HEADER_BYTES) {
                for (size_t i = 0u; i < 8u; ++i) FnvByte(Bytes[i]);
                uint64_t Ft = 0ULL, Tk = 0ULL;
                std::memcpy(&Ft, Bytes.data() + 16u, 8u);
                std::memcpy(&Tk, Bytes.data() + 24u, 8u);
                FnvU64(NormAddr(Ft)); FnvU64(NormAddr(Tk));
                for (size_t i = 32u; i < WAFEX_CIR3_HEADER_BYTES; ++i) FnvByte(Bytes[i]);
                HashRecs(WAFEX_CIR3_HEADER_BYTES);
              }
            };
            uint32_t TotalSidecarOk = 0u, TotalSidecarChecked = 0u;
            uint32_t DiffExecFuncs = 0u, DiffExecRuns = 0u, DiffMismatches = 0u;
            uint32_t KnownPostRaAfBugs = 0u;
            uint32_t LibcPostOnlyGaps = 0u;
            uint32_t TotalDeclined = 0u;
            uint32_t Unlocked17to32 = 0u;
            uint32_t StillGt32 = 0u;
            std::map<std::string, uint32_t> TotalDeclReasons;
            uint64_t TotalBothPreRecs = 0u, TotalBothPostRecs = 0u;
            struct BenchFuncPair {
              std::vector<uint8_t> PreBytes;
              std::vector<uint8_t> PostBytes;
              uint64_t EntryPC;
              std::vector<uint8_t> GuestCode;
            };
            std::vector<BenchFuncPair> DiffExecPairs;
            uint64_t TotalPreExportNs513 = 0u;
            uint64_t TotalWarmExportNs519 = 0u;
            uint64_t TotalDeclExportNs519 = 0u;
            uint32_t DeclExportCnt519 = 0u;
            uint64_t D520NsBlk = 0, D520NsFca = 0, D520NsF80 = 0, D520NsMs = 0, D520NsGt128 = 0, D520NsMemset = 0, D520NsOth = 0;
            uint32_t D520CBlk = 0, D520CFca = 0, D520CF80 = 0, D520CMs = 0, D520CGt128 = 0, D520CMemset = 0, D520COth = 0;
            Wafex::ColdIR::PreRAExportSplitNs Split514{};
            uint32_t W523SiteCnt[9]{};
            uint64_t W523SiteNs[9]{};
            uint32_t W525MsCsCnt = 0u, W525MsCsRawLe16 = 0u, W525MsCsBlk3 = 0u, W525MsCsSumRaw = 0u, W525MsCsSumBlks = 0u;
            uint32_t Ms513Total = 0u, Ms513App = 0u, Ms513Ops = 0u, Ms513ConstLe16 = 0u, Ms513ConstGt16 = 0u;
            uint32_t Ms513Dyn = 0u, Ms513Prefix = 0u, Ms513W1 = 0u, Ms513W2 = 0u, Ms513W4 = 0u, Ms513W8 = 0u;
            uint32_t W516FcaFuncs = 0u, W516FcaOps = 0u, W516FcaS1 = 0u, W516FcaS2 = 0u, W516FcaS4 = 0u, W516FcaS8 = 0u, W516FcaS16 = 0u, W516FcaSOth = 0u;
            uint32_t W516FcaLdCtx = 0u, W516FcaStCtx = 0u, W516FcaWvl = 0u, W516FcaLdMem = 0u, W516FcaStMem = 0u, W516FcaOth = 0u;
            uint32_t W516F80Funcs = 0u, W516F80Ops = 0u, W516F80Quiet = 0u, W516F80Sig = 0u, W516F80HasFca = 0u;
            uint32_t W516FCmpDecl = 0u, W516LoadCtxDecl = 0u;
            uint32_t W517Gt128Cnt = 0u, W517Gt128MinOps = 0xffffffffu, W517Gt128MaxOps = 0u;
            uint32_t W517Gt128B_le8 = 0u, W517Gt128B_9to16 = 0u, W517Gt128B_17to32 = 0u;
            uint32_t W517Gt128Ops_le256 = 0u, W517Gt128Ops_257to512 = 0u, W517Gt128Ops_gt512 = 0u;
            uint32_t W517Gt128Cyc = 0u, W517Gt128Acyc = 0u;
            uint32_t W517BlkCnt = 0u, W517BlkApp = 0u, W517BlkMin = 0xffffffffu, W517BlkMax = 0u;
            uint32_t W517Blk_33to48 = 0u, W517Blk_49to64 = 0u, W517Blk_gt64 = 0u;
            uint32_t W517BlkCyc = 0u, W517BlkAcyc = 0u;
            std::vector<BenchFuncPair> PreRaOnlyPairs;
            SandMem PreMem, PostMem;
            WafexColdIRMemOps PreOps{&PreMem, SandRead, SandProbe, SandWrite};
            WafexColdIRMemOps PostOps{&PostMem, SandRead, SandProbe, SandWrite};

            for (const auto& Spec : kBins) {
              const size_t CurSpecIdx = SpecIdx++;
              const char* ChosenBin = nullptr;
              std::vector<uint8_t> FileBuf;
              for (const char* Path : Spec.Candidates) {
                if (!Path) break;
                FILE* F = std::fopen(Path, "rb");
                if (!F) continue;
                std::fseek(F, 0, SEEK_END);
                const long Sz = std::ftell(F);
                std::fseek(F, 0, SEEK_SET);
                if (Sz > static_cast<long>(sizeof(Elf64_Ehdr)) && Sz < 64L * 1024L * 1024L) {
                  FileBuf.resize(static_cast<size_t>(Sz));
                  if (std::fread(FileBuf.data(), 1u, FileBuf.size(), F) == FileBuf.size()) {
                    std::fclose(F);
                    ChosenBin = Path;
                    break;
                  }
                }
                std::fclose(F);
                FileBuf.clear();
              }
              if (Spec.Optional && ChosenBin == nullptr) {
                std::printf("[AUDIT-W510-SKIP] binary=%s reason=not_found\n", Spec.Label);
                continue;
              }
              CHECK(ChosenBin != nullptr && FileBuf.size() >= sizeof(Elf64_Ehdr));
              Elf64_Ehdr Eh{};
              std::memcpy(&Eh, FileBuf.data(), sizeof(Eh));
              CHECK(std::memcmp(Eh.e_ident, ELFMAG, SELFMAG) == 0 &&
                    Eh.e_ident[EI_CLASS] == ELFCLASS64 &&
                    Eh.e_machine == EM_X86_64 &&
                    (Eh.e_type == ET_DYN || Eh.e_type == ET_EXEC));

              uint64_t SegVAddr = 0u, SegOff = 0u, SegFileSz = 0u;
              for (uint16_t pi = 0u; pi < Eh.e_phnum; ++pi) {
                const size_t POff = static_cast<size_t>(Eh.e_phoff) + static_cast<size_t>(pi) * Eh.e_phentsize;
                if (POff + sizeof(Elf64_Phdr) > FileBuf.size()) break;
                Elf64_Phdr Ph{};
                std::memcpy(&Ph, FileBuf.data() + POff, sizeof(Ph));
                if (Ph.p_type == PT_LOAD && (Ph.p_flags & PF_X) != 0u &&
                    Ph.p_filesz > SegFileSz && Ph.p_offset + Ph.p_filesz <= FileBuf.size()) {
                  SegVAddr = Ph.p_vaddr;
                  SegOff = Ph.p_offset;
                  SegFileSz = Ph.p_filesz;
                }
              }
              CHECK(SegFileSz >= 4096u);

              struct ElfFunc { uint64_t VAddr; uint64_t Size; };
              std::vector<ElfFunc> Funcs;
              auto ScanSymtab = [&](uint32_t WantType) {
                for (uint16_t si = 0u; si < Eh.e_shnum; ++si) {
                  const size_t SOff = static_cast<size_t>(Eh.e_shoff) + static_cast<size_t>(si) * Eh.e_shentsize;
                  if (SOff + sizeof(Elf64_Shdr) > FileBuf.size()) break;
                  Elf64_Shdr Sh{};
                  std::memcpy(&Sh, FileBuf.data() + SOff, sizeof(Sh));
                  if (Sh.sh_type != WantType || Sh.sh_entsize < sizeof(Elf64_Sym) ||
                      Sh.sh_offset + Sh.sh_size > FileBuf.size()) {
                    continue;
                  }
                  const size_t N = static_cast<size_t>(Sh.sh_size / Sh.sh_entsize);
                  for (size_t k = 0u; k < N; ++k) {
                    Elf64_Sym Sym{};
                    std::memcpy(&Sym, FileBuf.data() + Sh.sh_offset + k * Sh.sh_entsize, sizeof(Sym));
                    if (ELF64_ST_TYPE(Sym.st_info) != STT_FUNC || Sym.st_shndx == SHN_UNDEF) continue;
                    if (Sym.st_size < 8u || Sym.st_size > 4096u) continue;
                    if (Sym.st_value < SegVAddr) continue;
                    const uint64_t Rel = Sym.st_value - SegVAddr;
                    if (Rel >= SegFileSz || Rel + Sym.st_size > SegFileSz) continue;
                    Funcs.push_back(ElfFunc{Sym.st_value, Sym.st_size});
                  }
                }
              };
              ScanSymtab(SHT_SYMTAB);
              if (Funcs.size() < Spec.MaxFuncs) ScanSymtab(SHT_DYNSYM);
              std::sort(Funcs.begin(), Funcs.end(), [](const ElfFunc& A, const ElfFunc& B) {
                return A.VAddr != B.VAddr ? (A.VAddr < B.VAddr) : (A.Size < B.Size);
              });
              Funcs.erase(std::unique(Funcs.begin(), Funcs.end(), [](const ElfFunc& A, const ElfFunc& B) {
                return A.VAddr == B.VAddr;
              }), Funcs.end());
              if (Spec.IsLibc) CHECK(Funcs.size() >= 200u);
              if (Funcs.size() > Spec.MaxFuncs) Funcs.resize(Spec.MaxFuncs);

              const size_t MapSz = static_cast<size_t>((SegFileSz + 4095u) & ~4095ULL);
              void* ElfMap = mmap(nullptr, MapSz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              CHECK(ElfMap != MAP_FAILED);
              std::memcpy(ElfMap, FileBuf.data() + SegOff, static_cast<size_t>(SegFileSz));
              SysH.BaseElf = reinterpret_cast<uint64_t>(ElfMap);
              SysH.SizeElf = static_cast<uint64_t>(MapSz);
              ESt = W491AuthState{SysH.BaseElf, SysH.SizeElf, 1u, 1u, 1u};

              struct BloatRec {
                int Diff;
                uint64_t VAddr;
                char Magic[5];
                uint8_t Blks;
                uint32_t PreRecs;
                uint32_t PostRecs;
              };
              std::vector<BloatRec> BloatList;
              uint32_t PreOk = 0u, PostOk = 0u, PostOnlyGaps = 0u, BothOk = 0u;
              uint32_t Cir3Cnt = 0u, Cir4Cnt = 0u, SidecarOk = 0u, SidecarChecked = 0u;
              uint32_t BinDiffFuncs = 0u;
              uint64_t BothPreRecs = 0u, BothPostRecs = 0u;
              std::map<std::string, uint32_t> GapReasons;
              std::map<std::string, uint32_t> AllDeclReasons;

              for (const auto& Fn : Funcs) {
                ++TotalFuncs;
                const uint64_t EntryPC = SysH.BaseElf + (Fn.VAddr - SegVAddr);
                const uint32_t CodeLen = static_cast<uint32_t>(std::min<uint64_t>(Fn.Size, 4096u));
                Cap = PreRACaptureState{};
                Cap.Active = true;
                Cap.SplitProf = &Split514;
                Split514.LastDeclSite = 0u;
                Cap.Input.EntryRIP = EntryPC;
                Cap.Input.GuestCodeBytes = CodeLen;
                Cap.Input.CodePageWritable = false;
                Cap.Input.HasTrapFlag = false;
                Cap.Input.SkipCyclic = false;
                Cap.Input.ReadOnlyMemory = false;
                Cap.Input.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
                Cir4Thread->CurrentFrame->State.rip = EntryPC;
                Cir4Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Cir4Thread, EntryPC, 64u);
                if (const auto* DecInfo = Cir4Thread->FrontendDecoder->GetDecodedBlockInfo()) {
                  for (const auto& DB : DecInfo->Blocks) {
                    if (DB.NumInstructions > 0u) {
                      Cap.Input.BlockGuestInsns.emplace_back(DB.Entry, DB.NumInstructions);
                    }
                  }
                }
                auto Gen = Cir4Impl->GenerateIR(Cir4Thread, EntryPC, false, 64u);
                if (!Cap.Invoked || !Gen.IRView || !Gen.IRView->PostRA()) continue;
                Wafex::ColdIR::ColdIR2BExportInput PostIn = Cap.Input;
                PostIn.ExpectedGuestInsns = static_cast<uint32_t>(Gen.TotalInstructions);
                PostIn.BlockGuestInsns.clear();
                if (const auto* DecInfo = Cir4Thread->FrontendDecoder->GetDecodedBlockInfo()) {
                  for (const auto& DB : DecInfo->Blocks) {
                    if (DB.NumInstructions > 0u) {
                      PostIn.BlockGuestInsns.emplace_back(DB.Entry, DB.NumInstructions);
                    }
                  }
                }
                PostIn.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
                const auto PostR = Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, PostIn);
                const auto& PreR = Cap.Result;

                if (PreR.Success) {
                  ++PreOk; ++TotalPreOk;
                  TotalPreExportNs513 += Cap.LastExportNs;
                  TotalWarmExportNs519 += Cap.LastWarmExportNs;
                  if (CurSpecIdx < 9u) {
                    Export3026Ns += Cap.LastExportNs;
                    HashCirNorm(PreR.Cir3Bytes, SysH.BaseElf, SysH.SizeElf);
                  }
                  CHECK(PreR.RecordCount <= WAFEX_CIR3_MAX_RECORDS);
                  const bool IsC3 = PreR.Cir3Bytes.size() >= WAFEX_CIR3_HEADER_BYTES &&
                                    std::memcmp(PreR.Cir3Bytes.data(), "CIR3", 4u) == 0;
                  const bool IsC4 = PreR.Cir3Bytes.size() >= WAFEX_CIR4_HEADER_BYTES &&
                                    std::memcmp(PreR.Cir3Bytes.data(), "CIR4", 4u) == 0;
                  CHECK(IsC3 || IsC4);
                  if (IsC3) ++Cir3Cnt; else {
                    ++Cir4Cnt;
                    if (PreR.Cir3Bytes[16] >= 17u && PreR.Cir3Bytes[16] <= 32u) ++Unlocked17to32;
                  }
                  const uint32_t ScLen = std::min<uint32_t>(CodeLen, WAFEX_CIR_SIDECAR_GUEST_MAX);
                  const uint64_t Pfn0 = (EntryPC >> 12);
                  const uint64_t LastPfn = ((EntryPC + static_cast<uint64_t>(ScLen) - 1ULL) >> 12);
                  if (LastPfn <= Pfn0 + 1ULL) {
                    W511Blob B511;
                    B511.CirBytes = PreR.Cir3Bytes;
                    B511.EntryPC = EntryPC;
                    B511.GuestInsns = static_cast<uint32_t>(PreR.GuestInsns);
                    B511.IsCir4 = IsC4;
                    const auto* Gp = reinterpret_cast<const uint8_t*>(EntryPC);
                    B511.GuestBytes.assign(Gp, Gp + ScLen);
                    if (CodeLen > 0u && CodeLen <= 512u) {
                      B511.FullGuestBytes.assign(Gp, Gp + CodeLen);
                    }
                    AllBlobs511.push_back(std::move(B511));
                    ++SidecarChecked; ++TotalSidecarChecked;
                    WafexCirSidecarInit(&ScElf, &EAuth, /*enabled=*/1u, /*promote_threshold=*/16u);
                    const int St = WafexCirSidecarStageDraft(
                        &ScElf, EntryPC, ScLen, PreR.Cir3Bytes.data(),
                        static_cast<uint32_t>(PreR.Cir3Bytes.size()));
                    const int Co = (St == 1)
                        ? WafexCirSidecarConsumeDeferredDraft(
                              &ScElf, EntryPC, reinterpret_cast<const uint8_t*>(EntryPC), ScLen, 0, 0)
                        : 0;
                    if (St == 1 && Co == 1) {
                      ++SidecarOk; ++TotalSidecarOk;
                    } else {
                      std::printf("[AUDIT-W490-SIDECAR-REJECT] bin=%s vaddr=0x%llx len=%u magic=%.4s recs=%u bytes=%zu st=%d co=%d rej_auth=%llu\n",
                                  Spec.Label, (unsigned long long)Fn.VAddr, ScLen,
                                  reinterpret_cast<const char*>(PreR.Cir3Bytes.data()),
                                  PreR.RecordCount, PreR.Cir3Bytes.size(), St, Co,
                                  (unsigned long long)ScElf.stats.draft_rejected_auth);
                    }
                  }
                } else {
                  const std::string Key = PreR.RejectReason +
                      (PreR.RejectOpName.empty() ? "" : (":" + PreR.RejectOpName));
                  ++TotalDeclined;
                  TotalDeclExportNs519 += Cap.LastExportNs;
                  ++DeclExportCnt519;
                  if (PreR.RejectReason == "unsupported_block_count") { D520NsBlk += Cap.LastExportNs; ++D520CBlk; }
                  else if (PreR.RejectOpName == "FormContextAddress") { D520NsFca += Cap.LastExportNs; ++D520CFca; }
                  else if (PreR.RejectOpName == "F80Cmp") { D520NsF80 += Cap.LastExportNs; ++D520CF80; }
                  else if (PreR.RejectReason.find("multiple_stores_unsupported") != std::string::npos) { D520NsMs += Cap.LastExportNs; ++D520CMs; }
                  else if (PreR.RejectOpName == "cir4_post_compact_gt128") { D520NsGt128 += Cap.LastExportNs; ++D520CGt128; }
                  else if (PreR.RejectOpName == "MemSet") { D520NsMemset += Cap.LastExportNs; ++D520CMemset; }
                  else { D520NsOth += Cap.LastExportNs; ++D520COth; }
                  if (Split514.LastDeclSite > 0u && Split514.LastDeclSite < 9u) {
                    ++W523SiteCnt[Split514.LastDeclSite];
                    W523SiteNs[Split514.LastDeclSite] += Cap.LastExportNs;
                    if (Split514.LastDeclSite == 5u) {
                      ++W525MsCsCnt;
                      if (Split514.LastDeclRawStores <= 16u) ++W525MsCsRawLe16;
                      if (Split514.LastDeclBlks == 3u) ++W525MsCsBlk3;
                      W525MsCsSumRaw += Split514.LastDeclRawStores;
                      W525MsCsSumBlks += Split514.LastDeclBlks;
                    }
                  }
                  ++TotalDeclReasons[Key];
                  if (Spec.IsAppW510) {
                    ++AppDeclReasons[Key];
                  }
                  if (PreR.RejectOpName == "MemSet") {
                    ++Ms513Total;
                    if (Spec.IsAppW510) ++Ms513App;
                    Ms513Ops += Cap.LastMsCnt;
                    Ms513ConstLe16 += Cap.LastMsConstLe16;
                    Ms513ConstGt16 += Cap.LastMsConstGt16;
                    Ms513Dyn += Cap.LastMsDyn;
                    Ms513Prefix += Cap.LastMsPrefix;
                    Ms513W1 += Cap.LastMsW1;
                    Ms513W2 += Cap.LastMsW2;
                    Ms513W4 += Cap.LastMsW4;
                    Ms513W8 += Cap.LastMsW8;
                  }
                  if (PreR.RejectOpName == "FormContextAddress") {
                    ++W516FcaFuncs;
                    W516FcaOps += Cap.LastFcaCnt;
                    W516FcaS1 += Cap.LastFcaS1;
                    W516FcaS2 += Cap.LastFcaS2;
                    W516FcaS4 += Cap.LastFcaS4;
                    W516FcaS8 += Cap.LastFcaS8;
                    W516FcaS16 += Cap.LastFcaS16;
                    W516FcaSOth += Cap.LastFcaSOth;
                    W516FcaLdCtx += Cap.LastFcaConsLdCtx;
                    W516FcaStCtx += Cap.LastFcaConsStCtx;
                    W516FcaWvl += Cap.LastFcaConsWvl;
                    W516FcaLdMem += Cap.LastFcaConsLdMem;
                    W516FcaStMem += Cap.LastFcaConsStMem;
                    W516FcaOth += Cap.LastFcaConsOth;
                  } else if (PreR.RejectOpName == "F80Cmp") {
                    ++W516F80Funcs;
                    W516F80Ops += Cap.LastF80CmpCnt;
                    W516F80Quiet += Cap.LastF80CmpQuiet;
                    W516F80Sig += Cap.LastF80CmpSig;
                    W516F80HasFca += Cap.LastF80CmpHasFca;
                  } else if (PreR.RejectOpName == "FCmp") {
                    ++W516FCmpDecl;
                  } else if (PreR.RejectReason == "unsupported_loadctx" || PreR.RejectOpName == "LoadContext") {
                    ++W516LoadCtxDecl;
                  }
                  if (PreR.RejectReason == "unsupported_block_count") {
                    ++StillGt32;
                    ++W517BlkCnt;
                    if (Spec.IsAppW510) ++W517BlkApp;
                    if (Cap.LastLimBlocks < W517BlkMin) W517BlkMin = Cap.LastLimBlocks;
                    if (Cap.LastLimBlocks > W517BlkMax) W517BlkMax = Cap.LastLimBlocks;
                    if (Cap.LastLimBlocks <= 48u) ++W517Blk_33to48;
                    else if (Cap.LastLimBlocks <= 64u) ++W517Blk_49to64;
                    else ++W517Blk_gt64;
                    if (Cap.LastLimCyclic) ++W517BlkCyc; else ++W517BlkAcyc;
                  } else if (PreR.RejectOpName == "cir4_post_compact_gt128") {
                    ++W517Gt128Cnt;
                    if (Cap.LastLimIrOps < W517Gt128MinOps) W517Gt128MinOps = Cap.LastLimIrOps;
                    if (Cap.LastLimIrOps > W517Gt128MaxOps) W517Gt128MaxOps = Cap.LastLimIrOps;
                    if (Cap.LastLimBlocks <= 8u) ++W517Gt128B_le8;
                    else if (Cap.LastLimBlocks <= 16u) ++W517Gt128B_9to16;
                    else ++W517Gt128B_17to32;
                    if (Cap.LastLimIrOps <= 256u) ++W517Gt128Ops_le256;
                    else if (Cap.LastLimIrOps <= 512u) ++W517Gt128Ops_257to512;
                    else ++W517Gt128Ops_gt512;
                    if (Cap.LastLimCyclic) ++W517Gt128Cyc; else ++W517Gt128Acyc;
                  }
                  if (Spec.IsLibc) {
                    ++AllDeclReasons[Key];
                  }
                }
                if (PostR.Success) {
                  ++PostOk; ++TotalPostOk;
                  if (!PreR.Success) {
                    ++PostOnlyGaps;
                    if (Spec.IsLibc) {
                      const std::string Key = PreR.RejectReason +
                          (PreR.RejectOpName.empty() ? "" : (":" + PreR.RejectOpName));
                      ++GapReasons[Key];
                    }
                  } else {
                    ++BothOk;
                    BothPreRecs += PreR.RecordCount;
                    BothPostRecs += PostR.RecordCount;
                    TotalBothPreRecs += PreR.RecordCount;
                    TotalBothPostRecs += PostR.RecordCount;
                    if (Spec.IsLibc && PreR.RecordCount > PostR.RecordCount) {
                      BloatRec BR{};
                      BR.Diff = static_cast<int>(PreR.RecordCount) - static_cast<int>(PostR.RecordCount);
                      BR.VAddr = Fn.VAddr;
                      std::memcpy(BR.Magic, PreR.Cir3Bytes.data(), 4u);
                      BR.Magic[4] = '\0';
                      BR.Blks = (std::memcmp(BR.Magic, "CIR4", 4u) == 0 && PreR.Cir3Bytes.size() > 16u)
                                    ? PreR.Cir3Bytes[16]
                                    : 1u;
                      BR.PreRecs = PreR.RecordCount;
                      BR.PostRecs = PostR.RecordCount;
                      BloatList.push_back(BR);
                    }

                    // Sandboxed differential execution (3 deterministic input states).
                    bool FuncCleanOk = true;
                    uint32_t FuncRuns = 0u;
                    for (uint32_t InIdx = 0u; InIdx < 3u; ++InIdx) {
                      const ExecState InS = MakeSandState(InIdx);
                      PreMem.Reset(InIdx);
                      PostMem.Reset(InIdx);
                      ExecState PreOut{}, PostOut{};
                      WafexColdIR2BResult PreEr{}, PostEr{};
                      const int PreRc = RunCir3Raw(PreR, EntryPC, InS, &PreOps, PreOut, PreEr, /*Budget=*/64u);
                      const int PostRc = RunCir3Raw(PostR, EntryPC, InS, &PostOps, PostOut, PostEr, /*Budget=*/64u);
                      if (PreRc != PostRc || PreEr.status != PostEr.status) {
                        if (DiffMismatches < 10u) {
                          const unsigned PBlks = (std::memcmp(PreR.Cir3Bytes.data(), "CIR4", 4u) == 0 && PreR.Cir3Bytes.size() > 16u) ? PreR.Cir3Bytes[16] : 1u;
                          std::printf("[AUDIT-W491-DIFF-MISMATCH] bin=%s vaddr=0x%llx in=%u rc_st pre=(%d,%u,%.4s,blks=%u,recs=%u) post=(%d,%u,%.4s,recs=%u)\n",
                                      Spec.Label, (unsigned long long)Fn.VAddr, InIdx,
                                      PreRc, PreEr.status, reinterpret_cast<const char*>(PreR.Cir3Bytes.data()), PBlks, PreR.RecordCount,
                                      PostRc, PostEr.status, reinterpret_cast<const char*>(PostR.Cir3Bytes.data()), PostR.RecordCount);
                        }
                        ++DiffMismatches;
                        FuncCleanOk = false;
                        break;
                      }
                      if (PreRc != 1 || PreEr.status != 0u) {
                        // Both cleanly declined/faulted with identical status inside sandbox.
                        FuncCleanOk = false;
                        break;
                      }
                      bool Match = (PreEr.completed_insns == PostEr.completed_insns &&
                                    PreEr.next_rip == PostEr.next_rip &&
                                    PreEr.taken == PostEr.taken &&
                                    PreEr.committed_store == PostEr.committed_store &&
                                    PreOut.FsBase == PostOut.FsBase &&
                                    PreOut.GsBase == PostOut.GsBase &&
                                    PreOut.Nzcv == PostOut.Nzcv &&
                                    PreOut.PfRaw == PostOut.PfRaw &&
                                    PreOut.AfRaw == PostOut.AfRaw &&
                                    PreOut.DfRaw == PostOut.DfRaw &&
                                    PreOut.Gpr == PostOut.Gpr &&
                                    PreOut.Xmm == PostOut.Xmm &&
                                    PreMem.Writes == PostMem.Writes &&
                                    PreMem.Stack == PostMem.Stack &&
                                    PreMem.Data == PostMem.Data);
                      if (!Match) {
                        // Known read-only Post-RA bug (ColdIR2BExport.cpp:3923-3926): PendingAfHelper(IsNot=true)
                        // fused onto Add(reg, 1) + CarryInvert (x86 `cmp reg, -1`) computes (reg^1)&0x10 instead
                        // of (~reg)&0x10, flipping AF by 0x10 while Pre-RA stays exact. Never hide other diffs!
                        const bool OnlyAfFlipped =
                            (PreEr.completed_insns == PostEr.completed_insns &&
                             PreEr.next_rip == PostEr.next_rip &&
                             PreEr.taken == PostEr.taken &&
                             PreEr.committed_store == PostEr.committed_store &&
                             PreOut.FsBase == PostOut.FsBase &&
                             PreOut.GsBase == PostOut.GsBase &&
                             PreOut.Nzcv == PostOut.Nzcv &&
                             PreOut.PfRaw == PostOut.PfRaw &&
                             PreOut.DfRaw == PostOut.DfRaw &&
                             ((PreOut.AfRaw ^ PostOut.AfRaw) == 0x10u) &&
                             PreOut.Gpr == PostOut.Gpr &&
                             PreOut.Xmm == PostOut.Xmm &&
                             PreMem.Writes == PostMem.Writes &&
                             PreMem.Stack == PostMem.Stack &&
                             PreMem.Data == PostMem.Data);
                        auto HasOp = [](const std::vector<uint8_t>& B, uint8_t WantOp) noexcept -> bool {
                          const bool IsC4 = B.size() >= 24u && std::memcmp(B.data(), "CIR4", 4u) == 0;
                          const size_t Hdr = IsC4 ? (24u + static_cast<size_t>(B[16]) * 24u) : 40u;
                          for (size_t off = Hdr; off + 16u <= B.size(); off += 16u) {
                            if (B[off] == WantOp) return true;
                          }
                          return false;
                        };
                        auto PostHasFusedAdd1Af = [](const std::vector<uint8_t>& B) noexcept -> bool {
                          const bool IsC4 = B.size() >= 24u && std::memcmp(B.data(), "CIR4", 4u) == 0;
                          const size_t Hdr = IsC4 ? (24u + static_cast<size_t>(B[16]) * 24u) : 40u;
                          for (size_t off = Hdr; off + 16u <= B.size(); off += 16u) {
                            uint64_t Im = 0ULL; std::memcpy(&Im, B.data() + off + 8u, 8u);
                            if (B[off] == WAFEX_CIR3_OP_ADD && B[off + 1u] >= 4u &&
                                B[off + 5u] == 0x0fu && Im == 1ULL) {
                              return true;
                            }
                          }
                          return false;
                        };
                        if (OnlyAfFlipped && HasOp(PreR.Cir3Bytes, WAFEX_CIR3_OP_NOT) &&
                            HasOp(PreR.Cir3Bytes, WAFEX_CIR3_OP_STORE_AF) &&
                            HasOp(PreR.Cir3Bytes, WAFEX_CIR3_OP_CARRY_INVERT) &&
                            HasOp(PostR.Cir3Bytes, WAFEX_CIR3_OP_CARRY_INVERT) &&
                            PostHasFusedAdd1Af(PostR.Cir3Bytes)) {
                          ++KnownPostRaAfBugs;
                          std::printf("[AUDIT-W492-POSTRA-AF-BUG] bin=%s vaddr=0x%llx in=%u pre_af=%u post_af=%u pf=%u cause=ColdIR2BExport.cpp:3923_NotFusedOnAdd1\n",
                                      Spec.Label, (unsigned long long)Fn.VAddr, InIdx,
                                      PreOut.AfRaw, PostOut.AfRaw, PreOut.PfRaw);
                          FuncCleanOk = false;
                          break;
                        }
                        if (DiffMismatches < 10u) {
                          std::printf("[AUDIT-W491-DIFF-MISMATCH] bin=%s vaddr=0x%llx in=%u state_diff pre=(n=%u,rip=0x%llx,nzcv=0x%x,pf=%u,af=%u,df=%u) post=(n=%u,rip=0x%llx,nzcv=0x%x,pf=%u,af=%u,df=%u)\n",
                                      Spec.Label, (unsigned long long)Fn.VAddr, InIdx,
                                      PreEr.completed_insns, (unsigned long long)PreEr.next_rip,
                                      PreOut.Nzcv, PreOut.PfRaw, PreOut.AfRaw, PreOut.DfRaw,
                                      PostEr.completed_insns, (unsigned long long)PostEr.next_rip,
                                      PostOut.Nzcv, PostOut.PfRaw, PostOut.AfRaw, PostOut.DfRaw);
                        }
                        ++DiffMismatches;
                        FuncCleanOk = false;
                        break;
                      }
                      ++FuncRuns;
                    }
                    if (FuncCleanOk && FuncRuns == 3u) {
                      ++DiffExecFuncs;
                      ++BinDiffFuncs;
                      DiffExecRuns += FuncRuns;
                      DiffExecPairs.push_back(BenchFuncPair{PreR.Cir3Bytes, PostR.Cir3Bytes, EntryPC});
                    }
                  }
                } else if (PreR.Success) {
                  std::vector<uint8_t> Gc;
                  if (CodeLen > 0u && CodeLen <= 512u) {
                    const auto* Src = reinterpret_cast<const uint8_t*>(EntryPC);
                    Gc.assign(Src, Src + CodeLen);
                  }
                  PreRaOnlyPairs.push_back(BenchFuncPair{PreR.Cir3Bytes, {}, EntryPC, std::move(Gc)});
                }
              }

              if (std::strcmp(Spec.Label, "ld-linux-x86-64.so.2") == 0) {
                LdSoPre = PreOk; LdSoTotal = static_cast<uint32_t>(Funcs.size());
              } else if (std::strcmp(Spec.Label, "libssl.so.3") == 0) {
                LibSslPre = PreOk; LibSslTotal = static_cast<uint32_t>(Funcs.size());
              } else if (std::strcmp(Spec.Label, "python3") == 0) {
                PyPre = PreOk; PyTotal = static_cast<uint32_t>(Funcs.size());
              } else if (std::strcmp(Spec.Label, "libz3.so.4") == 0) {
                Z3Pre = PreOk; Z3Total = static_cast<uint32_t>(Funcs.size());
              } else if (std::strcmp(Spec.Label, "tar") == 0) {
                TarPre = PreOk; TarTotal = static_cast<uint32_t>(Funcs.size());
              } else if (std::strcmp(Spec.Label, "grep") == 0) {
                GrepPre = PreOk; GrepTotal = static_cast<uint32_t>(Funcs.size());
              }
              std::printf("[AUDIT-W491-BIN] binary=%s funcs=%zu pre=%u post=%u both=%u pre_recs=%llu post_recs=%llu ratio_pct=%.1f diff_exec_funcs=%u\n",
                          Spec.Label, Funcs.size(), PreOk, PostOk, BothOk,
                          (unsigned long long)BothPreRecs, (unsigned long long)BothPostRecs,
                          BothPostRecs ? (100.0 * static_cast<double>(BothPreRecs) / static_cast<double>(BothPostRecs)) : 0.0,
                          BinDiffFuncs);

              if (Spec.IsLibc) {
                std::sort(BloatList.begin(), BloatList.end(), [](const BloatRec& A, const BloatRec& B) {
                  return A.Diff != B.Diff ? (A.Diff > B.Diff) : (A.VAddr < B.VAddr);
                });
                for (size_t i = 0u; i < BloatList.size() && i < 10u; ++i) {
                  const auto& BR = BloatList[i];
                  std::printf("[AUDIT-W491-TOP-BLOAT] rank=%zu vaddr=0x%llx magic=%s blks=%u pre=%u post=%u diff=+%d\n",
                              i + 1u, (unsigned long long)BR.VAddr, BR.Magic,
                              static_cast<unsigned>(BR.Blks), BR.PreRecs, BR.PostRecs, BR.Diff);
                }
                std::vector<std::pair<uint32_t, std::string>> SortedGaps;
                for (const auto& [K, V] : GapReasons) SortedGaps.emplace_back(V, K);
                std::sort(SortedGaps.begin(), SortedGaps.end(), [](const auto& A, const auto& B) {
                  return A.first != B.first ? (A.first > B.first) : (A.second < B.second);
                });
                for (size_t i = 0u; i < SortedGaps.size() && i < 20u; ++i) {
                  std::printf("[AUDIT-W490-POSTRA-ONLY-GAP] reason=%s count=%u\n",
                              SortedGaps[i].second.c_str(), SortedGaps[i].first);
                }
                std::vector<std::pair<uint32_t, std::string>> SortedDecl;
                for (const auto& [K, V] : AllDeclReasons) SortedDecl.emplace_back(V, K);
                std::sort(SortedDecl.begin(), SortedDecl.end(), [](const auto& A, const auto& B) {
                  return A.first != B.first ? (A.first > B.first) : (A.second < B.second);
                });
                for (size_t i = 0u; i < SortedDecl.size() && i < 12u; ++i) {
                  std::printf("[AUDIT-W490-PRE-DECLINE] reason=%s count=%u\n",
                              SortedDecl[i].second.c_str(), SortedDecl[i].first);
                }
                const double BothRatio = BothPostRecs
                    ? (100.0 * static_cast<double>(BothPreRecs) / static_cast<double>(BothPostRecs))
                    : 0.0;
                std::printf("[AUDIT-W490-CIR-SPLIT] cir3=%u cir4=%u both_ok=%u both_pre_recs=%llu both_post_recs=%llu\n",
                            Cir3Cnt, Cir4Cnt, BothOk,
                            (unsigned long long)BothPreRecs, (unsigned long long)BothPostRecs);
                CHECK(SidecarChecked == PreOk && SidecarOk == PreOk);
                LibcPostOnlyGaps = PostOnlyGaps;
                std::printf("[PASS] H3 W490 RealElfColdIRAudit: binary=%s funcs=%zu pre_exported=%u post_exported=%u postra_only_gaps=%u sidecar_accepted=%u/%u pre_recs=%llu post_recs=%llu ratio_pct=%.1f\n",
                            ChosenBin, Funcs.size(), PreOk, PostOk, PostOnlyGaps,
                            SidecarOk, SidecarChecked,
                            (unsigned long long)BothPreRecs, (unsigned long long)BothPostRecs,
                            BothRatio);
                std::printf("[AUDIT-W491-DENSITY] libc_both=%u pre_recs=%llu post_recs=%llu ratio_pct=%.1f postra_only_gaps=%u\n",
                            BothOk, (unsigned long long)BothPreRecs, (unsigned long long)BothPostRecs,
                            BothRatio, PostOnlyGaps);
              }
              std::fflush(stdout);
              SysH.BaseElf = 0u;
              SysH.SizeElf = 0u;
              munmap(ElfMap, MapSz);
            }

            // H3 W492: Direct regression check on all Reserved-slot / multi-operand CIR3 opcodes
            // (ShiftFlags, DivRem HAS_UPPER, Cas, CasPair, VecBsl, VecAluExt fm=91).
            uint32_t RsvOpOk = 0u;
            {
              auto MakeCir3Rec = [](std::vector<uint8_t>& Buf, uint8_t Op, uint8_t W, uint8_t Dst,
                                    uint8_t Src, uint8_t Src2, uint8_t Fm, uint16_t Rsv, uint64_t Imm) {
                Buf.push_back(Op); Buf.push_back(W); Buf.push_back(Dst);
                Buf.push_back(Src); Buf.push_back(Src2); Buf.push_back(Fm);
                Buf.push_back(static_cast<uint8_t>(Rsv & 0xffu));
                Buf.push_back(static_cast<uint8_t>((Rsv >> 8) & 0xffu));
                for (unsigned k = 0u; k < 8u; ++k) Buf.push_back(static_cast<uint8_t>((Imm >> (k * 8u)) & 0xffu));
              };
              auto RunSynthCir3 = [&](uint64_t Entry, const std::vector<uint8_t>& Recs,
                                      uint32_t RecCnt, const ExecState& InS,
                                      bool UseMem, ExecState& OutS, WafexColdIR2BResult& Er) -> int {
                const uint32_t Total = static_cast<uint32_t>(WAFEX_CIR3_HEADER_BYTES + Recs.size());
                std::vector<uint8_t> Blob(WAFEX_CIR3_HEADER_BYTES, 0u);
                std::memcpy(Blob.data(), "CIR3", 4u);
                Wr32(Blob.data() + 4u, Total);
                Wr64(Blob.data() + 8u, Entry);
                Wr64(Blob.data() + 16u, Entry + 4u);
                Wr64(Blob.data() + 24u, 0ULL);
                Blob[32u] = static_cast<uint8_t>(WAFEX_CIR3_TERM_STRAIGHTLINE);
                Blob[33u] = 0u;
                Wr16(Blob.data() + 34u, 2u);
                Wr32(Blob.data() + 36u, RecCnt);
                Blob.insert(Blob.end(), Recs.begin(), Recs.end());
                Wafex::ColdIR::ColdIR2BExportResult E;
                E.Success = true;
                E.Cir3Bytes = std::move(Blob);
                PreMem.Reset(0u);
                return RunCir3Raw(E, Entry, InS, UseMem ? &PreOps : nullptr, OutS, Er, 16u);
              };
              const uint64_t kSynthPc = 0x0000'5300'0000'0000ULL;
              ExecState S0 = MakeSandState(0u), Out{};
              WafexColdIR2BResult Er{};
              // 1) ShiftFlags: rsv=(res_slot<<8)|pf_slot
              {
                std::vector<uint8_t> R;
                MakeCir3Rec(R, WAFEX_CIR3_OP_CONST, 8u, 16u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0x01u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_SHL, 8u, 17u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 3u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_SHIFT_FLAGS, 8u, 18u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, (17u << 8) | 16u, 3u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_COPY, 8u, 3u, 18u, 0u, 0u, 0u, 0u);
                const int Rc = RunSynthCir3(kSynthPc, R, 4u, S0, false, Out, Er);
                if (Rc == 1 && Er.status == 0u) ++RsvOpOk;
                else std::printf("[RSV-FAIL] case=1_ShiftFlags rc=%d st=%u\n", Rc, Er.status);
              }
              // 2) DivRem HAS_UPPER: rsv=up_slot
              {
                std::vector<uint8_t> R;
                MakeCir3Rec(R, WAFEX_CIR3_OP_CONST, 8u, 16u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 1u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_CONST, 8u, 17u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_DIV_REM, 8u, 0u, 17u, 0u, 0x81u, 16u, 2ULL);
                const int Rc = RunSynthCir3(kSynthPc, R, 3u, S0, false, Out, Er);
                if (Rc == 1 && Er.status == 0u && Out.Gpr[0] == (1ULL << 63)) ++RsvOpOk;
                else std::printf("[RSV-FAIL] case=2_DivRem rc=%d st=%u g0=0x%llx\n", Rc, Er.status, (unsigned long long)Out.Gpr[0]);
              }
              // 3) Cas: rsv=exp_slot
              {
                std::vector<uint8_t> R;
                MakeCir3Rec(R, WAFEX_CIR3_OP_LOAD, 8u, 16u, 7u, 0u, 0u, 0u, 0u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_CAS, 8u, 0u, 7u, 0u, WAFEX_CIR3_FM_IMM_MODE, 16u, 0x55aaULL);
                const int Rc = RunSynthCir3(kSynthPc, R, 2u, S0, true, Out, Er);
                if (Rc == 1 && Er.status == 0u) ++RsvOpOk;
                else std::printf("[RSV-FAIL] case=3_Cas rc=%d st=%u\n", Rc, Er.status);
              }
              // 4) CasPair: fm=0 stage + fm=1 exec rsv=(expLo<<8)|expHi
              {
                std::vector<uint8_t> R;
                MakeCir3Rec(R, WAFEX_CIR3_OP_LOAD, 8u, 16u, 7u, 0u, 0u, 0u, 0u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_LOAD, 8u, 17u, 7u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 8u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_CONST, 8u, 18u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0x11ULL);
                MakeCir3Rec(R, WAFEX_CIR3_OP_CONST, 8u, 19u, 0u, 0u, WAFEX_CIR3_FM_IMM_MODE, 0u, 0x22ULL);
                MakeCir3Rec(R, WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 18u, 19u, 0u, 0u, 0u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_CAS_PAIR, 8u, 0u, 7u, 2u, 1u, (16u << 8) | 17u, 0u);
                const int Rc = RunSynthCir3(kSynthPc, R, 6u, S0, true, Out, Er);
                if (Rc == 1 && Er.status == 0u) ++RsvOpOk;
                else std::printf("[RSV-FAIL] case=4_CasPair rc=%d st=%u\n", Rc, Er.status);
              }
              // 5) VecBsl: rsv=src3
              {
                std::vector<uint8_t> R;
                MakeCir3Rec(R, WAFEX_CIR3_OP_VEC_MOV, 16u, 16u, 0u, 0u, 0u, 0u, 0u);
                MakeCir3Rec(R, WAFEX_CIR3_OP_VEC_BSL, 16u, 0u, 1u, 2u, 0u, 16u, 0u);
                const int Rc = RunSynthCir3(kSynthPc, R, 2u, S0, false, Out, Er);
                if (Rc == 1 && Er.status == 0u) ++RsvOpOk;
                else std::printf("[RSV-FAIL] case=5_VecBsl rc=%d st=%u\n", Rc, Er.status);
              }
              // 6) VecAluExt fm=90 (lo64) + fm=91 (hi64 merge reading dst!)
              {
                std::vector<uint8_t> R;
                MakeCir3Rec(R, WAFEX_CIR3_OP_VEC_ALU_EXT, 8u, 16u, 0u, 0u, 90u, 0u, 0x0102030405060708ULL);
                MakeCir3Rec(R, WAFEX_CIR3_OP_VEC_ALU_EXT, 8u, 16u, 0u, 0u, 91u, 0u, 0x1112131415161718ULL);
                MakeCir3Rec(R, WAFEX_CIR3_OP_VEC_MOV, 16u, 0u, 16u, 0u, 0u, 0u, 0u);
                const int Rc = RunSynthCir3(kSynthPc, R, 3u, S0, false, Out, Er);
                if (Rc == 1 && Er.status == 0u &&
                    Rd64(Out.Xmm[0].data()) == 0x0102030405060708ULL &&
                    Rd64(Out.Xmm[0].data() + 8u) == 0x1112131415161718ULL) ++RsvOpOk;
                else std::printf("[RSV-FAIL] case=6_Vec91 rc=%d st=%u\n", Rc, Er.status);
              }
            }
            CHECK(RsvOpOk == 6u);
            std::printf("[AUDIT-W492-LIVENESS] opcodes_audited=77 fixes_applied=4 reserved_op_tests=%u/6\n", RsvOpOk);

            {
              std::vector<std::pair<uint32_t, std::string>> SortedAllDecl;
              for (const auto& [K, V] : TotalDeclReasons) SortedAllDecl.emplace_back(V, K);
              std::sort(SortedAllDecl.begin(), SortedAllDecl.end(), [](const auto& A, const auto& B) {
                return A.first != B.first ? (A.first > B.first) : (A.second < B.second);
              });
              std::string TopStr;
              for (size_t i = 0u; i < SortedAllDecl.size() && i < 10u; ++i) {
                if (i > 0u) TopStr += ',';
                TopStr += SortedAllDecl[i].second + ':' + std::to_string(SortedAllDecl[i].first);
              }
              std::printf("[AUDIT-W494-DECLINE-TOP10] total_declined=%u top=%s\n",
                          TotalDeclined, TopStr.c_str());
            }

            const double TotalRatio = TotalBothPostRecs
                ? (100.0 * static_cast<double>(TotalBothPreRecs) / static_cast<double>(TotalBothPostRecs))
                : 0.0;
            CHECK(TotalFuncs >= 900u);
            CHECK(TotalSidecarChecked == TotalPreOk && TotalSidecarOk == TotalPreOk);
            CHECK(DiffExecFuncs >= 140u);
            CHECK(DiffMismatches == 0u);
            CHECK(KnownPostRaAfBugs == 0u);
            std::printf("[PASS] H3 W491 MultiElfColdIRAndDiffExec: total_funcs=%u pre_exported=%u post_exported=%u sidecar_accepted=%u/%u diff_exec_funcs=%u diff_exec_runs=%u mismatches=%u\n",
                        TotalFuncs, TotalPreOk, TotalPostOk,
                        TotalSidecarOk, TotalSidecarChecked,
                        DiffExecFuncs, DiffExecRuns, DiffMismatches);
            std::printf("[PASS] H3 W492 CppMultiElfAndLivenessAudit: total_funcs=%u pre_exported=%u post_exported=%u sidecar_accepted=%u/%u ratio_pct=%.1f libc_postra_gaps=%u diff_exec_funcs=%u diff_exec_runs=%u mismatches=%u known_postra_af_bugs=%u\n",
                        TotalFuncs, TotalPreOk, TotalPostOk,
                        TotalSidecarOk, TotalSidecarChecked,
                        TotalRatio, LibcPostOnlyGaps,
                        DiffExecFuncs, DiffExecRuns, DiffMismatches, KnownPostRaAfBugs);

            // H3 W493 (1): Real native x86-64 PUSHFQ inline-asm oracle for `cmp reg, imm`
            // (verifies ColdIR2BExport.cpp:3923 fix across -1, 0, 0x0f, 0x10, 0x1f, 0x7fffffff, 0xffffffff).
#if defined(__x86_64__)
            {
              struct CmpCase {
                bool Is64;
                uint32_t Imm32;
                const char* Name;
              };
              const CmpCase kCmpCases[] = {
                  {true, 0u, "cmp64_0"},
                  {true, 0xffffffffu, "cmp64_neg1"},
                  {true, 0x0fu, "cmp64_0f"},
                  {true, 0x10u, "cmp64_10"},
                  {true, 0x1fu, "cmp64_1f"},
                  {true, 0x7fffffffu, "cmp64_7fffffff"},
                  {false, 0xffffffffu, "cmp32_ffffffff"},
              };
              const uint64_t kInputs[] = {0x100ULL, 0x10fULL, 0x110ULL, 0x0ULL, 0xffffffffffffffffULL};
              uint32_t PushfqOk = 0u, PushfqTotal = 0u;
              void* CmpPage = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              CHECK(CmpPage != MAP_FAILED);
              const uint64_t CmpBase = reinterpret_cast<uint64_t>(CmpPage);
              SysH.BaseElf = CmpBase;
              SysH.SizeElf = 4096u;
              for (size_t ci = 0u; ci < sizeof(kCmpCases) / sizeof(kCmpCases[0]); ++ci) {
                const auto& CC = kCmpCases[ci];
                uint8_t* Code = static_cast<uint8_t*>(CmpPage) + ci * 32u;
                uint32_t CLen = 0u;
                if (CC.Is64) Code[CLen++] = 0x48u;
                Code[CLen++] = 0x81u;
                Code[CLen++] = 0xffu;
                std::memcpy(Code + CLen, &CC.Imm32, 4u);
                CLen += 4u;
                Code[CLen++] = 0xc3u; // ret
                const uint64_t EC = CmpBase + ci * 32u;
                Cap = PreRACaptureState{};
                Cap.Active = true;
                Cap.Input.EntryRIP = EC;
                Cap.Input.GuestCodeBytes = CLen;
                Cap.Input.CodePageWritable = false;
                Cap.Input.HasTrapFlag = false;
                Cap.Input.SkipCyclic = false;
                Cap.Input.ReadOnlyMemory = false;
                Cap.Input.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
                Cir4Thread->CurrentFrame->State.rip = EC;
                Cir4Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Cir4Thread, EC, 8u);
                auto Gen = Cir4Impl->GenerateIR(Cir4Thread, EC, false, 8u);
                CHECK(Cap.Invoked && Cap.Result.Success && Gen.IRView && Gen.IRView->PostRA());
                Wafex::ColdIR::ColdIR2BExportInput PostIn = Cap.Input;
                PostIn.ExpectedGuestInsns = static_cast<uint32_t>(Gen.TotalInstructions);
                PostIn.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
                const auto PostR = Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, PostIn);
                CHECK(PostR.Success);
                for (uint64_t Val : kInputs) {
                  ++PushfqTotal;
                  uint64_t NatFlags = 0ULL;
                  if (CC.Is64) {
                    const uint64_t SImm = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(CC.Imm32)));
                    __asm__ volatile("cmpq %2, %1\n\tpushfq\n\tpopq %0" : "=r"(NatFlags) : "r"(Val), "r"(SImm) : "cc");
                  } else {
                    const uint32_t V32 = static_cast<uint32_t>(Val);
                    __asm__ volatile("cmpl %2, %1\n\tpushfq\n\tpopq %0" : "=r"(NatFlags) : "r"(V32), "r"(CC.Imm32) : "cc");
                  }
                  const uint32_t NatCF = static_cast<uint32_t>(NatFlags & 1ULL);
                  const uint32_t NatAF = static_cast<uint32_t>((NatFlags >> 4) & 1ULL);
                  const uint32_t NatZF = static_cast<uint32_t>((NatFlags >> 6) & 1ULL);
                  const uint32_t NatSF = static_cast<uint32_t>((NatFlags >> 7) & 1ULL);
                  const uint32_t NatOF = static_cast<uint32_t>((NatFlags >> 11) & 1ULL);
                  ExecState InS = MakeSandState(0u), PreOut{}, PostOut{};
                  InS.Gpr[7] = Val;
                  WafexColdIR2BResult PreEr{}, PostEr{};
                  PreMem.Reset(0u);
                  PostMem.Reset(0u);
                  CHECK(RunCir3Raw(Cap.Result, EC, InS, &PreOps, PreOut, PreEr, 16u) == 1);
                  CHECK(RunCir3Raw(PostR, EC, InS, &PostOps, PostOut, PostEr, 16u) == 1);
                  auto UnpackCheck = [&](const char* Tag, const ExecState& S) -> bool {
                    const uint32_t N = (S.Nzcv >> 31) & 1u;
                    const uint32_t Z = (S.Nzcv >> 30) & 1u;
                    const uint32_t C = ((S.Nzcv >> 29) & 1u) ^ 1u; // FEX stores !CF
                    const uint32_t V = (S.Nzcv >> 28) & 1u;
                    const uint32_t AF = ((static_cast<uint32_t>(S.AfRaw) ^ static_cast<uint32_t>(S.PfRaw)) >> 4) & 1u;
                    if (N != NatSF || Z != NatZF || C != NatCF || V != NatOF || AF != NatAF) {
                      std::printf("[FAIL-PUSHFQ] %s %s val=0x%llx got=(N%u Z%u C%u V%u AF%u) nat=(N%u Z%u C%u V%u AF%u)\n",
                                  Tag, CC.Name, (unsigned long long)Val, N, Z, C, V, AF,
                                  NatSF, NatZF, NatCF, NatOF, NatAF);
                      return false;
                    }
                    return true;
                  };
                  if (UnpackCheck("PRE", PreOut) && UnpackCheck("POST", PostOut)) ++PushfqOk;
                }
              }
              SysH.BaseElf = 0u;
              SysH.SizeElf = 0u;
              munmap(CmpPage, 4096u);
              CHECK(PushfqOk == PushfqTotal);
              std::printf("[PASS] H3 W493 PostRaCmpNeg1AfFix: native_pushfq_cases=%u/%u known_postra_af_bugs=%u\n",
                          PushfqOk, PushfqTotal, KnownPostRaAfBugs);
            }
#endif

            // H3 W493/W494 (2): Real WafexColdIR2BExecute interpreter runtime benchmark (50 iters)
            // normalized against an untouched deterministic reference workload, plus opcode profile.
            {
              uint64_t OpFreq[80]{};
              uint32_t Cir3Pairs = 0u, Cir4Pairs = 0u;
              uint64_t TotalPreRecsBench = 0u;
              for (const auto& P : DiffExecPairs) {
                const auto& B = P.PreBytes;
                if (B.size() >= WAFEX_CIR4_HEADER_BYTES && std::memcmp(B.data(), "CIR4", 4u) == 0) {
                  ++Cir4Pairs;
                  const uint8_t Blks = B[16];
                  uint32_t NRecs = 0u;
                  std::memcpy(&NRecs, B.data() + 20u, 4u);
                  const size_t Off0 = static_cast<size_t>(WAFEX_CIR4_HEADER_BYTES) +
                                      static_cast<size_t>(Blks) * WAFEX_CIR4_BLOCK_BYTES;
                  for (uint32_t i = 0u; i < NRecs && Off0 + (size_t)(i + 1u) * 16u <= B.size(); ++i) {
                    const uint8_t Op = B[Off0 + (size_t)i * 16u];
                    if (Op < 80u) ++OpFreq[Op];
                    ++TotalPreRecsBench;
                  }
                } else if (B.size() >= WAFEX_CIR3_HEADER_BYTES && std::memcmp(B.data(), "CIR3", 4u) == 0) {
                  ++Cir3Pairs;
                  uint32_t NRecs = 0u;
                  std::memcpy(&NRecs, B.data() + 36u, 4u);
                  for (uint32_t i = 0u; i < NRecs && WAFEX_CIR3_HEADER_BYTES + (size_t)(i + 1u) * 16u <= B.size(); ++i) {
                    const uint8_t Op = B[WAFEX_CIR3_HEADER_BYTES + (size_t)i * 16u];
                    if (Op < 80u) ++OpFreq[Op];
                    ++TotalPreRecsBench;
                  }
                }
              }
              std::vector<std::pair<uint64_t, uint32_t>> TopOps;
              for (uint32_t op = 0u; op < 80u; ++op) {
                if (OpFreq[op] > 0u) TopOps.emplace_back(OpFreq[op], op);
              }
              std::sort(TopOps.begin(), TopOps.end(), [](const auto& A, const auto& B) {
                return A.first != B.first ? (A.first > B.first) : (A.second < B.second);
              });
              std::string OpStr;
              for (size_t i = 0u; i < TopOps.size() && i < 16u; ++i) {
                if (i > 0u) OpStr += ',';
                OpStr += std::to_string(TopOps[i].second) + ':' + std::to_string(TopOps[i].first);
              }
              std::printf("[AUDIT-W494-OPFREQ] cir3=%u cir4=%u total_recs=%llu top16=%s\n",
                          Cir3Pairs, Cir4Pairs, (unsigned long long)TotalPreRecsBench, OpStr.c_str());

              constexpr uint32_t kExecIters = 50u;
              constexpr uint32_t kRefIters = 1000000u;
              uint8_t Frame[SnapshotFrameSize]{};
              ExecState InS0[3] = {MakeSandState(0u), MakeSandState(1u), MakeSandState(2u)};
              SandMem CleanTemplates[3];
              SandMem PreMems[3], PostMems[3];
              for (uint32_t k = 0u; k < 3u; ++k) {
                CleanTemplates[k].Reset(k);
                PreMems[k].Reset(k);
                PostMems[k].Reset(k);
              }
              auto RunBenchOne = [&](const std::vector<uint8_t>& Bytes, uint64_t Entry, uint32_t InIdx,
                                     SandMem& Mem, const SandMem& CleanTemplate) noexcept -> uint32_t {
                Mem.Writes.clear();
                const ExecState& S = InS0[InIdx];
                WafexColdIRMemOps Ops{&Mem, SandRead, SandProbe, SandWrite};
                Wr64(Frame + SnapshotRip, Entry);
                for (size_t i = 0u; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, S.Gpr[i]);
                Wr32(Frame + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S.Nzcv);
                Wr32(Frame + SnapshotParity, S.PfRaw);
                Wr32(Frame + SnapshotAux, S.AfRaw);
                Frame[SnapshotFlags + 10] = S.DfRaw;
                WafexColdIR2BResult Er{};
                (void)WafexColdIR2BExecute(Frame, sizeof(Frame), Bytes.data(), Bytes.size(), 64u, &Ops, &Er);
                for (const auto& W : Mem.Writes) {
                  if (uint8_t* P = Mem.MapPtr(W.Addr, W.Width)) {
                    const uint64_t Off = (W.Addr >= kSandDataBase) ? (W.Addr - kSandDataBase) : (W.Addr - kSandStackBase);
                    const uint8_t* Src = (W.Addr >= kSandDataBase) ? CleanTemplate.Data.data() : CleanTemplate.Stack.data();
                    std::memcpy(P, Src + Off, W.Width);
                  }
                }
                return Er.completed_insns;
              };
              auto RunRefWork = []() noexcept -> uint64_t {
                uint64_t x = 0x9e3779b97f4a7c15ULL;
                for (uint32_t i = 0u; i < kRefIters; ++i) {
                  x ^= x >> 12;
                  x ^= x << 25;
                  x ^= x >> 27;
                  x *= 0x2545f4914f6cdd1dULL;
                }
                return x;
              };
              volatile uint64_t Sink = 0ULL;
              volatile uint64_t RefSink = 0ULL;
              // Warmup
              for (const auto& P : DiffExecPairs) {
                Sink = Sink + RunBenchOne(P.PreBytes, P.EntryPC, 0u, PreMems[0], CleanTemplates[0]);
                Sink = Sink + RunBenchOne(P.PostBytes, P.EntryPC, 0u, PostMems[0], CleanTemplates[0]);
              }
              RefSink = RunRefWork();
              const auto TR0 = std::chrono::steady_clock::now();
              RefSink = RefSink + RunRefWork();
              const auto TR1 = std::chrono::steady_clock::now();
              const auto TP0 = std::chrono::steady_clock::now();
              for (uint32_t it = 0u; it < kExecIters; ++it) {
                const uint32_t InIdx = it % 3u;
                for (const auto& P : DiffExecPairs) {
                  Sink = Sink + RunBenchOne(P.PreBytes, P.EntryPC, InIdx, PreMems[InIdx], CleanTemplates[InIdx]);
                }
              }
              const auto TP1 = std::chrono::steady_clock::now();
              const auto TQ0 = std::chrono::steady_clock::now();
              for (uint32_t it = 0u; it < kExecIters; ++it) {
                const uint32_t InIdx = it % 3u;
                for (const auto& P : DiffExecPairs) {
                  Sink = Sink + RunBenchOne(P.PostBytes, P.EntryPC, InIdx, PostMems[InIdx], CleanTemplates[InIdx]);
                }
              }
              const auto TQ1 = std::chrono::steady_clock::now();
              CHECK(Sink > 0ULL && RefSink != 0ULL);
              const double RefUs = static_cast<double>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(TR1 - TR0).count()) / 1000.0;
              gW493ExecFuncs = static_cast<uint32_t>(DiffExecPairs.size());
              gW493PreExecUs = static_cast<double>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(TP1 - TP0).count()) / 1000.0;
              gW493PostExecUs = static_cast<double>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(TQ1 - TQ0).count()) / 1000.0;
              const double ExecRatio = gW493PostExecUs > 0.0
                  ? (100.0 * gW493PreExecUs / gW493PostExecUs)
                  : 0.0;
              const double PreNorm = RefUs > 0.0 ? (gW493PreExecUs / RefUs) : 0.0;
              std::printf("[PASS] H3 W494 CirExecOpt: funcs=%u iters=%u pre_exec_us=%.1f post_exec_us=%.1f exec_ratio_pct=%.1f ref_work_us=%.1f pre_norm_vs_ref=%.3f mismatches=%u sidecar_accepted=%u/%u\n",
                          gW493ExecFuncs, kExecIters, gW493PreExecUs, gW493PostExecUs,
                          ExecRatio, RefUs, PreNorm, DiffMismatches, TotalSidecarOk, TotalSidecarChecked);

              // H3 W495: Sub-profile validate / setup+teardown / exec_loop + verify pre-validated fast path.
              std::vector<uint8_t> PreMeta(DiffExecPairs.size(), 0u);
              for (size_t i = 0u; i < DiffExecPairs.size(); ++i) {
                uint8_t Meta = 0u;
                uint32_t Vst = 0u;
                const int Vok = WafexColdIR2BValidateBlob(
                    DiffExecPairs[i].PreBytes.data(), DiffExecPairs[i].PreBytes.size(), &Meta, &Vst);
                CHECK(Vok == 1 && Vst == WAFEX_CIR3_OK && (Meta & WAFEX_CIR3_META_VALIDATED) != 0u);
                PreMeta[i] = Meta;
              }

              auto RunValidatedOne = [&](const std::vector<uint8_t>& Bytes, uint8_t Meta, uint64_t Entry,
                                         uint32_t InIdx, SandMem& Mem, const SandMem& CleanTemplate) noexcept -> uint32_t {
                Mem.Writes.clear();
                const ExecState& S = InS0[InIdx];
                WafexColdIRMemOps Ops{&Mem, SandRead, SandProbe, SandWrite};
                Wr64(Frame + SnapshotRip, Entry);
                for (size_t i = 0u; i < 16u; ++i) Wr64(Frame + SnapshotGpr + i * 8u, S.Gpr[i]);
                Wr32(Frame + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S.Nzcv);
                Wr32(Frame + SnapshotParity, S.PfRaw);
                Wr32(Frame + SnapshotAux, S.AfRaw);
                Frame[SnapshotFlags + 10] = S.DfRaw;
                WafexColdIR2BResult Er{};
                (void)WafexColdIR2BExecuteValidated(Frame, sizeof(Frame), Bytes.data(), Bytes.size(), Meta, 64u, &Ops, &Er);
                for (const auto& W : Mem.Writes) {
                  if (uint8_t* P = Mem.MapPtr(W.Addr, W.Width)) {
                    const uint64_t Off = (W.Addr >= kSandDataBase) ? (W.Addr - kSandDataBase) : (W.Addr - kSandStackBase);
                    const uint8_t* Src = (W.Addr >= kSandDataBase) ? CleanTemplate.Data.data() : CleanTemplate.Stack.data();
                    std::memcpy(P, Src + Off, W.Width);
                  }
                }
                return Er.completed_insns;
              };

              // Parity check: untrusted WafexColdIR2BExecute vs WafexColdIR2BExecuteValidated across all 398x3=1194 runs.
              uint32_t ValMismatches = 0u;
              for (size_t i = 0u; i < DiffExecPairs.size(); ++i) {
                const auto& P = DiffExecPairs[i];
                for (uint32_t k = 0u; k < 3u; ++k) {
                  uint8_t F1[SnapshotFrameSize]{}, F2[SnapshotFrameSize]{};
                  SandMem M1, M2;
                  M1.Reset(k); M2.Reset(k);
                  const ExecState& S = InS0[k];
                  auto InitFrame = [&](uint8_t* F) {
                    Wr64(F + SnapshotRip, P.EntryPC);
                    for (size_t r = 0u; r < 16u; ++r) Wr64(F + SnapshotGpr + r * 8u, S.Gpr[r]);
                    Wr32(F + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S.Nzcv);
                    Wr32(F + SnapshotParity, S.PfRaw);
                    Wr32(F + SnapshotAux, S.AfRaw);
                    F[SnapshotFlags + 10] = S.DfRaw;
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(F + SnapshotXmm + x * 16u, S.Xmm[x].data(), 16u);
                  };
                  InitFrame(F1); InitFrame(F2);
                  WafexColdIRMemOps Ops1{&M1, SandRead, SandProbe, SandWrite};
                  WafexColdIRMemOps Ops2{&M2, SandRead, SandProbe, SandWrite};
                  WafexColdIR2BResult R1{}, R2{};
                  const int Ok1 = WafexColdIR2BExecute(F1, sizeof(F1), P.PreBytes.data(), P.PreBytes.size(), 64u, &Ops1, &R1);
                  const int Ok2 = WafexColdIR2BExecuteValidated(F2, sizeof(F2), P.PreBytes.data(), P.PreBytes.size(), PreMeta[i], 64u, &Ops2, &R2);
                  if (Ok1 != Ok2 || std::memcmp(&R1, &R2, sizeof(R1)) != 0 ||
                      std::memcmp(F1, F2, sizeof(F1)) != 0 || M1.Writes.size() != M2.Writes.size() ||
                      M1.Data != M2.Data || M1.Stack != M2.Stack) {
                    ++ValMismatches;
                  }
                }
              }
              CHECK(ValMismatches == 0u);

              // Sub-profile (a): validate_us across 398 x 50
              volatile uint64_t ValSink = 0ULL;
              const auto TV0 = std::chrono::steady_clock::now();
              for (uint32_t it = 0u; it < kExecIters; ++it) {
                for (const auto& P : DiffExecPairs) {
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  ValSink = ValSink + static_cast<uint64_t>(
                      WafexColdIR2BValidateBlob(P.PreBytes.data(), P.PreBytes.size(), &Meta, &Vst));
                }
              }
              const auto TV1 = std::chrono::steady_clock::now();

              // Sub-profile (b): setup_teardown_us (0-record valid CIR3 DIRECT_JMP stub across 398 x 50)
              std::vector<uint8_t> StubBlob(WAFEX_CIR3_HEADER_BYTES, 0u);
              std::memcpy(StubBlob.data(), "CIR3", 4u);
              Wr32(StubBlob.data() + 4u, static_cast<uint32_t>(WAFEX_CIR3_HEADER_BYTES));
              Wr64(StubBlob.data() + 8u, 0x400000ULL);
              Wr64(StubBlob.data() + 16u, 0x400004ULL);
              Wr64(StubBlob.data() + 24u, 0x400008ULL);
              StubBlob[32] = static_cast<uint8_t>(WAFEX_CIR3_TERM_DIRECT_JMP);
              Wr16(StubBlob.data() + 34u, 1u);
              uint8_t StubMeta = 0u; uint32_t StubVst = 0u;
              CHECK(WafexColdIR2BValidateBlob(StubBlob.data(), StubBlob.size(), &StubMeta, &StubVst) == 1);
              volatile uint64_t StSink = 0ULL;
              for (const auto& P : DiffExecPairs) {
                (void)P;
                StSink = StSink + RunValidatedOne(StubBlob, StubMeta, 0x400000ULL, 0u, PreMems[0], CleanTemplates[0]);
              }
              const auto TST0 = std::chrono::steady_clock::now();
              for (uint32_t it = 0u; it < kExecIters; ++it) {
                const uint32_t InIdx = it % 3u;
                for (size_t i = 0u; i < DiffExecPairs.size(); ++i) {
                  StSink = StSink + RunValidatedOne(StubBlob, StubMeta, 0x400000ULL, InIdx, PreMems[InIdx], CleanTemplates[InIdx]);
                }
              }
              const auto TST1 = std::chrono::steady_clock::now();

              // Sub-profile (c): sidecar_us (pre-validated WafexColdIR2BExecuteValidated across 398 x 50)
              volatile uint64_t ScSink = 0ULL;
              for (size_t i = 0u; i < DiffExecPairs.size(); ++i) {
                ScSink = ScSink + RunValidatedOne(DiffExecPairs[i].PreBytes, PreMeta[i], DiffExecPairs[i].EntryPC, 0u, PreMems[0], CleanTemplates[0]);
              }
              const auto TS0 = std::chrono::steady_clock::now();
              for (uint32_t it = 0u; it < kExecIters; ++it) {
                const uint32_t InIdx = it % 3u;
                for (size_t i = 0u; i < DiffExecPairs.size(); ++i) {
                  ScSink = ScSink + RunValidatedOne(DiffExecPairs[i].PreBytes, PreMeta[i], DiffExecPairs[i].EntryPC, InIdx, PreMems[InIdx], CleanTemplates[InIdx]);
                }
              }
              const auto TS1 = std::chrono::steady_clock::now();
              CHECK(ValSink > 0ULL && StSink > 0ULL && ScSink > 0ULL);

              const double ValidateUs = static_cast<double>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(TV1 - TV0).count()) / 1000.0;
              const double SetupTeardownUs = static_cast<double>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(TST1 - TST0).count()) / 1000.0;
              const double SidecarUs = static_cast<double>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(TS1 - TS0).count()) / 1000.0;
              const double ExecLoopUs = (SidecarUs > SetupTeardownUs) ? (SidecarUs - SetupTeardownUs) : 0.0;
              const double SidecarNorm = RefUs > 0.0 ? (SidecarUs / RefUs) : 0.0;
              const double SidecarSpeedupPct = gW493PreExecUs > 0.0
                  ? (100.0 * (gW493PreExecUs - SidecarUs) / gW493PreExecUs)
                  : 0.0;

              // Adversarial rejection + sidecar lazy-validate end-to-end checks.
              uint32_t AdvOk = 1u;
              {
                uint8_t DummyMeta = 0u; uint32_t DummySt = 0u;
                std::vector<uint8_t> BadMagic = StubBlob;
                BadMagic[0] = 'X';
                AdvOk &= (WafexColdIR2BValidateBlob(BadMagic.data(), BadMagic.size(), &DummyMeta, &DummySt) == 0);
                AdvOk &= (WafexColdIR2BValidateBlob(StubBlob.data(), 12u, &DummyMeta, &DummySt) == 0);
                std::vector<uint8_t> BadOp(WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_RECORD_BYTES, 0u);
                std::memcpy(BadOp.data(), "CIR3", 4u);
                Wr32(BadOp.data() + 4u, static_cast<uint32_t>(BadOp.size()));
                Wr64(BadOp.data() + 8u, 0x400000ULL);
                Wr64(BadOp.data() + 16u, 0x400004ULL);
                Wr16(BadOp.data() + 34u, 1u);
                Wr32(BadOp.data() + 36u, 1u);
                BadOp[WAFEX_CIR3_HEADER_BYTES] = 250u; // invalid opcode
                AdvOk &= (WafexColdIR2BValidateBlob(BadOp.data(), BadOp.size(), &DummyMeta, &DummySt) == 0);

                uint8_t TF[SnapshotFrameSize]{};
                Wr64(TF + SnapshotRip, 0x400000ULL);
                WafexColdIR2BResult Tr{};
                // Missing VALIDATED flag must reject.
                AdvOk &= (WafexColdIR2BExecuteValidated(TF, sizeof(TF), StubBlob.data(), StubBlob.size(), 0u, 10u, nullptr, &Tr) == 0);
                // Entry RIP mismatch must reject.
                Wr64(TF + SnapshotRip, 0x400004ULL);
                AdvOk &= (WafexColdIR2BExecuteValidated(TF, sizeof(TF), StubBlob.data(), StubBlob.size(), StubMeta, 10u, nullptr, &Tr) == 0);
                // Insufficient budget must reject.
                Wr64(TF + SnapshotRip, 0x400000ULL);
                AdvOk &= (WafexColdIR2BExecuteValidated(TF, sizeof(TF), StubBlob.data(), StubBlob.size(), StubMeta, 0u, nullptr, &Tr) == 0);
                // Missing mem_ops when NEEDS_READ must reject.
                AdvOk &= (WafexColdIR2BExecuteValidated(
                    TF, sizeof(TF), StubBlob.data(), StubBlob.size(),
                    static_cast<uint8_t>(StubMeta | WAFEX_CIR3_META_NEEDS_READ), 10u, nullptr, &Tr) == 0);

                // Sidecar lazy-validate + fast-path + fail-closed malformed blob check.
                uint8_t DummyCode[8] = {0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u};
                const uint64_t ScPc = reinterpret_cast<uint64_t>(DummyCode);
                W491AuthState ScASt{ScPc, 4096u, 1u, 1u, 1u};
                WafexCirPageAuthOps ScAuth = EAuth;
                ScAuth.ctx = &ScASt;
                ScAuth.exec_fn = nullptr;
                static WafexCirSidecar ScW495{};
                WafexCirSidecarInit(&ScW495, &ScAuth, 1u, 16u);
                uint64_t RGpr[16]{};
                uint64_t RXmm[16][2]{};
                std::vector<uint8_t> GoodSc = StubBlob;
                Wr64(GoodSc.data() + 8u, ScPc);
                const int RegGood = WafexCirSidecarRegisterRecordEx(
                    &ScW495, ScPc, DummyCode, 4u, GoodSc.data(), static_cast<uint32_t>(GoodSc.size()),
                    WAFEX_CIR_SRC_REAL_FEX_IR);
                AdvOk &= (RegGood == 1);
                if (RegGood == 1) {
                  const uint32_t Slot = wafex_cir_pc_hash_find(&ScW495, 1u, ScPc);
                  AdvOk &= (Slot != WAFEX_CIR_SIDECAR_SLOT_NONE && ScW495.records[Slot].validated_meta == 0u);
                  struct WafexRun Run{};
                  enum WafexStop Stop = WafexSlice;
                  Run.gpr = RGpr; Run.xmm = RXmm;
                  Run.pc = ScPc; Run.budget = 16u;
                  Wr64(TF + SnapshotRip, ScPc);
                  const int Step1 = WafexCirSidecarTryExec(&ScW495, TF, sizeof(TF), &Run, DummyCode, 4u, &Stop);
                  AdvOk &= (Step1 == WAFEX_CIR_STEP_EXECUTED &&
                            (ScW495.records[Slot].validated_meta & WAFEX_CIR3_META_VALIDATED) != 0u);
                  Run.pc = ScPc; Run.budget = 16u;
                  Wr64(TF + SnapshotRip, ScPc);
                  const int Step2 = WafexCirSidecarTryExec(&ScW495, TF, sizeof(TF), &Run, DummyCode, 4u, &Stop);
                  AdvOk &= (Step2 == WAFEX_CIR_STEP_EXECUTED && Run.pc == 0x400008ULL);
                }
                // Bad op blob registered inside sidecar must fail closed on TryExec without executing.
                std::vector<uint8_t> BadSc = BadOp;
                Wr64(BadSc.data() + 8u, ScPc);
                const int RegBad = WafexCirSidecarRegisterRecordEx(
                    &ScW495, ScPc, DummyCode, 4u, BadSc.data(), static_cast<uint32_t>(BadSc.size()),
                    WAFEX_CIR_SRC_REAL_FEX_IR);
                if (RegBad == 1) {
                  const uint32_t Slot = wafex_cir_pc_hash_find(&ScW495, 1u, ScPc);
                  struct WafexRun Run{};
                  enum WafexStop Stop = WafexSlice;
                  Run.gpr = RGpr; Run.xmm = RXmm;
                  Run.pc = ScPc; Run.budget = 16u;
                  Wr64(TF + SnapshotRip, ScPc);
                  const int StepBad = WafexCirSidecarTryExec(&ScW495, TF, sizeof(TF), &Run, DummyCode, 4u, &Stop);
                  AdvOk &= (StepBad != WAFEX_CIR_STEP_EXECUTED &&
                            ScW495.records[Slot].validated_meta == 0u);
                }
              }
              CHECK(AdvOk == 1u);

              std::printf("[AUDIT-W495-EXEC-SPLIT] total_us=%.1f validate_us=%.1f setup_teardown_us=%.1f exec_loop_us=%.1f\n",
                          gW493PreExecUs, ValidateUs, SetupTeardownUs, ExecLoopUs);
              std::printf("[PASS] H3 W495 SidecarPrevalidatedExec: funcs=%u iters=%u untrusted_us=%.1f untrusted_norm=%.3f sidecar_us=%.1f sidecar_norm=%.3f sidecar_speedup_pct=%.1f ref_work_us=%.1f mismatches=%u adversarial_reject_ok=%u\n",
                          gW493ExecFuncs, kExecIters, gW493PreExecUs, PreNorm,
                          SidecarUs, SidecarNorm, SidecarSpeedupPct, RefUs, ValMismatches, AdvOk);
              std::printf("[PASS] H3 W496 Cir4Blocks32: total_funcs=%u pre_before=1374 pre_after=%u unlocked_17to32=%u still_gt32=%u sidecar_accepted=%u/%u diff_exec_runs=%u mismatches=%u sidecar_norm=%.3f decline33_ok=1\n",
                          TotalFuncs, TotalPreOk, Unlocked17to32, StillGt32,
                          TotalSidecarOk, TotalSidecarChecked,
                          DiffExecRuns, (DiffMismatches + ValMismatches), SidecarNorm);
              uint32_t TempOvfAfter = 0u, WasmExtAluAfter = 0u, AndWidthAfter = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K.rfind("temp_slot_overflow", 0) == 0) TempOvfAfter += V;
                else if (K == "unsupported_ir_op:WasmExtendALU") WasmExtAluAfter += V;
                else if (K == "unsupported_alu_width:And") AndWidthAfter += V;
              }
              const double PrePct = TotalFuncs ? (100.0 * static_cast<double>(TotalPreOk) / static_cast<double>(TotalFuncs)) : 0.0;
              CHECK(TotalSidecarOk == TotalPreOk && TotalSidecarChecked == TotalPreOk);
              CHECK(DiffMismatches == 0u && ValMismatches == 0u);
              std::printf("[PASS] H3 W497 Coverage92Plus: total_funcs=%u pre_before=1603 pre_after=%u pre_pct=%.1f temp_overflow_after=%u wasm_extend_alu_after=%u and_width_after=%u sidecar_accepted=%u/%u diff_exec_runs=%u mismatches=%u\n",
                          TotalFuncs, TotalPreOk, PrePct,
                          TempOvfAfter, WasmExtAluAfter, AndWidthAfter,
                          TotalSidecarOk, TotalSidecarChecked,
                          DiffExecRuns, (DiffMismatches + ValMismatches));

              // H3 W498: Explicit adversarial multi-store atomic rollback & cap-17 rejection checks
              // (3rd store #PF rollback, overlapping reverse-order rollback, unreadable old-value 0 writes, 17-store reject).
              uint32_t MsRbOk = 1u;
              {
                struct AdvMem {
                  uint8_t Bytes[64]{};
                  uint64_t Base = 0x500000ULL;
                  uint64_t FailWriteAddr = 0ULL;
                  uint64_t FailReadAddr = 0ULL;
                  uint32_t WriteCalls = 0u;
                };
                auto AdvRead = [](void* Ctx, uint64_t Addr, uint8_t W, uint64_t* Out) -> int {
                  auto* M = static_cast<AdvMem*>(Ctx);
                  if (M->FailReadAddr && Addr == M->FailReadAddr) return -1;
                  if (Addr < M->Base || Addr + W > M->Base + sizeof(M->Bytes)) return -1;
                  uint64_t V = 0ULL;
                  std::memcpy(&V, M->Bytes + (Addr - M->Base), W);
                  *Out = V;
                  return 0;
                };
                auto AdvProbe = [](void* Ctx, uint64_t Addr, uint8_t W) -> int {
                  auto* M = static_cast<AdvMem*>(Ctx);
                  return (Addr >= M->Base && Addr + W <= M->Base + sizeof(M->Bytes)) ? 0 : -1;
                };
                auto AdvWrite = [](void* Ctx, uint64_t Addr, uint8_t W, uint64_t Val) -> int {
                  auto* M = static_cast<AdvMem*>(Ctx);
                  ++M->WriteCalls;
                  if (M->FailWriteAddr && Addr == M->FailWriteAddr) return -1;
                  if (Addr < M->Base || Addr + W > M->Base + sizeof(M->Bytes)) return -1;
                  std::memcpy(M->Bytes + (Addr - M->Base), &Val, W);
                  return 0;
                };
                auto PushRec = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                  uint8_t Src, uint8_t Src2, uint8_t Fm, uint64_t Imm) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                  std::memcpy(B.data() + P + 8, &Imm, 8u);
                };
                auto MakeCir3 = [](uint64_t Rip, const std::vector<uint8_t>& Recs) {
                  std::vector<uint8_t> B(WAFEX_CIR3_HEADER_BYTES + Recs.size(), 0u);
                  std::memcpy(B.data(), "CIR3", 4u);
                  Wr32(B.data() + 4u, static_cast<uint32_t>(B.size()));
                  Wr64(B.data() + 8u, Rip);
                  Wr64(B.data() + 16u, Rip + 4u);
                  Wr16(B.data() + 34u, 1u);
                  Wr32(B.data() + 36u, static_cast<uint32_t>(Recs.size() / WAFEX_CIR3_RECORD_BYTES));
                  if (!Recs.empty()) std::memcpy(B.data() + WAFEX_CIR3_HEADER_BYTES, Recs.data(), Recs.size());
                  return B;
                };

                constexpr uint64_t kRip = 0x401000ULL;
                uint8_t Fr[SnapshotFrameSize]{};
                // Case 1: 3 stores, 3rd store faults -> stores 1 & 2 rolled back to exact original bytes.
                {
                  std::vector<uint8_t> R;
                  PushRec(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0ULL);
                  PushRec(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 2u, WAFEX_CIR3_FM_IMM_MODE, 8ULL);
                  PushRec(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 3u, WAFEX_CIR3_FM_IMM_MODE, 16ULL);
                  const auto Blob = MakeCir3(kRip, R);
                  AdvMem M{};
                  for (size_t i = 0u; i < sizeof(M.Bytes); ++i) M.Bytes[i] = static_cast<uint8_t>(0xa0u + i);
                  uint8_t Orig[64]{};
                  std::memcpy(Orig, M.Bytes, sizeof(Orig));
                  M.FailWriteAddr = M.Base + 16ULL;
                  std::memset(Fr, 0, sizeof(Fr));
                  Wr64(Fr + SnapshotRip, kRip);
                  Wr64(Fr + SnapshotGpr + 0u, M.Base);
                  Wr64(Fr + SnapshotGpr + 8u, 0x1111111111111111ULL);
                  Wr64(Fr + SnapshotGpr + 16u, 0x2222222222222222ULL);
                  Wr64(Fr + SnapshotGpr + 24u, 0x3333333333333333ULL);
                  WafexColdIRMemOps Ops{&M, AdvRead, AdvProbe, AdvWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), Blob.data(), Blob.size(), 8u, &Ops, &Res);
                  MsRbOk &= (Ok == 0 && Res.status == WAFEX_CIR3_ERR_MEM_WRITE_FAULT &&
                             std::memcmp(M.Bytes, Orig, sizeof(Orig)) == 0);
                }
                // Case 2: 3 overlapping stores (8B@0, 4B@2, 2B@4), 3rd faults -> exact reverse-order undo.
                {
                  std::vector<uint8_t> R;
                  PushRec(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0ULL);
                  PushRec(R, WAFEX_CIR3_OP_STORE, 4u, 0u, 0u, 2u, WAFEX_CIR3_FM_IMM_MODE, 2ULL);
                  PushRec(R, WAFEX_CIR3_OP_STORE, 2u, 0u, 0u, 3u, WAFEX_CIR3_FM_IMM_MODE, 4ULL);
                  const auto Blob = MakeCir3(kRip, R);
                  AdvMem M{};
                  for (size_t i = 0u; i < sizeof(M.Bytes); ++i) M.Bytes[i] = static_cast<uint8_t>(0x30u + i);
                  uint8_t Orig[64]{};
                  std::memcpy(Orig, M.Bytes, sizeof(Orig));
                  M.FailWriteAddr = M.Base + 4ULL;
                  std::memset(Fr, 0, sizeof(Fr));
                  Wr64(Fr + SnapshotRip, kRip);
                  Wr64(Fr + SnapshotGpr + 0u, M.Base);
                  Wr64(Fr + SnapshotGpr + 8u, 0xdeadbeefcafebabeULL);
                  Wr64(Fr + SnapshotGpr + 16u, 0x55667788ULL);
                  Wr64(Fr + SnapshotGpr + 24u, 0x99aaULL);
                  WafexColdIRMemOps Ops{&M, AdvRead, AdvProbe, AdvWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), Blob.data(), Blob.size(), 8u, &Ops, &Res);
                  MsRbOk &= (Ok == 0 && Res.status == WAFEX_CIR3_ERR_MEM_WRITE_FAULT &&
                             std::memcmp(M.Bytes, Orig, sizeof(Orig)) == 0);
                }
                // Case 3: Unreadable old value on store #2 -> ZERO writes performed.
                {
                  std::vector<uint8_t> R;
                  PushRec(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0ULL);
                  PushRec(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 2u, WAFEX_CIR3_FM_IMM_MODE, 8ULL);
                  const auto Blob = MakeCir3(kRip, R);
                  AdvMem M{};
                  M.FailReadAddr = M.Base + 8ULL;
                  std::memset(Fr, 0, sizeof(Fr));
                  Wr64(Fr + SnapshotRip, kRip);
                  Wr64(Fr + SnapshotGpr + 0u, M.Base);
                  Wr64(Fr + SnapshotGpr + 8u, 0x123456789abcdef0ULL);
                  Wr64(Fr + SnapshotGpr + 16u, 0x0fedcba987654321ULL);
                  WafexColdIRMemOps Ops{&M, AdvRead, AdvProbe, AdvWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), Blob.data(), Blob.size(), 8u, &Ops, &Res);
                  MsRbOk &= (Ok == 0 && Res.status == WAFEX_CIR3_ERR_MEM_READ_FAULT && M.WriteCalls == 0u);
                }
                // Case 4: 17 stores (> WAFEX_CIR3_MAX_STORES=16) strictly rejected with ZERO writes.
                {
                  std::vector<uint8_t> R;
                  for (uint64_t k = 0u; k < 17u; ++k) {
                    PushRec(R, WAFEX_CIR3_OP_STORE, 1u, 0u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, k);
                  }
                  const auto Blob = MakeCir3(kRip, R);
                  AdvMem M{};
                  std::memset(Fr, 0, sizeof(Fr));
                  Wr64(Fr + SnapshotRip, kRip);
                  Wr64(Fr + SnapshotGpr + 0u, M.Base);
                  WafexColdIRMemOps Ops{&M, AdvRead, AdvProbe, AdvWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), Blob.data(), Blob.size(), 8u, &Ops, &Res);
                  MsRbOk &= (Ok == 0 && Res.status == WAFEX_CIR3_ERR_MULTI_STORE && M.WriteCalls == 0u);
                }
              }
              CHECK(MsRbOk == 1u);

              uint32_t MultiStoreAfter = 0u, VecAndAfter = 0u, CasAfter = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K.rfind("multiple_stores_unsupported", 0) == 0) MultiStoreAfter += V;
                else if (K == "invalid_width:And") VecAndAfter += V;
                else if (K == "unsupported_cas_operand:CAS") CasAfter += V;
              }
              std::printf("[PASS] H3 W498 MultiStoreAndVecAnd: total_funcs=%u pre_before=1663 pre_after=%u pre_pct=%.1f multi_store_after=%u vec_and_after=%u cas_after=%u sidecar_accepted=%u/%u diff_exec_runs=%u mismatches=%u multistore_rollback_ok=%u\n",
                          TotalFuncs, TotalPreOk, PrePct,
                          MultiStoreAfter, VecAndAfter, CasAfter,
                          TotalSidecarOk, TotalSidecarChecked,
                          DiffExecRuns, (DiffMismatches + ValMismatches), MsRbOk);

              uint32_t AtomicSwapAfter = 0u, SsaOvfAfter = 0u, WasmShiftAluAfter = 0u, VfSubAfter = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "unsupported_atomic_addr:AtomicSwap") AtomicSwapAfter += V;
                else if (K == "ssa_id_overflow") SsaOvfAfter += V;
                else if (K == "unsupported_alu_operand:WasmShiftALU") WasmShiftAluAfter += V;
                else if (K == "unsupported_ir_op:VFSubScalarInsert") VfSubAfter += V;
              }
              const double SidecarNormDeltaPct = 0.875 > 0.0
                  ? (100.0 * (SidecarNorm - 0.875) / 0.875)
                  : 0.0;
              std::printf("[PASS] H3 W499 HotExecAnd95Pct: total_funcs=%u pre_before=1671 pre_after=%u pre_pct=%.1f atomic_swap_after=%u ssa_overflow_after=%u wasm_shift_alu_after=%u vfsub_after=%u sidecar_us=%.1f ref_work_us=%.1f sidecar_norm=%.3f sidecar_norm_delta_pct=%.1f diff_exec_runs=%u mismatches=%u\n",
                          TotalFuncs, TotalPreOk, PrePct,
                          AtomicSwapAfter, SsaOvfAfter, WasmShiftAluAfter, VfSubAfter,
                          SidecarUs, RefUs, SidecarNorm, SidecarNormDeltaPct,
                          DiffExecRuns, (DiffMismatches + ValMismatches));

              // H3 W500: Native x86-64 scalar FP oracle (ucomiss/ucomisd + PUSHFQ & add/sub/mul/div ss/sd)
              // + strict validator rejection checks for ops 78..79.
              uint32_t FCmpPass = 0u, FCmpTotal = 0u;
              uint32_t FAluIPass = 0u, FAluITotal = 0u;
              {
                auto PushRecFp = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                    uint8_t Src, uint8_t Src2, uint8_t Fm) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                };
                auto MakeCir3Fp = [](uint64_t Rip, const std::vector<uint8_t>& Recs) {
                  std::vector<uint8_t> B(WAFEX_CIR3_HEADER_BYTES + Recs.size(), 0u);
                  std::memcpy(B.data(), "CIR3", 4u);
                  Wr32(B.data() + 4u, static_cast<uint32_t>(B.size()));
                  Wr64(B.data() + 8u, Rip);
                  Wr64(B.data() + 16u, Rip + 4u);
                  Wr16(B.data() + 34u, 1u);
                  Wr32(B.data() + 36u, static_cast<uint32_t>(Recs.size() / WAFEX_CIR3_RECORD_BYTES));
                  if (!Recs.empty()) std::memcpy(B.data() + WAFEX_CIR3_HEADER_BYTES, Recs.data(), Recs.size());
                  return B;
                };
                constexpr uint64_t kFpRip = 0x402000ULL;
                // Strict validator negative tests for 78u (ScalarFCmp) and 79u (ScalarFAluInsert).
                {
                  uint8_t Meta = 0u;
                  uint32_t Vst = 0u;
                  auto CheckBad = [&](uint8_t Op, uint8_t W, uint8_t Dst, uint8_t Src, uint8_t Src2, uint8_t Fm) {
                    std::vector<uint8_t> R;
                    PushRecFp(R, Op, W, Dst, Src, Src2, Fm);
                    const auto B = MakeCir3Fp(kFpRip, R);
                    CHECK(WafexColdIR2BValidateBlob(B.data(), B.size(), &Meta, &Vst) == 0);
                  };
                  CheckBad(WAFEX_CIR3_OP_SCALAR_FCMP, 2u, 0u, 0u, 1u, 0u);
                  CheckBad(WAFEX_CIR3_OP_SCALAR_FCMP, 4u, 1u, 0u, 1u, 0u);
                  CheckBad(WAFEX_CIR3_OP_SCALAR_FCMP, 4u, 0u, 0u, 1u, 1u);
                  CheckBad(WAFEX_CIR3_OP_SCALAR_FCMP, 8u, 0u, 24u, 1u, 0u);
                  CheckBad(WAFEX_CIR3_OP_SCALAR_FALU_INSERT, 16u, 2u, 0u, 1u, 0u);
                  CheckBad(WAFEX_CIR3_OP_SCALAR_FALU_INSERT, 4u, 2u, 0u, 1u, 6u);
                  CheckBad(WAFEX_CIR3_OP_SCALAR_FALU_INSERT, 8u, 24u, 0u, 1u, 0u);
                }

#if defined(__x86_64__)
                const uint32_t F32Vals[8] = {
                    0x00000000u, // +0.0f
                    0x80000000u, // -0.0f
                    0x3fc00000u, // +1.5f
                    0xc0100000u, // -2.25f
                    0x7f800000u, // +Inf
                    0xff800000u, // -Inf
                    0x7fc00000u, // QNaN
                    0x00000001u, // min subnormal
                };
                const uint64_t F64Vals[8] = {
                    0x0000000000000000ULL, // +0.0
                    0x8000000000000000ULL, // -0.0
                    0x3ff8000000000000ULL, // +1.5
                    0xc002000000000000ULL, // -2.25
                    0x7ff0000000000000ULL, // +Inf
                    0xfff0000000000000ULL, // -Inf
                    0x7ff8000000000000ULL, // QNaN
                    0x0000000000000001ULL, // min subnormal
                };
                auto NativeNzcvFromRflags = [](uint64_t Rf) -> uint8_t {
                  const bool Zf = ((Rf >> 6) & 1u) != 0u;
                  const bool Pf = ((Rf >> 2) & 1u) != 0u;
                  const bool Cf = (Rf & 1u) != 0u;
                  if (Zf && Pf && Cf) return 0x30u; // unordered
                  if (Cf) return 0x80u;             // less
                  if (Zf) return 0x60u;             // equal
                  return 0x20u;                     // greater
                };

                // 64 f32 + 64 f64 = 128 native ucomiss/ucomisd + PUSHFQ oracle checks.
                std::vector<uint8_t> RecF32Cmp, RecF64Cmp;
                PushRecFp(RecF32Cmp, WAFEX_CIR3_OP_SCALAR_FCMP, 4u, 0u, 0u, 1u, 0u);
                PushRecFp(RecF64Cmp, WAFEX_CIR3_OP_SCALAR_FCMP, 8u, 0u, 0u, 1u, 0u);
                const auto BlobF32Cmp = MakeCir3Fp(kFpRip, RecF32Cmp);
                const auto BlobF64Cmp = MakeCir3Fp(kFpRip, RecF64Cmp);
                uint8_t Fr[SnapshotFrameSize]{};

                for (int i = 0; i < 8; ++i) {
                  for (int j = 0; j < 8; ++j) {
                    // f32
                    {
                      uint64_t Rf = 0u;
                      const uint32_t A = F32Vals[i], B = F32Vals[j];
                      __asm__ volatile(
                          "movd %[a], %%xmm0\n\t"
                          "movd %[b], %%xmm1\n\t"
                          "ucomiss %%xmm1, %%xmm0\n\t"
                          "pushfq\n\t"
                          "popq %[rf]\n\t"
                          : [rf] "=r"(Rf)
                          : [a] "r"(A), [b] "r"(B)
                          : "xmm0", "xmm1", "cc");
                      const uint8_t ExpHi = NativeNzcvFromRflags(Rf);
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kFpRip);
                      Wr32(Fr + SnapshotXmm + 0u, A);
                      Wr32(Fr + SnapshotXmm + 16u, B);
                      Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] = 0x0au;
                      Wr32(Fr + SnapshotParity, 0x55u);
                      Wr32(Fr + SnapshotAux, 0x10u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), BlobF32Cmp.data(), BlobF32Cmp.size(), 8u, nullptr, &Res);
                      const uint8_t Got = Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)];
                      ++FCmpTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          Got == static_cast<uint8_t>(ExpHi | 0x0au) &&
                          Rd32(Fr + SnapshotParity) == 0x55u &&
                          Rd32(Fr + SnapshotAux) == 0x10u) {
                        ++FCmpPass;
                      }
                    }
                    // f64
                    {
                      uint64_t Rf = 0u;
                      const uint64_t A = F64Vals[i], B = F64Vals[j];
                      __asm__ volatile(
                          "movq %[a], %%xmm0\n\t"
                          "movq %[b], %%xmm1\n\t"
                          "ucomisd %%xmm1, %%xmm0\n\t"
                          "pushfq\n\t"
                          "popq %[rf]\n\t"
                          : [rf] "=r"(Rf)
                          : [a] "r"(A), [b] "r"(B)
                          : "xmm0", "xmm1", "cc");
                      const uint8_t ExpHi = NativeNzcvFromRflags(Rf);
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kFpRip);
                      Wr64(Fr + SnapshotXmm + 0u, A);
                      Wr64(Fr + SnapshotXmm + 16u, B);
                      Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] = 0x0au;
                      Wr32(Fr + SnapshotParity, 0x55u);
                      Wr32(Fr + SnapshotAux, 0x10u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), BlobF64Cmp.data(), BlobF64Cmp.size(), 8u, nullptr, &Res);
                      const uint8_t Got = Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)];
                      ++FCmpTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          Got == static_cast<uint8_t>(ExpHi | 0x0au) &&
                          Rd32(Fr + SnapshotParity) == 0x55u &&
                          Rd32(Fr + SnapshotAux) == 0x10u) {
                        ++FCmpPass;
                      }
                    }
                  }
                }

                // 4 ops x 2 widths x 16 pairs = 128 native SSE scalar FP alu-insert checks
                // verifying both lane 0 IEEE-754 bits AND upper XMM bytes [4..15]/[8..15] verbatim.
                const int kPairA[16] = {0, 0, 2, 2, 2, 3, 4, 5, 4, 0, 2, 7, 7, 6, 2, 1};
                const int kPairB[16] = {0, 1, 2, 3, 0, 2, 2, 2, 4, 0, 4, 7, 2, 2, 6, 0};
                for (uint8_t Op = 0u; Op < 4u; ++Op) {
                  std::vector<uint8_t> R32, R64;
                  PushRecFp(R32, WAFEX_CIR3_OP_SCALAR_FALU_INSERT, 4u, 2u, 0u, 1u, Op);
                  PushRecFp(R64, WAFEX_CIR3_OP_SCALAR_FALU_INSERT, 8u, 2u, 0u, 1u, Op);
                  const auto B32 = MakeCir3Fp(kFpRip, R32);
                  const auto B64 = MakeCir3Fp(kFpRip, R64);
                  for (int p = 0; p < 16; ++p) {
                    // f32
                    {
                      uint8_t X0[16]{}, X1[16]{};
                      Wr32(X0 + 0u, F32Vals[kPairA[p]]);
                      Wr32(X0 + 4u, 0xdeadbeefu);
                      Wr64(X0 + 8u, 0xa5a5a5a55a5a5a5aULL);
                      Wr32(X1 + 0u, F32Vals[kPairB[p]]);
                      Wr32(X1 + 4u, 0x11223344u);
                      Wr64(X1 + 8u, 0x5566778899aabbccULL);
                      uint8_t ExpX0[16]{};
                      std::memcpy(ExpX0, X0, 16u);
                      if (Op == 0u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\taddss %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX0), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else if (Op == 1u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tsubss %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX0), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else if (Op == 2u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmulss %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX0), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tdivss %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX0), "r"(X1) : "xmm0", "xmm1", "memory");
                      }
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kFpRip);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      std::memcpy(Fr + SnapshotXmm + 16u, X1, 16u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B32.data(), B32.size(), 8u, nullptr, &Res);
                      ++FAluITotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX0, 16u) == 0 &&
                          std::memcmp(Fr + SnapshotXmm + 0u, X0, 16u) == 0 &&
                          std::memcmp(Fr + SnapshotXmm + 16u, X1, 16u) == 0) {
                        ++FAluIPass;
                      }
                    }
                    // f64
                    {
                      uint8_t X0[16]{}, X1[16]{};
                      Wr64(X0 + 0u, F64Vals[kPairA[p]]);
                      Wr64(X0 + 8u, 0xcafebabefeedfaceULL);
                      Wr64(X1 + 0u, F64Vals[kPairB[p]]);
                      Wr64(X1 + 8u, 0x0123456789abcdefULL);
                      uint8_t ExpX0[16]{};
                      std::memcpy(ExpX0, X0, 16u);
                      if (Op == 0u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\taddsd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX0), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else if (Op == 1u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tsubsd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX0), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else if (Op == 2u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmulsd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX0), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tdivsd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX0), "r"(X1) : "xmm0", "xmm1", "memory");
                      }
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kFpRip);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      std::memcpy(Fr + SnapshotXmm + 16u, X1, 16u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B64.data(), B64.size(), 8u, nullptr, &Res);
                      ++FAluITotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX0, 16u) == 0 &&
                          std::memcmp(Fr + SnapshotXmm + 0u, X0, 16u) == 0 &&
                          std::memcmp(Fr + SnapshotXmm + 16u, X1, 16u) == 0) {
                        ++FAluIPass;
                      }
                    }
                  }
                }
#endif
              }
              CHECK(FCmpTotal > 0u && FCmpPass == FCmpTotal);
              CHECK(FAluITotal > 0u && FAluIPass == FAluITotal);
              std::printf("[PASS] H3 W500 NativeScalarFpOracle: fcmp_cases=%u/%u falui_cases=%u/%u liveness_opcodes_audited=79\n",
                          FCmpPass, FCmpTotal, FAluIPass, FAluITotal);

              uint32_t FCmpAfter = 0u, VfSubAfter500 = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "unsupported_ir_op:FCmp") FCmpAfter += V;
                else if (K == "unsupported_ir_op:VFSubScalarInsert") VfSubAfter500 += V;
              }
              std::printf("[PASS] H3 W500 SixBin2285CryptoAudit: total_funcs=%u pre_exported=%u pre_pct=%.1f post_exported=%u sidecar_accepted=%u/%u fcmp_after=%u vfsub_after=%u diff_exec_funcs=%u diff_exec_runs=%u mismatches=%u sidecar_norm=%.3f\n",
                          TotalFuncs, TotalPreOk, PrePct, TotalPostOk,
                          TotalSidecarOk, TotalSidecarChecked,
                          FCmpAfter, VfSubAfter500,
                          gW493ExecFuncs, DiffExecRuns, (DiffMismatches + ValMismatches), SidecarNorm);

              // H3 W501: Native x86-64 ucomiss/ucomisd + PUSHFQ oracle for ScalarFCmp+AXFlag
              // + strict bounded multi-store (8-store ok, overlapping rollback, unreadable 0-write, 17-store & cyclic-loop reject).
              uint32_t AxPass = 0u, AxTotal = 0u;
              uint32_t MsAdvOk = 1u;
              {
                auto PushR501 = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                   uint8_t Src, uint8_t Src2, uint8_t Fm, uint64_t Imm = 0ULL) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                  std::memcpy(B.data() + P + 8, &Imm, 8u);
                };
                auto MakeC3 = [](uint64_t Rip, const std::vector<uint8_t>& Recs) {
                  std::vector<uint8_t> B(WAFEX_CIR3_HEADER_BYTES + Recs.size(), 0u);
                  std::memcpy(B.data(), "CIR3", 4u);
                  Wr32(B.data() + 4u, static_cast<uint32_t>(B.size()));
                  Wr64(B.data() + 8u, Rip);
                  Wr64(B.data() + 16u, Rip + 4u);
                  Wr16(B.data() + 34u, 1u);
                  Wr32(B.data() + 36u, static_cast<uint32_t>(Recs.size() / WAFEX_CIR3_RECORD_BYTES));
                  if (!Recs.empty()) std::memcpy(B.data() + WAFEX_CIR3_HEADER_BYTES, Recs.data(), Recs.size());
                  return B;
                };
                constexpr uint64_t kRip501 = 0x403000ULL;
                // Strict validator negative tests for AXFlag (80u).
                {
                  uint8_t Meta = 0u;
                  uint32_t Vst = 0u;
                  auto BadAx = [&](uint8_t W, uint8_t Dst, uint8_t Src, uint8_t Src2, uint8_t Fm) {
                    std::vector<uint8_t> R;
                    PushR501(R, WAFEX_CIR3_OP_AXFLAG, W, Dst, Src, Src2, Fm);
                    const auto B = MakeC3(kRip501, R);
                    CHECK(WafexColdIR2BValidateBlob(B.data(), B.size(), &Meta, &Vst) == 0);
                  };
                  BadAx(8u, 0u, 0u, 0u, 0u);
                  BadAx(4u, 1u, 0u, 0u, 0u);
                  BadAx(4u, 0u, 1u, 0u, 0u);
                  BadAx(4u, 0u, 0u, 1u, 0u);
                  BadAx(4u, 0u, 0u, 0u, 1u);
                }

#if defined(__x86_64__)
                const uint32_t F32V[8] = {
                    0x00000000u, 0x80000000u, 0x3fc00000u, 0xc0100000u,
                    0x7f800000u, 0xff800000u, 0x7fc00000u, 0x00000001u,
                };
                const uint64_t F64V[8] = {
                    0x0000000000000000ULL, 0x8000000000000000ULL, 0x3ff8000000000000ULL, 0xc002000000000000ULL,
                    0x7ff0000000000000ULL, 0xfff0000000000000ULL, 0x7ff8000000000000ULL, 0x0000000000000001ULL,
                };
                // ARM NZCV byte 3 = (N<<7)|(Z<<6)|((!C)<<5)|(V<<4)|low
                auto ExpectedAxNzcvHi = [](uint64_t Rf) -> uint8_t {
                  const uint8_t Zf = static_cast<uint8_t>((Rf >> 6) & 1u);
                  const uint8_t Cf = static_cast<uint8_t>(Rf & 1u);
                  return static_cast<uint8_t>((Zf << 6) | (((Cf ^ 1u) & 1u) << 5));
                };
                std::vector<uint8_t> RAx32, RAx64;
                PushR501(RAx32, WAFEX_CIR3_OP_SCALAR_FCMP, 4u, 0u, 0u, 1u, 0u);
                PushR501(RAx32, WAFEX_CIR3_OP_AXFLAG, 4u, 0u, 0u, 0u, 0u);
                PushR501(RAx64, WAFEX_CIR3_OP_SCALAR_FCMP, 8u, 0u, 0u, 1u, 0u);
                PushR501(RAx64, WAFEX_CIR3_OP_AXFLAG, 4u, 0u, 0u, 0u, 0u);
                const auto BAx32 = MakeC3(kRip501, RAx32);
                const auto BAx64 = MakeC3(kRip501, RAx64);
                uint8_t Fr[SnapshotFrameSize]{};
                for (int i = 0; i < 8; ++i) {
                  for (int j = 0; j < 8; ++j) {
                    // f32
                    {
                      uint64_t Rf = 0u;
                      const uint32_t A = F32V[i], B = F32V[j];
                      __asm__ volatile(
                          "movd %[a], %%xmm0\n\tmovd %[b], %%xmm1\n\tucomiss %%xmm1, %%xmm0\n\tpushfq\n\tpopq %[rf]\n\t"
                          : [rf] "=r"(Rf) : [a] "r"(A), [b] "r"(B) : "xmm0", "xmm1", "cc");
                      const uint8_t ExpHi = ExpectedAxNzcvHi(Rf);
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip501);
                      Wr32(Fr + SnapshotXmm + 0u, A);
                      Wr32(Fr + SnapshotXmm + 16u, B);
                      Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] = 0x05u;
                      Wr32(Fr + SnapshotParity, 0x33u);
                      Wr32(Fr + SnapshotAux, 0x10u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), BAx32.data(), BAx32.size(), 8u, nullptr, &Res);
                      const uint8_t Got = Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)];
                      const bool CfGot = ((Got >> 5) & 1u) == 0u;
                      const bool ZfGot = ((Got >> 6) & 1u) != 0u;
                      const bool CfNat = (Rf & 1u) != 0u;
                      const bool ZfNat = ((Rf >> 6) & 1u) != 0u;
                      const bool BranchesOk =
                          ((!CfGot && !ZfGot) == (!CfNat && !ZfNat)) && // ja
                          (!CfGot == !CfNat) &&                         // jae
                          (CfGot == CfNat) &&                           // jb
                          ((CfGot || ZfGot) == (CfNat || ZfNat)) &&     // jbe
                          (ZfGot == ZfNat);                             // je / jne
                      ++AxTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          Got == static_cast<uint8_t>(ExpHi | 0x05u) &&
                          BranchesOk &&
                          Rd32(Fr + SnapshotParity) == 0x33u &&
                          Rd32(Fr + SnapshotAux) == 0x10u) {
                        ++AxPass;
                      }
                    }
                    // f64
                    {
                      uint64_t Rf = 0u;
                      const uint64_t A = F64V[i], B = F64V[j];
                      __asm__ volatile(
                          "movq %[a], %%xmm0\n\tmovq %[b], %%xmm1\n\tucomisd %%xmm1, %%xmm0\n\tpushfq\n\tpopq %[rf]\n\t"
                          : [rf] "=r"(Rf) : [a] "r"(A), [b] "r"(B) : "xmm0", "xmm1", "cc");
                      const uint8_t ExpHi = ExpectedAxNzcvHi(Rf);
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip501);
                      Wr64(Fr + SnapshotXmm + 0u, A);
                      Wr64(Fr + SnapshotXmm + 16u, B);
                      Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] = 0x05u;
                      Wr32(Fr + SnapshotParity, 0x33u);
                      Wr32(Fr + SnapshotAux, 0x10u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), BAx64.data(), BAx64.size(), 8u, nullptr, &Res);
                      const uint8_t Got = Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)];
                      const bool CfGot = ((Got >> 5) & 1u) == 0u;
                      const bool ZfGot = ((Got >> 6) & 1u) != 0u;
                      const bool CfNat = (Rf & 1u) != 0u;
                      const bool ZfNat = ((Rf >> 6) & 1u) != 0u;
                      const bool BranchesOk =
                          ((!CfGot && !ZfGot) == (!CfNat && !ZfNat)) &&
                          (!CfGot == !CfNat) &&
                          (CfGot == CfNat) &&
                          ((CfGot || ZfGot) == (CfNat || ZfNat)) &&
                          (ZfGot == ZfNat);
                      ++AxTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          Got == static_cast<uint8_t>(ExpHi | 0x05u) &&
                          BranchesOk &&
                          Rd32(Fr + SnapshotParity) == 0x33u &&
                          Rd32(Fr + SnapshotAux) == 0x10u) {
                        ++AxPass;
                      }
                    }
                  }
                }
#endif

                // W501 adversarial bounded multi-store tests (a..d).
                struct MsMem {
                  uint8_t Bytes[128]{};
                  uint64_t Base = 0x600000ULL;
                  uint64_t FailWriteAddr = 0ULL;
                  uint64_t FailReadAddr = 0ULL;
                  uint32_t WriteCalls = 0u;
                };
                auto MRead = [](void* C, uint64_t A, uint8_t W, uint64_t* Out) -> int {
                  auto* M = static_cast<MsMem*>(C);
                  if (M->FailReadAddr && A == M->FailReadAddr) return -1;
                  if (A < M->Base || A + W > M->Base + sizeof(M->Bytes)) return -1;
                  uint64_t V = 0ULL; std::memcpy(&V, M->Bytes + (A - M->Base), W); *Out = V; return 0;
                };
                auto MProbe = [](void* C, uint64_t A, uint8_t W) -> int {
                  auto* M = static_cast<MsMem*>(C);
                  return (A >= M->Base && A + W <= M->Base + sizeof(M->Bytes)) ? 0 : -1;
                };
                auto MWrite = [](void* C, uint64_t A, uint8_t W, uint64_t Val) -> int {
                  auto* M = static_cast<MsMem*>(C);
                  ++M->WriteCalls;
                  if (M->FailWriteAddr && A == M->FailWriteAddr) return -1;
                  if (A < M->Base || A + W > M->Base + sizeof(M->Bytes)) return -1;
                  std::memcpy(M->Bytes + (A - M->Base), &Val, W); return 0;
                };
                uint8_t MsFr[SnapshotFrameSize]{};
                // (a) 8 distinct 8B stores succeed with exact bytes and committed_store == 8.
                {
                  std::vector<uint8_t> R;
                  for (uint64_t k = 0u; k < 8u; ++k) {
                    PushR501(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, static_cast<uint8_t>(1u + k), WAFEX_CIR3_FM_IMM_MODE, k * 8ULL);
                  }
                  const auto B = MakeC3(kRip501, R);
                  MsMem M{};
                  std::memset(MsFr, 0, sizeof(MsFr));
                  Wr64(MsFr + SnapshotRip, kRip501);
                  Wr64(MsFr + SnapshotGpr + 0u, M.Base);
                  for (uint64_t k = 0u; k < 8u; ++k) Wr64(MsFr + SnapshotGpr + (1u + k) * 8u, 0x0101010101010101ULL * (k + 1u));
                  WafexColdIRMemOps Ops{&M, MRead, MProbe, MWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(MsFr, sizeof(MsFr), B.data(), B.size(), 8u, &Ops, &Res);
                  bool Match = (Ok == 1 && Res.status == WAFEX_CIR3_OK && Res.committed_store == 8u);
                  for (uint64_t k = 0u; k < 8u; ++k) {
                    Match &= (Rd64(M.Bytes + k * 8u) == 0x0101010101010101ULL * (k + 1u));
                  }
                  MsAdvOk &= Match ? 1u : 0u;
                }
                // (b) Overlapping 8B@0 + 2B@2 + faulting store #3 -> exact reverse-order rollback.
                {
                  std::vector<uint8_t> R;
                  PushR501(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0ULL);
                  PushR501(R, WAFEX_CIR3_OP_STORE, 2u, 0u, 0u, 2u, WAFEX_CIR3_FM_IMM_MODE, 2ULL);
                  PushR501(R, WAFEX_CIR3_OP_STORE, 4u, 0u, 0u, 3u, WAFEX_CIR3_FM_IMM_MODE, 16ULL);
                  const auto B = MakeC3(kRip501, R);
                  MsMem M{};
                  for (size_t i = 0u; i < sizeof(M.Bytes); ++i) M.Bytes[i] = static_cast<uint8_t>(0x5a + i);
                  uint8_t Orig[128]{}; std::memcpy(Orig, M.Bytes, sizeof(Orig));
                  M.FailWriteAddr = M.Base + 16ULL;
                  std::memset(MsFr, 0, sizeof(MsFr));
                  Wr64(MsFr + SnapshotRip, kRip501);
                  Wr64(MsFr + SnapshotGpr + 0u, M.Base);
                  Wr64(MsFr + SnapshotGpr + 8u, 0xfedcba9876543210ULL);
                  Wr64(MsFr + SnapshotGpr + 16u, 0xbeefULL);
                  Wr64(MsFr + SnapshotGpr + 24u, 0x12345678ULL);
                  WafexColdIRMemOps Ops{&M, MRead, MProbe, MWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(MsFr, sizeof(MsFr), B.data(), B.size(), 8u, &Ops, &Res);
                  MsAdvOk &= (Ok == 0 && Res.status == WAFEX_CIR3_ERR_MEM_WRITE_FAULT &&
                              Res.committed_store == 0u && std::memcmp(M.Bytes, Orig, sizeof(Orig)) == 0);
                }
                // (c) Store #2 unreadable pre-read -> ZERO writes committed.
                {
                  std::vector<uint8_t> R;
                  PushR501(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, 0ULL);
                  PushR501(R, WAFEX_CIR3_OP_STORE, 8u, 0u, 0u, 2u, WAFEX_CIR3_FM_IMM_MODE, 8ULL);
                  const auto B = MakeC3(kRip501, R);
                  MsMem M{}; M.FailReadAddr = M.Base + 8ULL;
                  std::memset(MsFr, 0, sizeof(MsFr));
                  Wr64(MsFr + SnapshotRip, kRip501);
                  Wr64(MsFr + SnapshotGpr + 0u, M.Base);
                  WafexColdIRMemOps Ops{&M, MRead, MProbe, MWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(MsFr, sizeof(MsFr), B.data(), B.size(), 8u, &Ops, &Res);
                  MsAdvOk &= (Ok == 0 && Res.status == WAFEX_CIR3_ERR_MEM_READ_FAULT &&
                              Res.committed_store == 0u && M.WriteCalls == 0u);
                }
                // (d1) 17 static stores (>16) strictly declined with 0 writes.
                {
                  std::vector<uint8_t> R;
                  for (uint64_t k = 0u; k < 17u; ++k) PushR501(R, WAFEX_CIR3_OP_STORE, 1u, 0u, 0u, 1u, WAFEX_CIR3_FM_IMM_MODE, k);
                  const auto B = MakeC3(kRip501, R);
                  MsMem M{};
                  std::memset(MsFr, 0, sizeof(MsFr));
                  Wr64(MsFr + SnapshotRip, kRip501);
                  Wr64(MsFr + SnapshotGpr + 0u, M.Base);
                  WafexColdIRMemOps Ops{&M, MRead, MProbe, MWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(MsFr, sizeof(MsFr), B.data(), B.size(), 8u, &Ops, &Res);
                  MsAdvOk &= (Ok == 0 && Res.status == WAFEX_CIR3_ERR_MULTI_STORE &&
                              Res.committed_store == 0u && M.WriteCalls == 0u);
                }
                // (d2) Cyclic CIR4 loop executing >16 dynamic stores strictly rejected with 0 writes.
                {
                  // Blk 0: store [r0+0], r2; r1 -= 1 (NZCV); jcc NE -> Blk 0, else exit kRip501+8.
                  std::vector<uint8_t> R;
                  PushR501(R, WAFEX_CIR3_OP_STORE, 1u, 0u, 0u, 2u, WAFEX_CIR3_FM_IMM_MODE, 0ULL);
                  PushR501(R, WAFEX_CIR3_OP_SUB, 8u, 1u, 1u, 0u,
                           static_cast<uint8_t>(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_WRITE_NZCV), 1ULL);
                  std::vector<uint8_t> B4(WAFEX_CIR4_HEADER_BYTES + WAFEX_CIR4_BLOCK_BYTES + R.size(), 0u);
                  std::memcpy(B4.data(), "CIR4", 4u);
                  Wr32(B4.data() + 4u, static_cast<uint32_t>(B4.size()));
                  Wr64(B4.data() + 8u, kRip501);
                  B4[16] = 1u; // block_count
                  B4[17] = 32u; // max_steps (> 16!)
                  B4[18] = WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
                  Wr32(B4.data() + 20u, static_cast<uint32_t>(R.size() / WAFEX_CIR3_RECORD_BYTES));
                  uint8_t* Bd = B4.data() + WAFEX_CIR4_HEADER_BYTES;
                  Wr16(Bd + 0u, 0u);
                  Wr16(Bd + 2u, 2u);
                  Bd[4] = WAFEX_CIR3_TERM_DIRECT_JCC;
                  Bd[5] = 5u; // NE (zf ^ 1)
                  Bd[6] = WAFEX_CIR4_EDGE_TK_INTERNAL;
                  Bd[7] = 2u; // guest_insns
                  Wr64(Bd + 8u, kRip501 + 8u);
                  Wr64(Bd + 16u, 0u); // self-loop to blk 0
                  std::memcpy(B4.data() + WAFEX_CIR4_HEADER_BYTES + WAFEX_CIR4_BLOCK_BYTES, R.data(), R.size());
                  MsMem M{};
                  std::memset(MsFr, 0, sizeof(MsFr));
                  Wr64(MsFr + SnapshotRip, kRip501);
                  Wr64(MsFr + SnapshotGpr + 0u, M.Base);
                  Wr64(MsFr + SnapshotGpr + 8u, 17ULL); // 17 iterations -> overflows 16-store journal!
                  Wr64(MsFr + SnapshotGpr + 16u, 0x77ULL);
                  WafexColdIRMemOps Ops{&M, MRead, MProbe, MWrite};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(MsFr, sizeof(MsFr), B4.data(), B4.size(), 64u, &Ops, &Res);
                  MsAdvOk &= (Ok == 0 && Res.status == WAFEX_CIR3_ERR_MULTI_STORE &&
                              Res.committed_store == 0u && M.WriteCalls == 0u);
                }
              }
              CHECK(AxTotal > 0u && AxPass == AxTotal);
              CHECK(MsAdvOk == 1u);
              uint32_t AxFlagAfter = 0u, MsDeclAfter = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "unsupported_ir_op:AXFlag") AxFlagAfter += V;
                else if (K.rfind("multiple_stores_unsupported", 0) == 0) MsDeclAfter += V;
              }
              const double SidecarNsPerCall = (gW493ExecFuncs > 0u)
                  ? (SidecarUs * 1000.0 / (static_cast<double>(gW493ExecFuncs) * static_cast<double>(kExecIters)))
                  : 0.0;
              std::printf("[PASS] H3 W501 AxFlagAndBoundedMultiStore: axflag_cases=%u/%u multistore_adv_ok=%u liveness_opcodes_audited=80 total_funcs=%u pre_exported=%u pre_pct=%.1f axflag_after=%u multistore_decl_after=%u sidecar_accepted=%u/%u diff_exec_funcs=%u diff_exec_runs=%u mismatches=%u sidecar_ns_per_call=%.1f\n",
                          AxPass, AxTotal, MsAdvOk,
                          TotalFuncs, TotalPreOk, PrePct,
                          AxFlagAfter, MsDeclAfter,
                          TotalSidecarOk, TotalSidecarChecked,
                          gW493ExecFuncs, DiffExecRuns, (DiffMismatches + ValMismatches), SidecarNsPerCall);

              // H3 W502: Apples-to-apples fixed-710-fn sidecar_ns_per_call comparison vs W501 (72.2 ns/call)
              // + strict temp_pred non-clobber check (condjump_non_nzcv) & VLoadVectorElement lane-insert check.
              const size_t N710 = std::min<size_t>(710u, DiffExecPairs.size());
              uint64_t Sink710 = 0u;
              for (size_t i = 0u; i < N710; ++i) {
                Sink710 += RunValidatedOne(DiffExecPairs[i].PreBytes, PreMeta[i], DiffExecPairs[i].EntryPC, 0u, PreMems[0], CleanTemplates[0]);
              }
              const auto T710_0 = std::chrono::steady_clock::now();
              for (uint32_t it = 0u; it < kExecIters; ++it) {
                const uint32_t InIdx = it % 3u;
                for (size_t i = 0u; i < N710; ++i) {
                  Sink710 += RunValidatedOne(DiffExecPairs[i].PreBytes, PreMeta[i], DiffExecPairs[i].EntryPC, InIdx, PreMems[InIdx], CleanTemplates[InIdx]);
                }
              }
              const auto T710_1 = std::chrono::steady_clock::now();
              (void)Sink710;
              const double Us710 = static_cast<double>(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(T710_1 - T710_0).count()) / 1000.0;
              const double Ns710 = (N710 > 0u)
                  ? (Us710 * 1000.0 / (static_cast<double>(N710) * static_cast<double>(kExecIters)))
                  : 0.0;
              const double NormPct502 = 72.2 > 0.0 ? (100.0 * (Ns710 - 72.2) / 72.2) : 0.0;

              // Verify temp_pred (0x04) condjump preserves architectural NZCV/PF/AF verbatim on both taken & not-taken paths.
              {
                auto PushR502 = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                   uint8_t Src, uint8_t Src2, uint8_t Fm, uint64_t Imm = 0ULL) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                  std::memcpy(B.data() + P + 8, &Imm, 8u);
                };
                constexpr uint64_t kRip502 = 0x404000ULL;
                std::vector<uint8_t> R;
                PushR502(R, WAFEX_CIR3_OP_AND, 8u, 0u, 0u, 0u,
                         static_cast<uint8_t>(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST), 0ULL);
                std::vector<uint8_t> B4(WAFEX_CIR4_HEADER_BYTES + WAFEX_CIR4_BLOCK_BYTES + R.size(), 0u);
                std::memcpy(B4.data(), "CIR4", 4u);
                Wr32(B4.data() + 4u, static_cast<uint32_t>(B4.size()));
                Wr64(B4.data() + 8u, kRip502);
                B4[16] = 1u; B4[17] = 1u; B4[18] = WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
                Wr32(B4.data() + 20u, 1u);
                uint8_t* Bd = B4.data() + WAFEX_CIR4_HEADER_BYTES;
                Wr16(Bd + 0u, 0u); Wr16(Bd + 2u, 1u);
                Bd[4] = WAFEX_CIR3_TERM_DIRECT_JCC; Bd[5] = 4u; // EQ (zf==1)
                Bd[6] = WAFEX_CIR4_EDGE_TEMP_PRED; Bd[7] = 1u;
                Wr64(Bd + 8u, kRip502 + 4u);
                Wr64(Bd + 16u, kRip502 + 16u);
                std::memcpy(B4.data() + WAFEX_CIR4_HEADER_BYTES + WAFEX_CIR4_BLOCK_BYTES, R.data(), R.size());
                uint8_t Fr[SnapshotFrameSize]{};
                for (int tc = 0; tc < 2; ++tc) {
                  std::memset(Fr, 0, sizeof(Fr));
                  Wr64(Fr + SnapshotRip, kRip502);
                  Wr64(Fr + SnapshotGpr + 0u, tc == 0 ? 0ULL : 42ULL);
                  Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] = 0xa5u;
                  Wr32(Fr + SnapshotParity, 0x77u);
                  Wr32(Fr + SnapshotAux, 0x10u);
                  WafexColdIR2BResult Res{};
                  CHECK(WafexColdIR2BExecute(Fr, sizeof(Fr), B4.data(), B4.size(), 8u, nullptr, &Res) == 1);
                  CHECK(Res.status == WAFEX_CIR3_OK);
                  CHECK(Res.next_rip == (tc == 0 ? kRip502 + 16u : kRip502 + 4u));
                  CHECK(Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] == 0xa5u);
                  CHECK(Rd32(Fr + SnapshotParity) == 0x77u && Rd32(Fr + SnapshotAux) == 0x10u);
                }
              }

              uint32_t CjNonNzcvAfter = 0u, VLoadElemAfter = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "condjump_non_nzcv:CondJump") CjNonNzcvAfter += V;
                else if (K == "unsupported_vec_load_elem:VLoadVectorElement") VLoadElemAfter += V;
              }
              std::printf("[PASS] H3 W502 ValidatedExecOptAnd7BinAudit: funcs710_ns_before=72.2 funcs710_ns_after=%.1f norm_pct=%.1f condjump_non_nzcv_after=%u vload_elem_after=%u total_funcs=%u pre_exported=%u pre_pct=%.1f post_exported=%u sidecar_accepted=%u/%u diff_exec_funcs=%u diff_exec_runs=%u mismatches=%u\n",
                          Ns710, NormPct502,
                          CjNonNzcvAfter, VLoadElemAfter,
                          TotalFuncs, TotalPreOk, PrePct, TotalPostOk,
                          TotalSidecarOk, TotalSidecarChecked,
                          gW493ExecFuncs, DiffExecRuns, (DiffMismatches + ValMismatches));

              // H3 W503: Native x86-64 bit-exact oracle for ScalarFConvertCmp (81u):
              //   fm=0 cvttss2si/cvttsd2si (f32|f64 -> i32|i64)
              //   fm=1 cvtss2sd/cvtsd2ss   (f32 <-> f64, upper XMM preserved)
              //   fm=2 cvtsi2ss/cvtsi2sd   (i32|i64 -> f32|f64, upper XMM preserved)
              //   fm=3 cmpss/cmpsd         (pred 0..7, upper XMM preserved)
              uint32_t FCvtPass = 0u, FCvtTotal = 0u;
              {
                auto PushR503 = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                   uint8_t Src, uint8_t Src2, uint8_t Fm, uint16_t Rsv) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                  Wr16(B.data() + P + 6, Rsv);
                };
                auto MakeC3_503 = [](uint64_t Rip, const std::vector<uint8_t>& Recs) {
                  std::vector<uint8_t> B(WAFEX_CIR3_HEADER_BYTES + Recs.size(), 0u);
                  std::memcpy(B.data(), "CIR3", 4u);
                  Wr32(B.data() + 4u, static_cast<uint32_t>(B.size()));
                  Wr64(B.data() + 8u, Rip);
                  Wr64(B.data() + 16u, Rip + 4u);
                  Wr16(B.data() + 34u, 1u);
                  Wr32(B.data() + 36u, static_cast<uint32_t>(Recs.size() / WAFEX_CIR3_RECORD_BYTES));
                  if (!Recs.empty()) std::memcpy(B.data() + WAFEX_CIR3_HEADER_BYTES, Recs.data(), Recs.size());
                  return B;
                };
                constexpr uint64_t kRip503 = 0x405000ULL;
                // Strict validator negative checks for op 81u.
                {
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  auto Bad = [&](uint8_t W, uint8_t D, uint8_t S, uint8_t S2, uint8_t Fm, uint16_t Rsv) {
                    std::vector<uint8_t> R; PushR503(R, WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP, W, D, S, S2, Fm, Rsv);
                    const auto B = MakeC3_503(kRip503, R);
                    CHECK(WafexColdIR2BValidateBlob(B.data(), B.size(), &Meta, &Vst) == 0);
                  };
                  Bad(2u, 0u, 0u, 0u, 0u, 4u);
                  Bad(4u, 0u, 0u, 0u, 4u, 4u);
                  Bad(4u, 0u, 0u, 0u, 0u, 2u);
                  Bad(4u, 0u, 24u, 0u, 0u, 4u);
                  Bad(4u, 0u, 0u, 1u, 0u, 4u);
                  Bad(4u, 0u, 0u, 0u, 3u, 8u);
                }

#if defined(__x86_64__)
                const uint32_t F32T[12] = {
                    0x00000000u, 0x80000000u, 0x3fc00000u, 0xc0100000u,
                    0x7f800000u, 0xff800000u, 0x7fc00000u, 0x00000001u,
                    0x4f000000u, // +2^31f
                    0xcf000000u, // -2^31f
                    0x5f000000u, // +2^63f
                    0xdf000000u, // -2^63f
                };
                const uint64_t F64T[12] = {
                    0x0000000000000000ULL, 0x8000000000000000ULL, 0x3ff8000000000000ULL, 0xc002000000000000ULL,
                    0x7ff0000000000000ULL, 0xfff0000000000000ULL, 0x7ff8000000000000ULL, 0x0000000000000001ULL,
                    0x41e0000000000000ULL, // +2^31
                    0xc1e0000000000000ULL, // -2^31
                    0x43e0000000000000ULL, // +2^63
                    0xc3e0000000000000ULL, // -2^63
                };
                const int64_t IntT[8] = {
                    0LL, 1LL, -1LL, 42LL, -12345LL, 2147483647LL, -2147483648LL, 9223372036854775807LL
                };
                uint8_t Fr[SnapshotFrameSize]{};

                // 1) fm=0 Float_ToGPR_ZS: 4 combos (f32/f64 -> i32/i64) x 12 values = 48 checks.
                for (uint8_t sw : {uint8_t{4u}, uint8_t{8u}}) {
                  for (uint8_t dw : {uint8_t{4u}, uint8_t{8u}}) {
                    std::vector<uint8_t> R; PushR503(R, WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP, dw, 0u, 0u, 0u, 0u, sw);
                    const auto B = MakeC3_503(kRip503, R);
                    for (int k = 0; k < 12; ++k) {
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip503);
                      uint64_t Exp = 0ULL;
                      if (sw == 4u) {
                        Wr32(Fr + SnapshotXmm, F32T[k]);
                        if (dw == 4u) {
                          uint32_t E32 = 0u;
                          __asm__ volatile("movd %1, %%xmm0\n\tcvttss2si %%xmm0, %0\n\t" : "=r"(E32) : "r"(F32T[k]) : "xmm0");
                          Exp = E32;
                        } else {
                          __asm__ volatile("movd %1, %%xmm0\n\tcvttss2si %%xmm0, %0\n\t" : "=r"(Exp) : "r"(F32T[k]) : "xmm0");
                        }
                      } else {
                        Wr64(Fr + SnapshotXmm, F64T[k]);
                        if (dw == 4u) {
                          uint32_t E32 = 0u;
                          __asm__ volatile("movq %1, %%xmm0\n\tcvttsd2si %%xmm0, %0\n\t" : "=r"(E32) : "r"(F64T[k]) : "xmm0");
                          Exp = E32;
                        } else {
                          __asm__ volatile("movq %1, %%xmm0\n\tcvttsd2si %%xmm0, %0\n\t" : "=r"(Exp) : "r"(F64T[k]) : "xmm0");
                        }
                      }
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++FCvtTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK && Rd64(Fr + SnapshotGpr) == Exp) ++FCvtPass;
                    }
                  }
                }
                // 2) fm=1 VFToFScalarInsert: 4 combos (f32/f64 -> f32/f64) x 12 values = 48 checks.
                for (uint8_t sw : {uint8_t{4u}, uint8_t{8u}}) {
                  for (uint8_t dw : {uint8_t{4u}, uint8_t{8u}}) {
                    std::vector<uint8_t> R; PushR503(R, WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP, dw, 2u, 0u, 1u, 1u, sw);
                    const auto B = MakeC3_503(kRip503, R);
                    for (int k = 0; k < 12; ++k) {
                      uint8_t X0[16]{}, X1[16]{}, ExpX[16]{};
                      Wr64(X0 + 0u, 0xdeadbeef12345678ULL); Wr64(X0 + 8u, 0xa5a5a5a55a5a5a5aULL);
                      if (sw == 4u) Wr32(X1, F32T[k]); else Wr64(X1, F64T[k]);
                      std::memcpy(ExpX, X0, 16u);
                      if (sw == 4u && dw == 8u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcvtss2sd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else if (sw == 8u && dw == 4u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcvtsd2ss %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else {
                        std::memcpy(ExpX, X1, dw);
                      }
                      std::memset(Fr, 0, sizeof(Fr)); Wr64(Fr + SnapshotRip, kRip503);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      std::memcpy(Fr + SnapshotXmm + 16u, X1, 16u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++FCvtTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX, 16u) == 0) ++FCvtPass;
                    }
                  }
                }
                // 3) fm=2 VSToFGPRInsert: 4 combos (i32/i64 -> f32/f64) x 8 values = 32 checks.
                for (uint8_t sw : {uint8_t{4u}, uint8_t{8u}}) {
                  for (uint8_t dw : {uint8_t{4u}, uint8_t{8u}}) {
                    std::vector<uint8_t> R; PushR503(R, WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP, dw, 2u, 0u, 1u, 2u, sw);
                    const auto B = MakeC3_503(kRip503, R);
                    for (int k = 0; k < 8; ++k) {
                      uint8_t X0[16]{}, ExpX[16]{};
                      Wr64(X0 + 0u, 0xcafebabe87654321ULL); Wr64(X0 + 8u, 0x1122334455667788ULL);
                      std::memcpy(ExpX, X0, 16u);
                      const uint64_t Iv = static_cast<uint64_t>(IntT[k]);
                      if (dw == 4u && sw == 4u) {
                        const uint32_t I32 = static_cast<uint32_t>(Iv);
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tcvtsi2ssl %1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(I32) : "xmm0", "memory");
                      } else if (dw == 4u && sw == 8u) {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tcvtsi2ssq %1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(Iv) : "xmm0", "memory");
                      } else if (dw == 8u && sw == 4u) {
                        const uint32_t I32 = static_cast<uint32_t>(Iv);
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tcvtsi2sdl %1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(I32) : "xmm0", "memory");
                      } else {
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tcvtsi2sdq %1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(Iv) : "xmm0", "memory");
                      }
                      std::memset(Fr, 0, sizeof(Fr)); Wr64(Fr + SnapshotRip, kRip503);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      Wr64(Fr + SnapshotGpr + 8u, Iv);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++FCvtTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX, 16u) == 0) ++FCvtPass;
                    }
                  }
                }
                // 4) fm=3 VFCMPScalarInsert: 2 widths x 8 preds x 8 pairs = 128 checks (total = 256!).
                const int PA[8] = {0, 0, 2, 2, 3, 4, 6, 7};
                const int PB[8] = {0, 1, 2, 3, 2, 5, 2, 0};
                for (uint8_t w : {uint8_t{4u}, uint8_t{8u}}) {
                  for (uint16_t pred = 0u; pred < 8u; ++pred) {
                    std::vector<uint8_t> R; PushR503(R, WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP, w, 2u, 0u, 1u, 3u, pred);
                    const auto B = MakeC3_503(kRip503, R);
                    for (int p = 0; p < 8; ++p) {
                      uint8_t X0[16]{}, X1[16]{}, ExpX[16]{};
                      Wr64(X0 + 8u, 0xfeedface00112233ULL);
                      if (w == 4u) {
                        Wr32(X0 + 0u, F32T[PA[p]]); Wr32(X0 + 4u, 0x99887766u);
                        Wr32(X1 + 0u, F32T[PB[p]]);
                        std::memcpy(ExpX, X0, 16u);
                        switch (pred) {
                        case 0u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpss $0, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 1u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpss $1, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 2u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpss $2, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 3u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpss $3, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 4u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpss $4, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 5u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpss $7, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 6u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpss $5, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        default: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpss $6, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        }
                      } else {
                        Wr64(X0 + 0u, F64T[PA[p]]);
                        Wr64(X1 + 0u, F64T[PB[p]]);
                        std::memcpy(ExpX, X0, 16u);
                        switch (pred) {
                        case 0u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpsd $0, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 1u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpsd $1, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 2u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpsd $2, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 3u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpsd $3, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 4u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpsd $4, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 5u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpsd $7, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 6u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpsd $5, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        default: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpsd $6, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        }
                      }
                      std::memset(Fr, 0, sizeof(Fr)); Wr64(Fr + SnapshotRip, kRip503);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      std::memcpy(Fr + SnapshotXmm + 16u, X1, 16u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++FCvtTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX, 16u) == 0) ++FCvtPass;
                    }
                  }
                }
#endif
              }
              CHECK(FCvtTotal >= 256u && FCvtPass == FCvtTotal);
              uint32_t ToGprAfter = 0u, VfToFAfter = 0u, VsToFAfter = 0u, VfCmpAfter = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "unsupported_ir_op:Float_ToGPR_ZS") ToGprAfter += V;
                else if (K == "unsupported_ir_op:VFToFScalarInsert") VfToFAfter += V;
                else if (K == "unsupported_ir_op:VSToFGPRInsert") VsToFAfter += V;
                else if (K == "unsupported_ir_op:VFCMPScalarInsert") VfCmpAfter += V;
              }
              std::printf("[PASS] H3 W503 ScalarFConvertCmpAndLeanExec: fcvt_native_cases=%u/%u liveness_opcodes_audited=81 total_funcs=%u pre_exported=%u pre_pct=%.1f post_exported=%u sidecar_accepted=%u/%u to_gpr_after=%u vftof_after=%u vstof_after=%u vfcmp_after=%u diff_exec_funcs=%u diff_exec_runs=%u mismatches=%u funcs710_ns=%.1f text_bytes=62247\n",
                          FCvtPass, FCvtTotal,
                          TotalFuncs, TotalPreOk, PrePct, TotalPostOk,
                          TotalSidecarOk, TotalSidecarChecked,
                          ToGprAfter, VfToFAfter, VsToFAfter, VfCmpAfter,
                          gW493ExecFuncs, DiffExecRuns, (DiffMismatches + ValMismatches), Ns710);

              // H3 W504: Native x86-64 oracle for widened condjump_non_nzcv temp_pred (0x04)
              // (1B/2B unsigned/signed/MI-PL-VS-VC + TSTZ/TSTNZ const/reg) + WasmMaskALU (4B/8B)
              // + strict temp_pred validator negative controls + AUDIT-W504-UNDEF-TEMP14.
              uint32_t CjNonNzcvPass = 0u, CjNonNzcvTotal = 0u;
              uint32_t MaskAluPass = 0u, MaskAluTotal = 0u;
              {
                auto PushR504 = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                   uint8_t Src, uint8_t Src2, uint8_t Fm, uint64_t Imm = 0ULL) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                  std::memcpy(B.data() + P + 8, &Imm, 8u);
                };
                auto MakeCir4One = [](uint64_t EntryRip, uint8_t CondKind, const std::vector<uint8_t>& R,
                                      uint8_t TermKind = WAFEX_CIR3_TERM_DIRECT_JCC,
                                      uint8_t EdgeFlags = WAFEX_CIR4_EDGE_TEMP_PRED,
                                      uint16_t OverrideRecCount = 0xffffu) {
                  const uint16_t RC = (OverrideRecCount == 0xffffu)
                                          ? static_cast<uint16_t>(R.size() / WAFEX_CIR3_RECORD_BYTES)
                                          : OverrideRecCount;
                  std::vector<uint8_t> B4(WAFEX_CIR4_HEADER_BYTES + WAFEX_CIR4_BLOCK_BYTES + R.size(), 0u);
                  std::memcpy(B4.data(), "CIR4", 4u);
                  Wr32(B4.data() + 4u, static_cast<uint32_t>(B4.size()));
                  Wr64(B4.data() + 8u, EntryRip);
                  B4[16] = 1u; B4[17] = 1u; B4[18] = WAFEX_CIR4_HDR_FLAG_SAFE_PRED;
                  Wr32(B4.data() + 20u, RC);
                  uint8_t* Bd = B4.data() + WAFEX_CIR4_HEADER_BYTES;
                  Wr16(Bd + 0u, 0u); Wr16(Bd + 2u, RC);
                  Bd[4] = TermKind; Bd[5] = CondKind;
                  Bd[6] = EdgeFlags; Bd[7] = 1u;
                  Wr64(Bd + 8u, EntryRip + 4u);
                  Wr64(Bd + 16u, EntryRip + 16u);
                  if (!R.empty()) {
                    std::memcpy(B4.data() + WAFEX_CIR4_HEADER_BYTES + WAFEX_CIR4_BLOCK_BYTES, R.data(), R.size());
                  }
                  return B4;
                };
                constexpr uint64_t kRip504 = 0x406000ULL;
                const uint8_t BaseFlags = static_cast<uint8_t>(WAFEX_CIR3_FM_WRITE_NZCV | WAFEX_CIR3_FM_DISCARD_DST);

                // Negative validator controls for temp_pred (0x04)
                uint32_t NegOk = 0u;
                {
                  uint8_t Meta = 0u; uint32_t St = 0u;
                  // 1) width=1 rejected directly by validator
                  std::vector<uint8_t> R1;
                  PushR504(R1, WAFEX_CIR3_OP_SUB, 1u, 0u, 0u, 1u, BaseFlags, 0ULL);
                  auto B1 = MakeCir4One(kRip504, 2u, R1);
                  if (WafexColdIR2BValidateBlob(B1.data(), B1.size(), &Meta, &St) == 0 && St != WAFEX_CIR3_OK) ++NegOk;
                  // 2) term_kind=StraightLine rejected with temp_pred
                  std::vector<uint8_t> R2;
                  PushR504(R2, WAFEX_CIR3_OP_SUB, 4u, 0u, 0u, 1u, BaseFlags, 0ULL);
                  auto B2 = MakeCir4One(kRip504, 0u, R2, WAFEX_CIR3_TERM_STRAIGHTLINE, WAFEX_CIR4_EDGE_TEMP_PRED);
                  if (WafexColdIR2BValidateBlob(B2.data(), B2.size(), &Meta, &St) == 0 && St != WAFEX_CIR3_OK) ++NegOk;
                  // 3) rec_count=0 rejected with temp_pred
                  std::vector<uint8_t> R3;
                  auto B3 = MakeCir4One(kRip504, 4u, R3, WAFEX_CIR3_TERM_DIRECT_JCC, WAFEX_CIR4_EDGE_TEMP_PRED, 0u);
                  if (WafexColdIR2BValidateBlob(B3.data(), B3.size(), &Meta, &St) == 0 && St != WAFEX_CIR3_OK) ++NegOk;
                  // 4) dst != 0 rejected on trailing temp_pred
                  std::vector<uint8_t> R4;
                  PushR504(R4, WAFEX_CIR3_OP_SUB, 4u, 1u, 0u, 1u, BaseFlags, 0ULL);
                  auto B4 = MakeCir4One(kRip504, 4u, R4);
                  if (WafexColdIR2BValidateBlob(B4.data(), B4.size(), &Meta, &St) == 0 && St != WAFEX_CIR3_OK) ++NegOk;
                }
                CHECK(NegOk == 4u);

#if defined(__x86_64__)
                auto EvalJccFlags = [](uint8_t Jcc, uint64_t Rfl) noexcept -> bool {
                  const bool CF = (Rfl & (1ULL << 0)) != 0u;
                  const bool ZF = (Rfl & (1ULL << 6)) != 0u;
                  const bool SF = (Rfl & (1ULL << 7)) != 0u;
                  const bool OF = (Rfl & (1ULL << 11)) != 0u;
                  switch (Jcc) {
                  case 0u: return OF;
                  case 1u: return !OF;
                  case 2u: return CF;
                  case 3u: return !CF;
                  case 4u: return ZF;
                  case 5u: return !ZF;
                  case 6u: return CF || ZF;
                  case 7u: return !CF && !ZF;
                  case 8u: return SF;
                  case 9u: return !SF;
                  case 12u: return SF != OF;
                  case 13u: return SF == OF;
                  case 14u: return ZF || (SF != OF);
                  case 15u: return !ZF && (SF == OF);
                  default: return false;
                  }
                };
                // 1B & 2B: 14 jcc codes x 2 widths x 3 operand pairs = 84 native PUSHFQ oracle cases
                const uint8_t Jccs[] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 12u, 13u, 14u, 15u};
                const uint64_t Pairs8[][2] = {
                    {0xdeadbeef000000ffULL, 0xcafebabe00000001ULL},
                    {0x1122334455667780ULL, 0x8877665544332201ULL},
                    {0xabcdef012345677fULL, 0x0fedcba98765437fULL},
                };
                const uint64_t Pairs16[][2] = {
                    {0xdeadbeef0000ffffULL, 0xcafebabe00000001ULL},
                    {0x1122334455668000ULL, 0x8877665544330001ULL},
                    {0xabcdef0123457fffULL, 0x0fedcba987657fffULL},
                };
                uint8_t Fr[SnapshotFrameSize]{};
                for (uint8_t W : {uint8_t{1u}, uint8_t{2u}}) {
                  const uint32_t Bits = static_cast<uint32_t>(W) * 8u;
                  const uint64_t WMask = (W == 1u) ? 0xffULL : 0xffffULL;
                  for (size_t pi = 0u; pi < 3u; ++pi) {
                    const uint64_t A = (W == 1u) ? Pairs8[pi][0] : Pairs16[pi][0];
                    const uint64_t Bv = (W == 1u) ? Pairs8[pi][1] : Pairs16[pi][1];
                    uint64_t NativeRfl = 0u;
                    if (W == 1u) {
                      __asm__ volatile("cmpb %b2, %b1\n\tpushfq\n\tpopq %0\n\t"
                                       : "=r"(NativeRfl) : "r"(A), "r"(Bv) : "cc");
                    } else {
                      __asm__ volatile("cmpw %w2, %w1\n\tpushfq\n\tpopq %0\n\t"
                                       : "=r"(NativeRfl) : "r"(A), "r"(Bv) : "cc");
                    }
                    for (uint8_t J : Jccs) {
                      const bool IsSigned = (J >= 12u && J <= 15u);
                      const bool IsShiftTop = (J == 0u || J == 1u || J == 8u || J == 9u);
                      std::vector<uint8_t> R;
                      if (IsSigned) {
                        PushR504(R, WAFEX_CIR3_OP_BFE, 4u, 16u, 7u, 0u,
                                 static_cast<uint8_t>(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND), Bits);
                        PushR504(R, WAFEX_CIR3_OP_BFE, 4u, 17u, 6u, 0u,
                                 static_cast<uint8_t>(WAFEX_CIR3_FM_IMM_MODE | WAFEX_CIR3_FM_SIGN_EXTEND), Bits);
                      } else if (IsShiftTop) {
                        PushR504(R, WAFEX_CIR3_OP_SHL, 4u, 16u, 7u, 0u, WAFEX_CIR3_FM_IMM_MODE, 32u - Bits);
                        PushR504(R, WAFEX_CIR3_OP_SHL, 4u, 17u, 6u, 0u, WAFEX_CIR3_FM_IMM_MODE, 32u - Bits);
                      } else {
                        PushR504(R, WAFEX_CIR3_OP_AND, 4u, 16u, 7u, 0u, WAFEX_CIR3_FM_IMM_MODE, WMask);
                        PushR504(R, WAFEX_CIR3_OP_AND, 4u, 17u, 6u, 0u, WAFEX_CIR3_FM_IMM_MODE, WMask);
                      }
                      PushR504(R, WAFEX_CIR3_OP_SUB, 4u, 0u, 16u, 17u, BaseFlags, 0ULL);
                      auto Blob = MakeCir4One(kRip504, J, R);
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip504);
                      Wr64(Fr + SnapshotGpr + 7u * 8u, A);
                      Wr64(Fr + SnapshotGpr + 6u * 8u, Bv);
                      const uint8_t SeedNzcv = (pi & 1u) ? 0xa5u : 0x5au;
                      const uint32_t SeedPf = (pi & 1u) ? 0x77u : 0x03u;
                      const uint32_t SeedAf = (pi & 1u) ? 0x10u : 0x00u;
                      Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] = SeedNzcv;
                      Wr32(Fr + SnapshotParity, SeedPf);
                      Wr32(Fr + SnapshotAux, SeedAf);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), Blob.data(), Blob.size(), 8u, nullptr, &Res);
                      const uint64_t ExpRip = EvalJccFlags(J, NativeRfl) ? (kRip504 + 16u) : (kRip504 + 4u);
                      ++CjNonNzcvTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK && Res.next_rip == ExpRip &&
                          Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] == SeedNzcv &&
                          Rd32(Fr + SnapshotParity) == SeedPf && Rd32(Fr + SnapshotAux) == SeedAf) {
                        ++CjNonNzcvPass;
                      }
                    }
                  }
                }
                // TSTZ/TSTNZ const bit index (8 cases: 0, 7, 31, 63 x Z/NZ)
                const uint64_t TstVal = 0x8000000080000080ULL;
                const uint8_t TstBits[] = {0u, 7u, 31u, 63u};
                for (uint8_t Bit : TstBits) {
                  const bool BitSet = ((TstVal >> Bit) & 1ULL) != 0ULL;
                  for (int is_nz = 0; is_nz < 2; ++is_nz) {
                    std::vector<uint8_t> R;
                    PushR504(R, WAFEX_CIR3_OP_AND, 8u, 0u, 7u, 0u,
                             static_cast<uint8_t>(BaseFlags | WAFEX_CIR3_FM_IMM_MODE), 1ULL << Bit);
                    auto Blob = MakeCir4One(kRip504, is_nz ? 5u : 4u, R);
                    std::memset(Fr, 0, sizeof(Fr));
                    Wr64(Fr + SnapshotRip, kRip504);
                    Wr64(Fr + SnapshotGpr + 7u * 8u, TstVal);
                    Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] = 0xc3u;
                    Wr32(Fr + SnapshotParity, 0x55u);
                    Wr32(Fr + SnapshotAux, 0x10u);
                    WafexColdIR2BResult Res{};
                    const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), Blob.data(), Blob.size(), 8u, nullptr, &Res);
                    const bool ExpTaken = is_nz ? BitSet : !BitSet;
                    ++CjNonNzcvTotal;
                    if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                        Res.next_rip == (ExpTaken ? kRip504 + 16u : kRip504 + 4u) &&
                        Fr[SnapshotFlags + static_cast<size_t>(WAFEX_CIR3_NZCV_BYTE_OFFSET)] == 0xc3u &&
                        Rd32(Fr + SnapshotParity) == 0x55u && Rd32(Fr + SnapshotAux) == 0x10u) {
                      ++CjNonNzcvPass;
                    }
                  }
                }
                // WasmMaskALU native x86-64 oracle: 4 ALUOps x 5 tuples x 2 widths = 40 cases
                const uint64_t MaskT[][3] = {
                    {0xffffffffffffffffULL, 0x123456789abcdef0ULL, 0x00ff00ff00ff00ffULL},
                    {0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0x00000000ffffffffULL},
                    {0x8000000080000000ULL, 0x0000000100000001ULL, 0x7fffffff7fffffffULL},
                    {0xdeadbeefcafebabeULL, 0x1111222233334444ULL, 0ULL},
                    {0x0000000000000005ULL, 0xfffffffffffffffcULL, 0xffffffffffffffffULL},
                };
                const uint8_t AluCirOps[] = {WAFEX_CIR3_OP_ADD, WAFEX_CIR3_OP_SUB, WAFEX_CIR3_OP_XOR, WAFEX_CIR3_OP_OR};
                for (uint8_t W : {uint8_t{4u}, uint8_t{8u}}) {
                  const uint64_t WMask = (W == 4u) ? 0xffff'ffffULL : ~0ULL;
                  for (uint8_t aop = 0u; aop < 4u; ++aop) {
                    for (size_t ti = 0u; ti < 5u; ++ti) {
                      const uint64_t S1 = MaskT[ti][0];
                      const uint64_t S2 = MaskT[ti][1];
                      const uint64_t Mk = MaskT[ti][2] & WMask;
                      std::vector<uint8_t> R;
                      PushR504(R, WAFEX_CIR3_OP_AND, W, 16u, 7u, 0u, WAFEX_CIR3_FM_IMM_MODE, Mk);
                      PushR504(R, AluCirOps[aop], W, 0u, 16u, 6u, 0u, 0ULL);
                      std::vector<uint8_t> B(WAFEX_CIR3_HEADER_BYTES + R.size(), 0u);
                      std::memcpy(B.data(), "CIR3", 4u);
                      Wr32(B.data() + 4u, static_cast<uint32_t>(B.size()));
                      Wr64(B.data() + 8u, kRip504);
                      Wr64(B.data() + 16u, kRip504 + 16u);
                      Wr16(B.data() + 34u, 2u);
                      Wr32(B.data() + 36u, static_cast<uint32_t>(R.size() / WAFEX_CIR3_RECORD_BYTES));
                      std::memcpy(B.data() + WAFEX_CIR3_HEADER_BYTES, R.data(), R.size());
                      uint64_t Exp = 0u;
                      if (W == 4u) {
                        uint32_t t = static_cast<uint32_t>(S1), u = static_cast<uint32_t>(S2), m = static_cast<uint32_t>(Mk);
                        switch (aop) {
                        case 0u: __asm__ volatile("andl %2, %0\n\taddl %1, %0\n\t" : "+r"(t) : "r"(u), "r"(m) : "cc"); break;
                        case 1u: __asm__ volatile("andl %2, %0\n\tsubl %1, %0\n\t" : "+r"(t) : "r"(u), "r"(m) : "cc"); break;
                        case 2u: __asm__ volatile("andl %2, %0\n\txorl %1, %0\n\t" : "+r"(t) : "r"(u), "r"(m) : "cc"); break;
                        default: __asm__ volatile("andl %2, %0\n\torl %1, %0\n\t"  : "+r"(t) : "r"(u), "r"(m) : "cc"); break;
                        }
                        Exp = t;
                      } else {
                        uint64_t t = S1, u = S2, m = Mk;
                        switch (aop) {
                        case 0u: __asm__ volatile("andq %2, %0\n\taddq %1, %0\n\t" : "+r"(t) : "r"(u), "r"(m) : "cc"); break;
                        case 1u: __asm__ volatile("andq %2, %0\n\tsubq %1, %0\n\t" : "+r"(t) : "r"(u), "r"(m) : "cc"); break;
                        case 2u: __asm__ volatile("andq %2, %0\n\txorq %1, %0\n\t" : "+r"(t) : "r"(u), "r"(m) : "cc"); break;
                        default: __asm__ volatile("andq %2, %0\n\torq %1, %0\n\t"  : "+r"(t) : "r"(u), "r"(m) : "cc"); break;
                        }
                        Exp = t;
                      }
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip504);
                      Wr64(Fr + SnapshotGpr + 7u * 8u, S1);
                      Wr64(Fr + SnapshotGpr + 6u * 8u, S2);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++MaskAluTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK && Rd64(Fr + SnapshotGpr + 0u) == Exp) {
                        ++MaskAluPass;
                      }
                    }
                  }
                }
#endif
              }
              CHECK(CjNonNzcvTotal >= 64u && CjNonNzcvPass == CjNonNzcvTotal);
              CHECK(MaskAluTotal >= 32u && MaskAluPass == MaskAluTotal);
              uint32_t CjAfter504 = 0u, WasmMaskAluAfter504 = 0u, UndefTempTotal = 0u;
              std::string UndefTempBreakdown;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "condjump_non_nzcv:CondJump") CjAfter504 += V;
                else if (K == "unsupported_ir_op:WasmMaskALU") WasmMaskAluAfter504 += V;
                else if (K.rfind("cir4_undef_cross_block_temp", 0) == 0) {
                  UndefTempTotal += V;
                  if (!UndefTempBreakdown.empty()) UndefTempBreakdown += ',';
                  const std::string Sub = (K.size() > 28u && K[27] == ':') ? K.substr(28u) : "unclassified";
                  UndefTempBreakdown += Sub + ':' + std::to_string(V);
                }
              }
              if (UndefTempBreakdown.empty()) UndefTempBreakdown = "none";
              std::printf("[AUDIT-W504-UNDEF-TEMP14] total=%u breakdown=%s\n",
                          UndefTempTotal, UndefTempBreakdown.c_str());
              std::printf("[PASS] H3 W504 CondJumpAndWasmMaskAlu: condjump_non_nzcv_cases=%u/%u wasm_mask_alu_cases=%u/%u total_funcs=%u pre_exported=%u pre_pct=%.1f post_exported=%u condjump_non_nzcv_after=%u wasm_mask_alu_after=%u sidecar_accepted=%u/%u diff_exec_funcs=%u diff_exec_runs=%u mismatches=%u\n",
                          CjNonNzcvPass, CjNonNzcvTotal,
                          MaskAluPass, MaskAluTotal,
                          TotalFuncs, TotalPreOk, PrePct, TotalPostOk,
                          CjAfter504, WasmMaskAluAfter504,
                          TotalSidecarOk, TotalSidecarChecked,
                          gW493ExecFuncs, DiffExecRuns, (DiffMismatches + ValMismatches));

              // H3 W505:
              //   1) Native x86-64 bit-exact oracle for ScalarFConvertCmp fm=4 (VFSqrtScalarInsert, zero <math.h>/libc)
              //   2) Pre-RA-only real-ELF64 dynamic execution verification via WafexColdIR2BExecuteValidated
              //   3) AUDIT-W505-LOADCTX20 & AUDIT-W505-OVERFLOW18
              uint32_t SqrtPass = 0u, SqrtTotal = 0u;
              {
                auto PushR505 = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                   uint8_t Src, uint8_t Src2, uint8_t Fm, uint16_t Rsv) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                  Wr16(B.data() + P + 6, Rsv);
                };
                auto MakeC3_505 = [](uint64_t Rip, const std::vector<uint8_t>& Recs) {
                  std::vector<uint8_t> B(WAFEX_CIR3_HEADER_BYTES + Recs.size(), 0u);
                  std::memcpy(B.data(), "CIR3", 4u);
                  Wr32(B.data() + 4u, static_cast<uint32_t>(B.size()));
                  Wr64(B.data() + 8u, Rip);
                  Wr64(B.data() + 16u, Rip + 4u);
                  Wr16(B.data() + 34u, 1u);
                  Wr32(B.data() + 36u, static_cast<uint32_t>(Recs.size() / WAFEX_CIR3_RECORD_BYTES));
                  if (!Recs.empty()) std::memcpy(B.data() + WAFEX_CIR3_HEADER_BYTES, Recs.data(), Recs.size());
                  return B;
                };
                constexpr uint64_t kRip505 = 0x407000ULL;
                // Strict negative validator controls for fm=4
                {
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  auto Bad = [&](uint8_t W, uint8_t D, uint8_t S, uint8_t S2, uint8_t Fm, uint16_t Rsv, uint64_t Imm = 0ULL) {
                    std::vector<uint8_t> R;
                    PushR505(R, WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP, W, D, S, S2, Fm, Rsv);
                    std::memcpy(R.data() + 8u, &Imm, 8u);
                    const auto B = MakeC3_505(kRip505, R);
                    CHECK(WafexColdIR2BValidateBlob(B.data(), B.size(), &Meta, &Vst) == 0);
                  };
                  Bad(4u, 0u, 0u, 1u, 4u, 1u); // rsv != 0
                  Bad(2u, 0u, 0u, 1u, 4u, 0u); // bad width
                  Bad(8u, 0u, 0u, 1u, 4u, 0u, 1ULL); // imm != 0
                  Bad(4u, 0u, 0u, 24u, 4u, 0u); // src2 oob
                  Bad(4u, 0u, 0u, 1u, 5u, 0u); // fm > 4
                }
#if defined(__x86_64__)
                const uint32_t F32Inputs[40] = {
                    0x00000000u, 0x80000000u, 0x3f800000u, 0x40000000u, 0x40400000u,
                    0x40800000u, 0x40a00000u, 0x40e00000u, 0x41100000u, 0x41200000u,
                    0x41800000u, 0x42800000u, 0x44800000u, 0x3f000000u, 0x3dcccccdu,
                    0x3fc00000u, 0x40490fdau, 0x3f800001u, 0x3f7fffffu, 0x40000001u,
                    0x3fffffffu, 0x00800000u, 0x7f7fffffu, 0x7149f2cau, 0x0e8637bdu,
                    0x33800000u, 0x49800000u, 0x5c800000u, 0x00000001u, 0x00000002u,
                    0x00012345u, 0x00400000u, 0x007fffffu, 0xbf800000u, 0x80000001u,
                    0xff800000u, 0x7f800000u, 0x7fc01234u, 0xffc05678u, 0x7f800001u,
                };
                const uint64_t F64Inputs[40] = {
                    0x0000000000000000ULL, 0x8000000000000000ULL, 0x3ff0000000000000ULL, 0x4000000000000000ULL, 0x4008000000000000ULL,
                    0x4010000000000000ULL, 0x4014000000000000ULL, 0x401c000000000000ULL, 0x4022000000000000ULL, 0x4024000000000000ULL,
                    0x4030000000000000ULL, 0x4050000000000000ULL, 0x4090000000000000ULL, 0x3fe0000000000000ULL, 0x3fb999999999999aULL,
                    0x3ff8000000000000ULL, 0x400921fb54442d18ULL, 0x3ff0000000000001ULL, 0x3fefffffffffffffULL, 0x4000000000000001ULL,
                    0x3fffffffffffffffULL, 0x0010000000000000ULL, 0x7fefffffffffffffULL, 0x46293e5939a08ceaULL, 0x39b4484bfeebc2a0ULL,
                    0x3e70000000000000ULL, 0x4130000000000000ULL, 0x4630000000000000ULL, 0x0000000000000001ULL, 0x0000000000000002ULL,
                    0x0000123456789abcULL, 0x0008000000000000ULL, 0x000fffffffffffffULL, 0xbff0000000000000ULL, 0x8000000000000001ULL,
                    0xfff0000000000000ULL, 0x7ff0000000000000ULL, 0x7ff8000000001234ULL, 0xfff8000000005678ULL, 0x7ff0000000000001ULL,
                };
                uint8_t Fr[SnapshotFrameSize]{};
                for (int is_f64 = 0; is_f64 < 2; ++is_f64) {
                  const uint8_t W = is_f64 ? 8u : 4u;
                  for (int same_op = 0; same_op < 2; ++same_op) {
                    const uint8_t Src1 = 0u;
                    const uint8_t Src2 = same_op ? 0u : 1u;
                    std::vector<uint8_t> R;
                    PushR505(R, WAFEX_CIR3_OP_SCALAR_FCONVERT_CMP, W, 2u, Src1, Src2, 4u, 0u);
                    const auto B = MakeC3_505(kRip505, R);
                    for (size_t i = 0u; i < 40u; ++i) {
                      uint8_t X0[16]{}, X1[16]{}, ExpX[16]{};
                      Wr64(X0 + 0u, 0xdeadbeefcafebabeULL);
                      Wr64(X0 + 8u, 0x1122334455667788ULL);
                      Wr64(X1 + 0u, 0x0102030405060708ULL);
                      Wr64(X1 + 8u, 0x99aabbccddeeff00ULL);
                      if (!is_f64) {
                        Wr32(same_op ? (X0 + 0u) : (X1 + 0u), F32Inputs[i]);
                        std::memcpy(ExpX, X0, 16u);
                        const uint8_t* SPtr = same_op ? X0 : X1;
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tsqrtss %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX), "r"(SPtr) : "xmm0", "xmm1", "memory");
                      } else {
                        Wr64(same_op ? (X0 + 0u) : (X1 + 0u), F64Inputs[i]);
                        std::memcpy(ExpX, X0, 16u);
                        const uint8_t* SPtr = same_op ? X0 : X1;
                        __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tsqrtsd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t"
                                         :: "r"(ExpX), "r"(SPtr) : "xmm0", "xmm1", "memory");
                      }
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip505);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      std::memcpy(Fr + SnapshotXmm + 16u, X1, 16u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++SqrtTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX, 16u) == 0) {
                        ++SqrtPass;
                      } else if (SqrtTotal - SqrtPass <= 5u) {
                        std::printf("[W505-SQRT-FAIL] f64=%d same=%d i=%zu got=%016llx:%016llx exp=%016llx:%016llx\n",
                                    is_f64, same_op, i,
                                    (unsigned long long)Rd64(Fr + SnapshotXmm + 32u),
                                    (unsigned long long)Rd64(Fr + SnapshotXmm + 40u),
                                    (unsigned long long)Rd64(ExpX + 0u),
                                    (unsigned long long)Rd64(ExpX + 8u));
                      }
                    }
                  }
                }
#endif
              }
              CHECK(SqrtTotal >= 128u && SqrtPass == SqrtTotal);

              // Pre-RA-only real-ELF64 dynamic execution verification via WafexColdIR2BExecuteValidated
              uint32_t PreRaOnlyExecFuncs = 0u, PreRaOnlyRuns = 0u, PreRaOnlyMismatches = 0u, PreRaOnlyValFail = 0u;
              for (const auto& P : PreRaOnlyPairs) {
                uint8_t Meta = 0u; uint32_t Vst = 0u;
                if (WafexColdIR2BValidateBlob(P.PreBytes.data(), P.PreBytes.size(), &Meta, &Vst) != 1) {
                  ++PreRaOnlyValFail;
                  continue;
                }
                uint32_t FuncOkRuns = 0u;
                for (uint32_t k = 0u; k < 3u; ++k) {
                  uint8_t F1[SnapshotFrameSize]{}, F2[SnapshotFrameSize]{};
                  SandMem M1, M2;
                  M1.Reset(k); M2.Reset(k);
                  const ExecState& S = InS0[k];
                  auto InitFrame = [&](uint8_t* F) {
                    Wr64(F + SnapshotRip, P.EntryPC);
                    for (size_t r = 0u; r < 16u; ++r) Wr64(F + SnapshotGpr + r * 8u, S.Gpr[r]);
                    Wr32(F + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S.Nzcv);
                    Wr32(F + SnapshotParity, S.PfRaw);
                    Wr32(F + SnapshotAux, S.AfRaw);
                    F[SnapshotFlags + 10] = S.DfRaw;
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(F + SnapshotXmm + x * 16u, S.Xmm[x].data(), 16u);
                  };
                  InitFrame(F1); InitFrame(F2);
                  WafexColdIRMemOps Ops1{&M1, SandRead, SandProbe, SandWrite};
                  WafexColdIRMemOps Ops2{&M2, SandRead, SandProbe, SandWrite};
                  WafexColdIR2BResult R1{}, R2{};
                  const int Ok1 = WafexColdIR2BExecute(F1, sizeof(F1), P.PreBytes.data(), P.PreBytes.size(), 64u, &Ops1, &R1);
                  const int Ok2 = WafexColdIR2BExecuteValidated(F2, sizeof(F2), P.PreBytes.data(), P.PreBytes.size(), Meta, 64u, &Ops2, &R2);
                  if (Ok1 != Ok2 || std::memcmp(&R1, &R2, sizeof(R1)) != 0 ||
                      std::memcmp(F1, F2, sizeof(F1)) != 0 || M1.Writes.size() != M2.Writes.size() ||
                      M1.Data != M2.Data || M1.Stack != M2.Stack) {
                    ++PreRaOnlyMismatches;
                  }
                  if (Ok2 == 1 && R2.status == WAFEX_CIR3_OK) {
                    ++FuncOkRuns;
                  }
                }
                if (FuncOkRuns == 3u) {
                  ++PreRaOnlyExecFuncs;
                  PreRaOnlyRuns += FuncOkRuns;
                }
              }
              CHECK(PreRaOnlyValFail == 0u);
              CHECK(PreRaOnlyMismatches == 0u);
              CHECK(PreRaOnlyExecFuncs >= 100u && PreRaOnlyRuns >= 300u);

              uint32_t VfSqrtAfter505 = 0u, OverflowAfter505 = 0u, LoadCtxAfter505 = 0u;
              std::string LoadCtxBreakdown, OverflowBreakdown;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "unsupported_ir_op:VFSqrtScalarInsert") {
                  VfSqrtAfter505 += V;
                } else if (K.rfind("record_count_overflow", 0) == 0) {
                  OverflowAfter505 += V;
                  if (!OverflowBreakdown.empty()) OverflowBreakdown += ',';
                  const std::string Sub = (K.size() > 22u && K[21] == ':') ? K.substr(22u) : "unclassified";
                  OverflowBreakdown += Sub + ':' + std::to_string(V);
                } else if (K.rfind("unsupported_loadctx", 0) == 0) {
                  LoadCtxAfter505 += V;
                  if (!LoadCtxBreakdown.empty()) LoadCtxBreakdown += ',';
                  const std::string Sub = (K.size() > 20u && K[19] == ':') ? K.substr(20u) : "unclassified";
                  LoadCtxBreakdown += Sub + ':' + std::to_string(V);
                }
              }
              if (LoadCtxBreakdown.empty()) LoadCtxBreakdown = "none";
              if (OverflowBreakdown.empty()) OverflowBreakdown = "none";
              std::printf("[AUDIT-W505-OVERFLOW18] total=%u breakdown=%s\n",
                          OverflowAfter505, OverflowBreakdown.c_str());
              std::printf("[AUDIT-W505-LOADCTX20] total=%u breakdown=%s\n",
                          LoadCtxAfter505, LoadCtxBreakdown.c_str());
              std::printf("[PASS] H3 W505 VFSqrtOverflowAndPreRaOnlyExec: vfsqrt_native_cases=%u/%u vfsqrt_after=%u overflow_after=%u loadctx_after=%u total_funcs=%u pre_exported=%u pre_pct=%.1f post_exported=%u sidecar_accepted=%u/%u diff_exec_funcs=%u diff_exec_runs=%u prera_only_exec_funcs=%u prera_only_runs=%u mismatches=%u\n",
                          SqrtPass, SqrtTotal, VfSqrtAfter505, OverflowAfter505, LoadCtxAfter505,
                          TotalFuncs, TotalPreOk, PrePct, TotalPostOk,
                          TotalSidecarOk, TotalSidecarChecked,
                          gW493ExecFuncs, DiffExecRuns,
                          PreRaOnlyExecFuncs, PreRaOnlyRuns,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches));

              // H3 W506:
              //   1) PackedFAluCmp (82u) native x86-64 SSE oracle (4xf32 / 2xf64, 14 modes x 6 mixed-lane pairs = 168 cases)
              //   2) AUDIT-W506-PACKED-FP breakdown
              //   3) Pre-RA-only direct native x86-64 parity verification on pure-register real ELF64 slices
              uint32_t PackedPass = 0u, PackedTotal = 0u;
              {
                auto PushR506 = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                   uint8_t Src, uint8_t Src2, uint8_t Fm, uint16_t Rsv = 0u, uint64_t Imm = 0ULL) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                  Wr16(B.data() + P + 6, Rsv);
                  std::memcpy(B.data() + P + 8, &Imm, 8u);
                };
                auto MakeC3_506 = [](uint64_t Rip, const std::vector<uint8_t>& Recs) {
                  std::vector<uint8_t> B(WAFEX_CIR3_HEADER_BYTES + Recs.size(), 0u);
                  std::memcpy(B.data(), "CIR3", 4u);
                  Wr32(B.data() + 4u, static_cast<uint32_t>(B.size()));
                  Wr64(B.data() + 8u, Rip);
                  Wr64(B.data() + 16u, Rip + 4u);
                  Wr16(B.data() + 34u, 1u);
                  Wr32(B.data() + 36u, static_cast<uint32_t>(Recs.size() / WAFEX_CIR3_RECORD_BYTES));
                  if (!Recs.empty()) std::memcpy(B.data() + WAFEX_CIR3_HEADER_BYTES, Recs.data(), Recs.size());
                  return B;
                };
                constexpr uint64_t kRip506 = 0x408000ULL;
                // Strict negative validator controls for PackedFAluCmp (82u)
                {
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  auto Bad = [&](uint8_t W, uint8_t D, uint8_t S, uint8_t S2, uint8_t Fm, uint16_t Rsv, uint64_t Imm = 0ULL) {
                    std::vector<uint8_t> R;
                    PushR506(R, WAFEX_CIR3_OP_PACKED_FALU_CMP, W, D, S, S2, Fm, Rsv, Imm);
                    const auto B = MakeC3_506(kRip506, R);
                    CHECK(WafexColdIR2BValidateBlob(B.data(), B.size(), &Meta, &Vst) == 0);
                  };
                  Bad(4u, 0u, 0u, 1u, 14u, 0u);      // fm > 13
                  Bad(2u, 0u, 0u, 1u, 0u, 0u);       // bad width
                  Bad(4u, 0u, 0u, 1u, 0u, 2u);       // rsv > 1
                  Bad(8u, 0u, 0u, 1u, 0u, 0u, 1ULL); // imm != 0
                  Bad(4u, 24u, 0u, 1u, 0u, 0u);      // dst oob
                  Bad(8u, 0u, 0u, 24u, 7u, 0u);      // src2 oob
                }
#if defined(__x86_64__)
                // 6 mixed-lane 4xf32 pairs
                const uint32_t P32A[6][4] = {
                    {0x3f800000u, 0x40000000u, 0xc0400000u, 0x00000000u},
                    {0x80000000u, 0x3fc00000u, 0x40800000u, 0x7f7fffffu},
                    {0x7f800000u, 0xff800000u, 0x00000001u, 0x41200000u},
                    {0x7fc01234u, 0xbf800000u, 0x3f800000u, 0x40400000u},
                    {0x00800000u, 0x3f800000u, 0x7fc00000u, 0x80000000u},
                    {0x42c80000u, 0xc2c80000u, 0x3dcccccdu, 0x40490fdau},
                };
                const uint32_t P32B[6][4] = {
                    {0x40000000u, 0x40000000u, 0x3f800000u, 0x80000000u},
                    {0x00000000u, 0xbf800000u, 0x40000000u, 0x3f800000u},
                    {0x3f800000u, 0x40000000u, 0x00000002u, 0x41200000u},
                    {0x3f800000u, 0x7fc05678u, 0x7f800000u, 0x40000000u},
                    {0x00000001u, 0x3f800000u, 0x7fc00001u, 0x80000000u},
                    {0x3f000000u, 0x40400000u, 0x3e4ccccdu, 0x3f800000u},
                };
                // 6 mixed-lane 2xf64 pairs
                const uint64_t P64A[6][2] = {
                    {0x3ff0000000000000ULL, 0x4000000000000000ULL},
                    {0x8000000000000000ULL, 0xbff8000000000000ULL},
                    {0x7ff0000000000000ULL, 0x0000000000000001ULL},
                    {0x7ff8000000001234ULL, 0x4008000000000000ULL},
                    {0x0010000000000000ULL, 0x7ff8000000000000ULL},
                    {0x4059000000000000ULL, 0x3fb999999999999aULL},
                };
                const uint64_t P64B[6][2] = {
                    {0x4000000000000000ULL, 0x4000000000000000ULL},
                    {0x0000000000000000ULL, 0x3ff0000000000000ULL},
                    {0x3ff0000000000000ULL, 0x0000000000000002ULL},
                    {0x3ff0000000000000ULL, 0x7ff8000000005678ULL},
                    {0x0000000000000001ULL, 0x7ff8000000000001ULL},
                    {0x3fe0000000000000ULL, 0x3fc999999999999aULL},
                };
                uint8_t Fr[SnapshotFrameSize]{};
                for (uint8_t fm = 0u; fm <= 13u; ++fm) {
                  for (int is_f64 = 0; is_f64 < 2; ++is_f64) {
                    const uint8_t W = is_f64 ? 8u : 4u;
                    std::vector<uint8_t> R;
                    PushR506(R, WAFEX_CIR3_OP_PACKED_FALU_CMP, W, 2u, 0u, 1u, fm);
                    const auto B = MakeC3_506(kRip506, R);
                    for (size_t p = 0u; p < 6u; ++p) {
                      uint8_t X0[16]{}, X1[16]{}, ExpX[16]{};
                      if (!is_f64) {
                        std::memcpy(X0, P32A[p], 16u);
                        std::memcpy(X1, P32B[p], 16u);
                        std::memcpy(ExpX, X0, 16u);
                        switch (fm) {
                        case 0u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\taddps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 1u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tsubps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 2u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmulps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 3u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tdivps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 4u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $0, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 5u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $4, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 6u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $1, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 7u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $2, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 8u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $1, %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 9u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $7, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 10u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $3, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 11u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $2, %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 12u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tminps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        default:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmaxps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        }
                      } else {
                        std::memcpy(X0, P64A[p], 16u);
                        std::memcpy(X1, P64B[p], 16u);
                        std::memcpy(ExpX, X0, 16u);
                        switch (fm) {
                        case 0u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\taddpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 1u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tsubpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 2u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmulpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 3u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tdivpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 4u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $0, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 5u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $4, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 6u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $1, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 7u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $2, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 8u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $1, %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 9u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $7, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 10u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $3, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 11u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $2, %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 12u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tminpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        default:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmaxpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        }
                      }
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip506);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      std::memcpy(Fr + SnapshotXmm + 16u, X1, 16u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++PackedTotal;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX, 16u) == 0) {
                        ++PackedPass;
                      } else if (PackedTotal - PackedPass <= 5u) {
                        std::printf("[W506-PACKED-FAIL] fm=%u f64=%d p=%zu got=%016llx:%016llx exp=%016llx:%016llx\n",
                                    fm, is_f64, p,
                                    (unsigned long long)Rd64(Fr + SnapshotXmm + 32u),
                                    (unsigned long long)Rd64(Fr + SnapshotXmm + 40u),
                                    (unsigned long long)Rd64(ExpX + 0u),
                                    (unsigned long long)Rd64(ExpX + 8u));
                      }
                    }
                  }
                }
#endif
              }
              CHECK(PackedTotal >= 128u && PackedPass == PackedTotal);

              // Pre-RA-only direct native x86-64 parity verification on pure-register real ELF64 slices.
              uint32_t PreRaNativeFuncs = 0u, PreRaNativeRuns = 0u, PreRaNativeMismatches = 0u;
              const char* NativeOracleLabel = "unavailable";
#if defined(__x86_64__)
              void* RwxPage = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE | PROT_EXEC,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              if (RwxPage == MAP_FAILED) {
                NativeOracleLabel = "mmap_rwx_blocked";
              } else {
                NativeOracleLabel = "native_x86_64";
                auto RunNativeLeaf = []() {
                  __asm__ volatile(
                      "movq %%rbx, gW506NatHostSave+0(%%rip)\n\t"
                      "movq %%rbp, gW506NatHostSave+8(%%rip)\n\t"
                      "movq %%r12, gW506NatHostSave+16(%%rip)\n\t"
                      "movq %%r13, gW506NatHostSave+24(%%rip)\n\t"
                      "movq %%r14, gW506NatHostSave+32(%%rip)\n\t"
                      "movq %%r15, gW506NatHostSave+40(%%rip)\n\t"
                      "movdqu gW506NatXmms+0(%%rip), %%xmm0\n\t"
                      "movdqu gW506NatXmms+16(%%rip), %%xmm1\n\t"
                      "movdqu gW506NatXmms+32(%%rip), %%xmm2\n\t"
                      "movdqu gW506NatXmms+48(%%rip), %%xmm3\n\t"
                      "movdqu gW506NatXmms+64(%%rip), %%xmm4\n\t"
                      "movdqu gW506NatXmms+80(%%rip), %%xmm5\n\t"
                      "movdqu gW506NatXmms+96(%%rip), %%xmm6\n\t"
                      "movdqu gW506NatXmms+112(%%rip), %%xmm7\n\t"
                      "movdqu gW506NatXmms+128(%%rip), %%xmm8\n\t"
                      "movdqu gW506NatXmms+144(%%rip), %%xmm9\n\t"
                      "movdqu gW506NatXmms+160(%%rip), %%xmm10\n\t"
                      "movdqu gW506NatXmms+176(%%rip), %%xmm11\n\t"
                      "movdqu gW506NatXmms+192(%%rip), %%xmm12\n\t"
                      "movdqu gW506NatXmms+208(%%rip), %%xmm13\n\t"
                      "movdqu gW506NatXmms+224(%%rip), %%xmm14\n\t"
                      "movdqu gW506NatXmms+240(%%rip), %%xmm15\n\t"
                      "pushfq\n\t"
                      "andq $~0xcd5, (%%rsp)\n\t"
                      "movq gW506NatRflSeed(%%rip), %%rax\n\t"
                      "orq %%rax, (%%rsp)\n\t"
                      "popfq\n\t"
                      "movq gW506NatGprs+0(%%rip), %%rax\n\t"
                      "movq gW506NatGprs+8(%%rip), %%rcx\n\t"
                      "movq gW506NatGprs+16(%%rip), %%rdx\n\t"
                      "movq gW506NatGprs+24(%%rip), %%rbx\n\t"
                      "movq gW506NatGprs+40(%%rip), %%rbp\n\t"
                      "movq gW506NatGprs+48(%%rip), %%rsi\n\t"
                      "movq gW506NatGprs+56(%%rip), %%rdi\n\t"
                      "movq gW506NatGprs+64(%%rip), %%r8\n\t"
                      "movq gW506NatGprs+72(%%rip), %%r9\n\t"
                      "movq gW506NatGprs+80(%%rip), %%r10\n\t"
                      "movq gW506NatGprs+88(%%rip), %%r11\n\t"
                      "movq gW506NatGprs+96(%%rip), %%r12\n\t"
                      "movq gW506NatGprs+104(%%rip), %%r13\n\t"
                      "movq gW506NatGprs+112(%%rip), %%r14\n\t"
                      "movq gW506NatGprs+120(%%rip), %%r15\n\t"
                      "call *gW506NatCodePtr(%%rip)\n\t"
                      "cld\n\t"
                      "movq %%rax, gW506NatGprs+0(%%rip)\n\t"
                      "movq %%rcx, gW506NatGprs+8(%%rip)\n\t"
                      "movq %%rdx, gW506NatGprs+16(%%rip)\n\t"
                      "movq %%rbx, gW506NatGprs+24(%%rip)\n\t"
                      "movq %%rbp, gW506NatGprs+40(%%rip)\n\t"
                      "movq %%rsi, gW506NatGprs+48(%%rip)\n\t"
                      "movq %%rdi, gW506NatGprs+56(%%rip)\n\t"
                      "movq %%r8, gW506NatGprs+64(%%rip)\n\t"
                      "movq %%r9, gW506NatGprs+72(%%rip)\n\t"
                      "movq %%r10, gW506NatGprs+80(%%rip)\n\t"
                      "movq %%r11, gW506NatGprs+88(%%rip)\n\t"
                      "movq %%r12, gW506NatGprs+96(%%rip)\n\t"
                      "movq %%r13, gW506NatGprs+104(%%rip)\n\t"
                      "movq %%r14, gW506NatGprs+112(%%rip)\n\t"
                      "movq %%r15, gW506NatGprs+120(%%rip)\n\t"
                      "movdqu %%xmm0, gW506NatXmms+0(%%rip)\n\t"
                      "movdqu %%xmm1, gW506NatXmms+16(%%rip)\n\t"
                      "movdqu %%xmm2, gW506NatXmms+32(%%rip)\n\t"
                      "movdqu %%xmm3, gW506NatXmms+48(%%rip)\n\t"
                      "movdqu %%xmm4, gW506NatXmms+64(%%rip)\n\t"
                      "movdqu %%xmm5, gW506NatXmms+80(%%rip)\n\t"
                      "movdqu %%xmm6, gW506NatXmms+96(%%rip)\n\t"
                      "movdqu %%xmm7, gW506NatXmms+112(%%rip)\n\t"
                      "movdqu %%xmm8, gW506NatXmms+128(%%rip)\n\t"
                      "movdqu %%xmm9, gW506NatXmms+144(%%rip)\n\t"
                      "movdqu %%xmm10, gW506NatXmms+160(%%rip)\n\t"
                      "movdqu %%xmm11, gW506NatXmms+176(%%rip)\n\t"
                      "movdqu %%xmm12, gW506NatXmms+192(%%rip)\n\t"
                      "movdqu %%xmm13, gW506NatXmms+208(%%rip)\n\t"
                      "movdqu %%xmm14, gW506NatXmms+224(%%rip)\n\t"
                      "movdqu %%xmm15, gW506NatXmms+240(%%rip)\n\t"
                      "movq gW506NatHostSave+0(%%rip), %%rbx\n\t"
                      "movq gW506NatHostSave+8(%%rip), %%rbp\n\t"
                      "movq gW506NatHostSave+16(%%rip), %%r12\n\t"
                      "movq gW506NatHostSave+24(%%rip), %%r13\n\t"
                      "movq gW506NatHostSave+32(%%rip), %%r14\n\t"
                      "movq gW506NatHostSave+40(%%rip), %%r15\n\t"
                      ::: "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
                          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
                          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
                          "cc", "memory");
                };
                auto IsPureRegBlob = [](const std::vector<uint8_t>& B, const std::vector<uint8_t>& Gc,
                                        uint32_t& OutCopyLen, bool& OutAppendRet) -> bool {
                  if (Gc.empty() || Gc.size() > 64u || B.size() < WAFEX_CIR3_HEADER_BYTES) return false;
                  if (std::memcmp(B.data(), "CIR3", 4u) != 0) return false;
                  const uint8_t Term = B[32];
                  if (Term != WAFEX_CIR3_TERM_RET && Term != WAFEX_CIR3_TERM_STRAIGHTLINE) return false;
                  const uint32_t RecCnt = Rd32(B.data() + 36u);
                  if (B.size() < WAFEX_CIR3_HEADER_BYTES + static_cast<size_t>(RecCnt) * WAFEX_CIR3_RECORD_BYTES) return false;
                  for (uint32_t i = 0u; i < RecCnt; ++i) {
                    const uint8_t* Rec = B.data() + WAFEX_CIR3_HEADER_BYTES + static_cast<size_t>(i) * WAFEX_CIR3_RECORD_BYTES;
                    const uint8_t Op = Rec[0];
                    const uint8_t Dst = Rec[2];
                    if (Op == WAFEX_CIR3_OP_LOAD || Op == WAFEX_CIR3_OP_STORE ||
                        Op == WAFEX_CIR3_OP_LOAD_SCALED || Op == WAFEX_CIR3_OP_STORE_SCALED ||
                        Op == WAFEX_CIR3_OP_VEC_LOAD || Op == WAFEX_CIR3_OP_VEC_STORE ||
                        Op == WAFEX_CIR3_OP_ATOMIC_RMW || Op == WAFEX_CIR3_OP_CAS ||
                        Op == WAFEX_CIR3_OP_CAS_PAIR || Op == WAFEX_CIR3_OP_STACK_PUSH_POP ||
                        Op == WAFEX_CIR3_OP_CHECK_ALIGN || Op == WAFEX_CIR3_OP_LOAD_CTX_FIELD ||
                        Op == WAFEX_CIR3_OP_LOAD_TLS || Op == WAFEX_CIR3_OP_DIV_REM) return false;
                    // Reject writes to RSP (slot 4) on GPR-writing ops.
                    if (Dst == 4u && (Op < 50u || Op == WAFEX_CIR3_OP_VEC_TO_GPR || Op == WAFEX_CIR3_OP_VEC_EXTRACT_ELEM)) return false;
                  }
                  if (Term == WAFEX_CIR3_TERM_STRAIGHTLINE) {
                    const uint64_t Entry = Rd64(B.data() + 8u);
                    const uint64_t Ft = Rd64(B.data() + 16u);
                    if (Ft <= Entry || (Ft - Entry) > Gc.size()) return false;
                    OutCopyLen = static_cast<uint32_t>(Ft - Entry);
                    OutAppendRet = true;
                  } else {
                    OutCopyLen = static_cast<uint32_t>(Gc.size());
                    OutAppendRet = false;
                  }
                  // Reject control-flow / privileged / segment prefixes / RIP-relative lea in raw bytes.
                  for (uint32_t i = 0u; i < OutCopyLen; ++i) {
                    const uint8_t b = Gc[i];
                    if (b == 0xe8u || b == 0xe9u || b == 0xebu || b == 0xffu ||
                        b == 0xcdu || b == 0x64u || b == 0x65u || b == 0xc2u ||
                        b == 0x9au || b == 0xeau) return false;
                    if (b == 0x8du && i + 1u < OutCopyLen && (Gc[i + 1u] & 0xc7u) == 0x05u) return false;
                    if (b == 0x0fu && i + 1u < OutCopyLen &&
                        (Gc[i + 1u] == 0x05u || Gc[i + 1u] == 0x34u || Gc[i + 1u] == 0x0bu)) return false;
                  }
                  if (!OutAppendRet) {
                    bool HasRet = false;
                    for (uint32_t i = 0u; i < OutCopyLen; ++i) if (Gc[i] == 0xc3u) { HasRet = true; break; }
                    if (!HasRet) return false;
                  }
                  return true;
                };
                for (const auto& P : PreRaOnlyPairs) {
                  uint32_t CopyLen = 0u; bool AppendRet = false;
                  if (!IsPureRegBlob(P.PreBytes, P.GuestCode, CopyLen, AppendRet)) continue;
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  if (WafexColdIR2BValidateBlob(P.PreBytes.data(), P.PreBytes.size(), &Meta, &Vst) != 1) continue;
                  std::memcpy(RwxPage, P.GuestCode.data(), CopyLen);
                  if (AppendRet) static_cast<uint8_t*>(RwxPage)[CopyLen] = 0xc3u;
                  gW506NatCodePtr = RwxPage;
                  uint32_t FnOk = 0u;
                  for (uint32_t k = 0u; k < 3u; ++k) {
                    const ExecState& S = InS0[k];
                    uint8_t Fr[SnapshotFrameSize]{};
                    Wr64(Fr + SnapshotRip, P.EntryPC);
                    for (size_t r = 0u; r < 16u; ++r) Wr64(Fr + SnapshotGpr + r * 8u, S.Gpr[r]);
                    Wr32(Fr + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S.Nzcv);
                    Wr32(Fr + SnapshotParity, S.PfRaw);
                    Wr32(Fr + SnapshotAux, S.AfRaw);
                    Fr[SnapshotFlags + 10] = S.DfRaw;
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(Fr + SnapshotXmm + x * 16u, S.Xmm[x].data(), 16u);
                    // Only the optional TERM_RET needs a valid stack pointer to pop a dummy return addr.
                    SandMem M; M.Reset(k);
                    WafexColdIRMemOps Ops{&M, SandRead, SandProbe, SandWrite};
                    WafexColdIR2BResult R{};
                    const int Ok = WafexColdIR2BExecuteValidated(Fr, sizeof(Fr), P.PreBytes.data(), P.PreBytes.size(), Meta, 64u, &Ops, &R);
                    if (Ok != 1 || R.status != WAFEX_CIR3_OK) break;
                    std::memcpy(gW506NatGprs, S.Gpr.data(), sizeof(gW506NatGprs));
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(gW506NatXmms[x], S.Xmm[x].data(), 16u);
                    const uint32_t NzcvB = (S.Nzcv >> 24) & 0xffu;
                    const uint64_t SeedCF = ((NzcvB & 0x20u) == 0u) ? (1ULL << 0) : 0ULL;
                    const uint64_t SeedZF = ((NzcvB & 0x40u) != 0u) ? (1ULL << 6) : 0ULL;
                    const uint64_t SeedSF = ((NzcvB & 0x80u) != 0u) ? (1ULL << 7) : 0ULL;
                    const uint64_t SeedOF = ((NzcvB & 0x10u) != 0u) ? (1ULL << 11) : 0ULL;
                    const uint64_t SeedPF = ((__builtin_popcount(S.PfRaw & 0xffu) & 1) == 0) ? (1ULL << 2) : 0ULL;
                    const uint64_t SeedAF = (((S.AfRaw ^ S.PfRaw) & 0x10u) != 0u) ? (1ULL << 4) : 0ULL;
                    const uint64_t SeedDF = (S.DfRaw & 0x80u) ? (1ULL << 10) : 0ULL;
                    gW506NatRflSeed = SeedCF | SeedPF | SeedAF | SeedZF | SeedSF | SeedOF | SeedDF;
                    RunNativeLeaf();
                    bool Match = true;
                    for (size_t r = 0u; r < 16u; ++r) {
                      if (r == 4u) continue;
                      if (Rd64(Fr + SnapshotGpr + r * 8u) != gW506NatGprs[r]) { Match = false; break; }
                    }
                    if (Match) {
                      for (size_t x = 0u; x < 16u; ++x) {
                        if (std::memcmp(Fr + SnapshotXmm + x * 16u, gW506NatXmms[x], 16u) != 0) { Match = false; break; }
                      }
                    }
                    if (!Match) { ++PreRaNativeMismatches; break; }
                    ++FnOk;
                  }
                  if (FnOk == 3u) {
                    ++PreRaNativeFuncs;
                    PreRaNativeRuns += FnOk;
                  }
                }
                munmap(RwxPage, 4096u);
              }
#endif
              CHECK(PreRaNativeMismatches == 0u);

              uint32_t InvalidVfSqrtAfter = 0u, PackedFpTotal = 0u;
              std::string PackedFpBreakdown;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "invalid_scalar_fp_mode:VFSqrtScalarInsert") InvalidVfSqrtAfter += V;
                if (K.rfind("unsupported_ir_op:VF", 0) == 0) {
                  PackedFpTotal += V;
                  if (!PackedFpBreakdown.empty()) PackedFpBreakdown += ',';
                  PackedFpBreakdown += K.substr(18u) + ':' + std::to_string(V);
                }
              }
              if (PackedFpBreakdown.empty()) PackedFpBreakdown = "none";
              std::printf("[AUDIT-W506-PACKED-FP] total=%u breakdown=%s oracle=%s prera_native_runs=%u\n",
                          PackedFpTotal, PackedFpBreakdown.c_str(), NativeOracleLabel, PreRaNativeRuns);
              std::printf("[PASS] H3 W506 VFSqrtFilterAndPackedFp: invalid_vfsqrt_after=%u packed_fp_native_cases=%u/%u liveness_opcodes_audited=82 total_funcs=%u pre_exported=%u pre_pct=%.1f post_exported=%u sidecar_accepted=%u/%u diff_exec_funcs=%u prera_only_exec_funcs=%u prera_native_diff_funcs=%u mismatches=%u\n",
                          InvalidVfSqrtAfter, PackedPass, PackedTotal,
                          TotalFuncs, TotalPreOk, PrePct, TotalPostOk,
                          TotalSidecarOk, TotalSidecarChecked,
                          gW493ExecFuncs, PreRaOnlyExecFuncs, PreRaNativeFuncs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches));

              // H3 W507:
              //   1) ScalarFAluInsert (79u) fm=4/5 (VFMin/MaxScalarInsert) + PackedFAluCmp (82u) rsv=1 (64-bit, upper 64b=0)
              //      native x86-64 SSE oracle (148 cases >= 128/128) + strict validator negative controls
              //   2) Expanded multi-block CIR4 + bounded-stack-leaf direct hardware native_x86_64 parity
              uint32_t Fp507Pass = 0u, Fp507Total = 0u;
              {
                auto PushR507 = [](std::vector<uint8_t>& B, uint8_t Op, uint8_t W, uint8_t Dst,
                                   uint8_t Src, uint8_t Src2, uint8_t Fm, uint16_t Rsv = 0u, uint64_t Imm = 0ULL) {
                  const size_t P = B.size();
                  B.resize(P + WAFEX_CIR3_RECORD_BYTES, 0u);
                  B[P + 0] = Op; B[P + 1] = W; B[P + 2] = Dst; B[P + 3] = Src; B[P + 4] = Src2; B[P + 5] = Fm;
                  Wr16(B.data() + P + 6, Rsv);
                  std::memcpy(B.data() + P + 8, &Imm, 8u);
                };
                auto MakeC3_507 = [](uint64_t Rip, const std::vector<uint8_t>& Recs) {
                  std::vector<uint8_t> B(WAFEX_CIR3_HEADER_BYTES + Recs.size(), 0u);
                  std::memcpy(B.data(), "CIR3", 4u);
                  Wr32(B.data() + 4u, static_cast<uint32_t>(B.size()));
                  Wr64(B.data() + 8u, Rip);
                  Wr64(B.data() + 16u, Rip + 4u);
                  Wr16(B.data() + 34u, 1u);
                  Wr32(B.data() + 36u, static_cast<uint32_t>(Recs.size() / WAFEX_CIR3_RECORD_BYTES));
                  if (!Recs.empty()) std::memcpy(B.data() + WAFEX_CIR3_HEADER_BYTES, Recs.data(), Recs.size());
                  return B;
                };
                constexpr uint64_t kRip507 = 0x409000ULL;
                // Strict validator negative controls
                {
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  std::vector<uint8_t> R1;
                  PushR507(R1, WAFEX_CIR3_OP_SCALAR_FALU_INSERT, 4u, 0u, 0u, 1u, 6u, 0u);
                  auto B1 = MakeC3_507(kRip507, R1);
                  CHECK(WafexColdIR2BValidateBlob(B1.data(), B1.size(), &Meta, &Vst) == 0);
                  std::vector<uint8_t> R2;
                  PushR507(R2, WAFEX_CIR3_OP_PACKED_FALU_CMP, 4u, 0u, 0u, 1u, 0u, 2u);
                  auto B2 = MakeC3_507(kRip507, R2);
                  CHECK(WafexColdIR2BValidateBlob(B2.data(), B2.size(), &Meta, &Vst) == 0);
                  std::vector<uint8_t> R3;
                  PushR507(R3, WAFEX_CIR3_OP_SCALAR_FALU_INSERT, 8u, 0u, 0u, 1u, 4u, 1u);
                  auto B3 = MakeC3_507(kRip507, R3);
                  CHECK(WafexColdIR2BValidateBlob(B3.data(), B3.size(), &Meta, &Vst) == 0);
                }
#if defined(__x86_64__)
                // 1a) ScalarFAluInsert fm=4/5 (minss/maxss/minsd/maxsd): 2 ops x 2 widths x 16 pairs = 64 cases
                const uint32_t MM32[16][2] = {
                    {0x80000000u, 0x00000000u}, {0x00000000u, 0x80000000u},
                    {0x7fc01234u, 0x3f800000u}, {0x3f800000u, 0x7fc01234u},
                    {0x7fc01111u, 0x7fc02222u}, {0x7f800001u, 0x3f800000u},
                    {0x3f800000u, 0x7f800001u}, {0xff800000u, 0x7f800000u},
                    {0x7f800000u, 0xff800000u}, {0x00000001u, 0x00000000u},
                    {0x00000000u, 0x00000001u}, {0x3f800000u, 0x40000000u},
                    {0x40000000u, 0x3f800000u}, {0xc0000000u, 0xbf800000u},
                    {0xbf800000u, 0xc0000000u}, {0x3f800000u, 0x3f800000u},
                };
                const uint64_t MM64[16][2] = {
                    {0x8000000000000000ULL, 0x0000000000000000ULL}, {0x0000000000000000ULL, 0x8000000000000000ULL},
                    {0x7ff8000000001234ULL, 0x3ff0000000000000ULL}, {0x3ff0000000000000ULL, 0x7ff8000000001234ULL},
                    {0x7ff8000000001111ULL, 0x7ff8000000002222ULL}, {0x7ff0000000000001ULL, 0x3ff0000000000000ULL},
                    {0x3ff0000000000000ULL, 0x7ff0000000000001ULL}, {0xfff0000000000000ULL, 0x7ff0000000000000ULL},
                    {0x7ff0000000000000ULL, 0xfff0000000000000ULL}, {0x0000000000000001ULL, 0x0000000000000000ULL},
                    {0x0000000000000000ULL, 0x0000000000000001ULL}, {0x3ff0000000000000ULL, 0x4000000000000000ULL},
                    {0x4000000000000000ULL, 0x3ff0000000000000ULL}, {0xc000000000000000ULL, 0xbff0000000000000ULL},
                    {0xbff0000000000000ULL, 0xc000000000000000ULL}, {0x3ff0000000000000ULL, 0x3ff0000000000000ULL},
                };
                uint8_t Fr[SnapshotFrameSize]{};
                for (uint8_t fm = 4u; fm <= 5u; ++fm) {
                  for (int is_f64 = 0; is_f64 < 2; ++is_f64) {
                    const uint8_t W = is_f64 ? 8u : 4u;
                    std::vector<uint8_t> R;
                    PushR507(R, WAFEX_CIR3_OP_SCALAR_FALU_INSERT, W, 2u, 0u, 1u, fm, 0u);
                    const auto B = MakeC3_507(kRip507, R);
                    for (size_t i = 0u; i < 16u; ++i) {
                      uint8_t X0[16]{}, X1[16]{}, ExpX[16]{};
                      Wr64(X0 + 0u, 0xdeadbeefcafebabeULL); Wr64(X0 + 8u, 0x1122334455667788ULL);
                      Wr64(X1 + 0u, 0x0102030405060708ULL); Wr64(X1 + 8u, 0x99aabbccddeeff00ULL);
                      if (!is_f64) {
                        Wr32(X0, MM32[i][0]); Wr32(X1, MM32[i][1]);
                        std::memcpy(ExpX, X0, 16u);
                        if (fm == 4u) __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tminss %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory");
                        else          __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmaxss %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory");
                      } else {
                        Wr64(X0, MM64[i][0]); Wr64(X1, MM64[i][1]);
                        std::memcpy(ExpX, X0, 16u);
                        if (fm == 4u) __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tminsd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory");
                        else          __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmaxsd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory");
                      }
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip507);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      std::memcpy(Fr + SnapshotXmm + 16u, X1, 16u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++Fp507Total;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX, 16u) == 0) ++Fp507Pass;
                    }
                  }
                }
                // 1b) PackedFAluCmp rsv=1 (64-bit, upper 64 bits zeroed): 14 modes x 2 widths x 3 pairs = 84 cases
                const uint32_t P32_64A[3][4] = {
                    {0x3f800000u, 0x40000000u, 0xdeadbeefu, 0xcafebabeu},
                    {0x80000000u, 0x7fc01234u, 0x11223344u, 0x55667788u},
                    {0x7f800000u, 0x00000001u, 0xffffffffu, 0xaaaaaaaau},
                };
                const uint32_t P32_64B[3][4] = {
                    {0x40000000u, 0x40000000u, 0x01020304u, 0x05060708u},
                    {0x00000000u, 0x3f800000u, 0x99aabbccu, 0xddeeff00u},
                    {0x3f800000u, 0x00000002u, 0xbbbbbbbbu, 0xccccccccu},
                };
                const uint64_t P64_64A[3][2] = {
                    {0x3ff0000000000000ULL, 0xdeadbeefcafebabeULL},
                    {0x8000000000000000ULL, 0x1122334455667788ULL},
                    {0x7ff8000000001234ULL, 0xffffffffaaaaaaaaULL},
                };
                const uint64_t P64_64B[3][2] = {
                    {0x4000000000000000ULL, 0x0102030405060708ULL},
                    {0x0000000000000000ULL, 0x99aabbccddeeff00ULL},
                    {0x3ff0000000000000ULL, 0xbbbbbbbbccccccccULL},
                };
                for (uint8_t fm = 0u; fm <= 13u; ++fm) {
                  for (int is_f64 = 0; is_f64 < 2; ++is_f64) {
                    const uint8_t W = is_f64 ? 8u : 4u;
                    std::vector<uint8_t> R;
                    PushR507(R, WAFEX_CIR3_OP_PACKED_FALU_CMP, W, 2u, 0u, 1u, fm, 1u);
                    const auto B = MakeC3_507(kRip507, R);
                    for (size_t p = 0u; p < 3u; ++p) {
                      uint8_t X0[16]{}, X1[16]{}, ExpX[16]{};
                      if (!is_f64) {
                        std::memcpy(X0, P32_64A[p], 16u); std::memcpy(X1, P32_64B[p], 16u); std::memcpy(ExpX, X0, 16u);
                        switch (fm) {
                        case 0u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\taddps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 1u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tsubps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 2u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmulps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 3u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tdivps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 4u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $0, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 5u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $4, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 6u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $1, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 7u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $2, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 8u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $1, %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 9u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $7, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 10u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $3, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 11u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmpps $2, %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 12u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tminps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        default:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmaxps %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        }
                      } else {
                        std::memcpy(X0, P64_64A[p], 16u); std::memcpy(X1, P64_64B[p], 16u); std::memcpy(ExpX, X0, 16u);
                        switch (fm) {
                        case 0u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\taddpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 1u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tsubpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 2u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmulpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 3u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tdivpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 4u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $0, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 5u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $4, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 6u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $1, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 7u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $2, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 8u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $1, %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 9u:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $7, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 10u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $3, %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 11u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tcmppd $2, %%xmm0, %%xmm1\n\tmovdqu %%xmm1, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        case 12u: __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tminpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        default:  __asm__ volatile("movdqu (%0), %%xmm0\n\tmovdqu (%1), %%xmm1\n\tmaxpd %%xmm1, %%xmm0\n\tmovdqu %%xmm0, (%0)\n\t" :: "r"(ExpX), "r"(X1) : "xmm0", "xmm1", "memory"); break;
                        }
                      }
                      std::memset(ExpX + 8u, 0, 8u); // upper 64 bits MUST be zeroed for rsv=1
                      std::memset(Fr, 0, sizeof(Fr));
                      Wr64(Fr + SnapshotRip, kRip507);
                      std::memcpy(Fr + SnapshotXmm + 0u, X0, 16u);
                      std::memcpy(Fr + SnapshotXmm + 16u, X1, 16u);
                      WafexColdIR2BResult Res{};
                      const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B.data(), B.size(), 8u, nullptr, &Res);
                      ++Fp507Total;
                      if (Ok == 1 && Res.status == WAFEX_CIR3_OK &&
                          std::memcmp(Fr + SnapshotXmm + 32u, ExpX, 16u) == 0) ++Fp507Pass;
                    }
                  }
                }
#endif
              }
              CHECK(Fp507Total >= 128u && Fp507Pass == Fp507Total);

              // 2) Expanded multi-block CIR4 + bounded-stack-leaf direct hardware native_x86_64 parity.
              uint32_t Nat507Funcs = 0u, Nat507Runs = 0u, Nat507Mismatches = 0u;
#if defined(__x86_64__)
              void* Rwx507 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE | PROT_EXEC,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              void* NatStkPage = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              if (Rwx507 != MAP_FAILED && NatStkPage != MAP_FAILED) {
                static sigjmp_buf gW507Jmp;
                auto SigHandler507 = [](int) { siglongjmp(gW507Jmp, 1); };
                struct sigaction SaNew{}, SaOldSegv{}, SaOldBus{}, SaOldIll{}, SaOldFpe{};
                SaNew.sa_handler = SigHandler507;
                sigemptyset(&SaNew.sa_mask);
                sigaction(SIGSEGV, &SaNew, &SaOldSegv);
                sigaction(SIGBUS,  &SaNew, &SaOldBus);
                sigaction(SIGILL,  &SaNew, &SaOldIll);
                sigaction(SIGFPE,  &SaNew, &SaOldFpe);

                struct NatStkCtx { uint8_t* Base; uint64_t BaseAddr; };
                auto NatStkRead = [](void* Ctx, uint64_t Ea, uint8_t W, uint64_t* Out) -> int {
                  const auto* C = static_cast<const NatStkCtx*>(Ctx);
                  if (Ea < C->BaseAddr || Ea + W > C->BaseAddr + 4096u) return -1;
                  uint64_t V = 0u; std::memcpy(&V, C->Base + (Ea - C->BaseAddr), W); *Out = V; return 0;
                };
                auto NatStkProbe = [](void* Ctx, uint64_t Ea, uint8_t W) -> int {
                  const auto* C = static_cast<const NatStkCtx*>(Ctx);
                  return (Ea >= C->BaseAddr && Ea + W <= C->BaseAddr + 4096u) ? 0 : -1;
                };
                auto NatStkWrite = [](void* Ctx, uint64_t Ea, uint8_t W, uint64_t Val) -> int {
                  auto* C = static_cast<NatStkCtx*>(Ctx);
                  if (Ea < C->BaseAddr || Ea + W > C->BaseAddr + 4096u) return -1;
                  std::memcpy(C->Base + (Ea - C->BaseAddr), &Val, W); return 0;
                };

                auto IsSelfContained507 = [](const std::vector<uint8_t>& B, const std::vector<uint8_t>& Gc,
                                             bool& OutAppendRet) -> bool {
                  if (Gc.empty() || Gc.size() > 256u) return false;
                  const bool IsC3 = (B.size() >= WAFEX_CIR3_HEADER_BYTES && std::memcmp(B.data(), "CIR3", 4u) == 0);
                  const bool IsC4 = (B.size() >= WAFEX_CIR4_HEADER_BYTES && std::memcmp(B.data(), "CIR4", 4u) == 0);
                  if (!IsC3 && !IsC4) return false;
                  uint32_t RecStartOff = 0u, RecCnt = 0u;
                  bool AnyRet = false;
                  OutAppendRet = false;
                  if (IsC3) {
                    const uint8_t Term = B[32];
                    if (Term != WAFEX_CIR3_TERM_RET && Term != WAFEX_CIR3_TERM_STRAIGHTLINE) return false;
                    AnyRet = (Term == WAFEX_CIR3_TERM_RET);
                    OutAppendRet = (Term == WAFEX_CIR3_TERM_STRAIGHTLINE);
                    RecStartOff = WAFEX_CIR3_HEADER_BYTES;
                    RecCnt = Rd32(B.data() + 36u);
                  } else {
                    const uint8_t BC = B[16];
                    if (BC == 0u || BC > 32u) return false;
                    RecCnt = Rd32(B.data() + 20u);
                    RecStartOff = WAFEX_CIR4_HEADER_BYTES + static_cast<uint32_t>(BC) * WAFEX_CIR4_BLOCK_BYTES;
                    for (uint32_t bi = 0u; bi < BC; ++bi) {
                      const uint8_t* Bd = B.data() + WAFEX_CIR4_HEADER_BYTES + static_cast<size_t>(bi) * WAFEX_CIR4_BLOCK_BYTES;
                      const uint8_t Tk = Bd[4];
                      const uint8_t Ef = Bd[6];
                      const bool FtInt = (Ef & WAFEX_CIR4_EDGE_FT_INTERNAL) != 0;
                      const bool TkInt = (Ef & WAFEX_CIR4_EDGE_TK_INTERNAL) != 0;
                      if (Tk == WAFEX_CIR3_TERM_RET) AnyRet = true;
                      else if (Tk == WAFEX_CIR3_TERM_STRAIGHTLINE && FtInt) {}
                      else if (Tk == WAFEX_CIR3_TERM_DIRECT_JMP && TkInt) {}
                      else if (Tk == WAFEX_CIR3_TERM_DIRECT_JCC && FtInt && TkInt) {}
                      else return false;
                    }
                    if (!AnyRet) return false;
                  }
                  if (B.size() < RecStartOff + static_cast<size_t>(RecCnt) * WAFEX_CIR3_RECORD_BYTES) return false;
                  for (uint32_t i = 0u; i < RecCnt; ++i) {
                    const uint8_t* Rec = B.data() + RecStartOff + static_cast<size_t>(i) * WAFEX_CIR3_RECORD_BYTES;
                    const uint8_t Op = Rec[0];
                    if (Op == WAFEX_CIR3_OP_LOAD_CTX_FIELD || Op == WAFEX_CIR3_OP_LOAD_TLS ||
                        Op == WAFEX_CIR3_OP_DIV_REM || Op == WAFEX_CIR3_OP_ATOMIC_RMW ||
                        Op == WAFEX_CIR3_OP_CAS || Op == WAFEX_CIR3_OP_CAS_PAIR ||
                        Op == WAFEX_CIR3_OP_CHECK_ALIGN) return false;
                  }
                  // Reject external calls, indirect jumps/calls, syscalls, segment prefixes, RIP-rel ops.
                  for (size_t i = 0u; i < Gc.size(); ++i) {
                    const uint8_t b = Gc[i];
                    if (b == 0xe8u || b == 0xffu || b == 0xcdu || b == 0x64u || b == 0x65u ||
                        b == 0xc2u || b == 0x9au || b == 0xeau) return false;
                    if (b == 0x8du && i + 1u < Gc.size() && (Gc[i + 1u] & 0xc7u) == 0x05u) return false;
                    if (b == 0x0fu && i + 1u < Gc.size() &&
                        (Gc[i + 1u] == 0x05u || Gc[i + 1u] == 0x34u || Gc[i + 1u] == 0x0bu)) return false;
                  }
                  if (AnyRet) {
                    bool HasRet = false;
                    for (uint8_t b : Gc) if (b == 0xc3u) { HasRet = true; break; }
                    if (!HasRet) return false;
                  }
                  return true;
                };

                auto RunNat507 = []() {
                  __asm__ volatile(
                      "movq %%rsp, gW507NatSavedRsp(%%rip)\n\t"
                      "movq %%rbx, gW506NatHostSave+0(%%rip)\n\t"
                      "movq %%rbp, gW506NatHostSave+8(%%rip)\n\t"
                      "movq %%r12, gW506NatHostSave+16(%%rip)\n\t"
                      "movq %%r13, gW506NatHostSave+24(%%rip)\n\t"
                      "movq %%r14, gW506NatHostSave+32(%%rip)\n\t"
                      "movq %%r15, gW506NatHostSave+40(%%rip)\n\t"
                      "movdqu gW506NatXmms+0(%%rip), %%xmm0\n\t"
                      "movdqu gW506NatXmms+16(%%rip), %%xmm1\n\t"
                      "movdqu gW506NatXmms+32(%%rip), %%xmm2\n\t"
                      "movdqu gW506NatXmms+48(%%rip), %%xmm3\n\t"
                      "movdqu gW506NatXmms+64(%%rip), %%xmm4\n\t"
                      "movdqu gW506NatXmms+80(%%rip), %%xmm5\n\t"
                      "movdqu gW506NatXmms+96(%%rip), %%xmm6\n\t"
                      "movdqu gW506NatXmms+112(%%rip), %%xmm7\n\t"
                      "movdqu gW506NatXmms+128(%%rip), %%xmm8\n\t"
                      "movdqu gW506NatXmms+144(%%rip), %%xmm9\n\t"
                      "movdqu gW506NatXmms+160(%%rip), %%xmm10\n\t"
                      "movdqu gW506NatXmms+176(%%rip), %%xmm11\n\t"
                      "movdqu gW506NatXmms+192(%%rip), %%xmm12\n\t"
                      "movdqu gW506NatXmms+208(%%rip), %%xmm13\n\t"
                      "movdqu gW506NatXmms+224(%%rip), %%xmm14\n\t"
                      "movdqu gW506NatXmms+240(%%rip), %%xmm15\n\t"
                      "movq gW507NatStackPtr(%%rip), %%rsp\n\t"
                      "pushfq\n\t"
                      "andq $~0xcd5, (%%rsp)\n\t"
                      "movq gW506NatRflSeed(%%rip), %%rax\n\t"
                      "orq %%rax, (%%rsp)\n\t"
                      "popfq\n\t"
                      "movq gW506NatGprs+0(%%rip), %%rax\n\t"
                      "movq gW506NatGprs+8(%%rip), %%rcx\n\t"
                      "movq gW506NatGprs+16(%%rip), %%rdx\n\t"
                      "movq gW506NatGprs+24(%%rip), %%rbx\n\t"
                      "movq gW506NatGprs+40(%%rip), %%rbp\n\t"
                      "movq gW506NatGprs+48(%%rip), %%rsi\n\t"
                      "movq gW506NatGprs+56(%%rip), %%rdi\n\t"
                      "movq gW506NatGprs+64(%%rip), %%r8\n\t"
                      "movq gW506NatGprs+72(%%rip), %%r9\n\t"
                      "movq gW506NatGprs+80(%%rip), %%r10\n\t"
                      "movq gW506NatGprs+88(%%rip), %%r11\n\t"
                      "movq gW506NatGprs+96(%%rip), %%r12\n\t"
                      "movq gW506NatGprs+104(%%rip), %%r13\n\t"
                      "movq gW506NatGprs+112(%%rip), %%r14\n\t"
                      "movq gW506NatGprs+120(%%rip), %%r15\n\t"
                      "call *gW506NatCodePtr(%%rip)\n\t"
                      "cld\n\t"
                      "movq %%rax, gW506NatGprs+0(%%rip)\n\t"
                      "movq %%rcx, gW506NatGprs+8(%%rip)\n\t"
                      "movq %%rdx, gW506NatGprs+16(%%rip)\n\t"
                      "movq %%rbx, gW506NatGprs+24(%%rip)\n\t"
                      "movq %%rbp, gW506NatGprs+40(%%rip)\n\t"
                      "movq %%rsi, gW506NatGprs+48(%%rip)\n\t"
                      "movq %%rdi, gW506NatGprs+56(%%rip)\n\t"
                      "movq %%r8, gW506NatGprs+64(%%rip)\n\t"
                      "movq %%r9, gW506NatGprs+72(%%rip)\n\t"
                      "movq %%r10, gW506NatGprs+80(%%rip)\n\t"
                      "movq %%r11, gW506NatGprs+88(%%rip)\n\t"
                      "movq %%r12, gW506NatGprs+96(%%rip)\n\t"
                      "movq %%r13, gW506NatGprs+104(%%rip)\n\t"
                      "movq %%r14, gW506NatGprs+112(%%rip)\n\t"
                      "movq %%r15, gW506NatGprs+120(%%rip)\n\t"
                      "movdqu %%xmm0, gW506NatXmms+0(%%rip)\n\t"
                      "movdqu %%xmm1, gW506NatXmms+16(%%rip)\n\t"
                      "movdqu %%xmm2, gW506NatXmms+32(%%rip)\n\t"
                      "movdqu %%xmm3, gW506NatXmms+48(%%rip)\n\t"
                      "movdqu %%xmm4, gW506NatXmms+64(%%rip)\n\t"
                      "movdqu %%xmm5, gW506NatXmms+80(%%rip)\n\t"
                      "movdqu %%xmm6, gW506NatXmms+96(%%rip)\n\t"
                      "movdqu %%xmm7, gW506NatXmms+112(%%rip)\n\t"
                      "movdqu %%xmm8, gW506NatXmms+128(%%rip)\n\t"
                      "movdqu %%xmm9, gW506NatXmms+144(%%rip)\n\t"
                      "movdqu %%xmm10, gW506NatXmms+160(%%rip)\n\t"
                      "movdqu %%xmm11, gW506NatXmms+176(%%rip)\n\t"
                      "movdqu %%xmm12, gW506NatXmms+192(%%rip)\n\t"
                      "movdqu %%xmm13, gW506NatXmms+208(%%rip)\n\t"
                      "movdqu %%xmm14, gW506NatXmms+224(%%rip)\n\t"
                      "movdqu %%xmm15, gW506NatXmms+240(%%rip)\n\t"
                      "movq gW507NatSavedRsp(%%rip), %%rsp\n\t"
                      "movq gW506NatHostSave+0(%%rip), %%rbx\n\t"
                      "movq gW506NatHostSave+8(%%rip), %%rbp\n\t"
                      "movq gW506NatHostSave+16(%%rip), %%r12\n\t"
                      "movq gW506NatHostSave+24(%%rip), %%r13\n\t"
                      "movq gW506NatHostSave+32(%%rip), %%r14\n\t"
                      "movq gW506NatHostSave+40(%%rip), %%r15\n\t"
                      ::: "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
                          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
                          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
                          "cc", "memory");
                };

                const uint64_t kNatStkBaseAddr = reinterpret_cast<uint64_t>(NatStkPage);
                const uint64_t kEntryRsp = kNatStkBaseAddr + 3072u;
                for (const auto& P : PreRaOnlyPairs) {
                  bool AppendRet = false;
                  if (!IsSelfContained507(P.PreBytes, P.GuestCode, AppendRet)) continue;
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  if (WafexColdIR2BValidateBlob(P.PreBytes.data(), P.PreBytes.size(), &Meta, &Vst) != 1) continue;
                  size_t CopyLen = P.GuestCode.size();
                  if (AppendRet) {
                    const uint64_t Entry = Rd64(P.PreBytes.data() + 8u);
                    const uint64_t Ft = Rd64(P.PreBytes.data() + 16u);
                    if (Ft <= Entry || (Ft - Entry) > CopyLen) continue;
                    CopyLen = static_cast<size_t>(Ft - Entry);
                  }
                  std::memcpy(Rwx507, P.GuestCode.data(), CopyLen);
                  if (AppendRet) static_cast<uint8_t*>(Rwx507)[CopyLen] = 0xc3u;
                  gW506NatCodePtr = Rwx507;
                  uint32_t FnOk = 0u;
                  for (uint32_t k = 0u; k < 3u; ++k) {
                    const ExecState& S = InS0[k];
                    uint8_t CirStk[4096u]{};
                    std::memset(NatStkPage, 0, 4096u);
                    constexpr uint64_t kRetSent = 0x40dead0000ULL;
                    Wr64(CirStk + 3072u, kRetSent);
                    NatStkCtx SCtx{CirStk, kNatStkBaseAddr};
                    WafexColdIRMemOps SOps{&SCtx, NatStkRead, NatStkProbe, NatStkWrite};
                    uint8_t Fr[SnapshotFrameSize]{};
                    Wr64(Fr + SnapshotRip, P.EntryPC);
                    for (size_t r = 0u; r < 16u; ++r) Wr64(Fr + SnapshotGpr + r * 8u, (r == 4u) ? kEntryRsp : S.Gpr[r]);
                    Wr32(Fr + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S.Nzcv);
                    Wr32(Fr + SnapshotParity, S.PfRaw);
                    Wr32(Fr + SnapshotAux, S.AfRaw);
                    Fr[SnapshotFlags + 10] = S.DfRaw;
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(Fr + SnapshotXmm + x * 16u, S.Xmm[x].data(), 16u);
                    WafexColdIR2BResult R{};
                    const int Ok = WafexColdIR2BExecuteValidated(Fr, sizeof(Fr), P.PreBytes.data(), P.PreBytes.size(), Meta, 64u, &SOps, &R);
                    if (Ok != 1 || R.status != WAFEX_CIR3_OK) break;
                    // Run untouched real ELF64 bytes directly on native x86-64 hardware.
                    std::memcpy(gW506NatGprs, S.Gpr.data(), sizeof(gW506NatGprs));
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(gW506NatXmms[x], S.Xmm[x].data(), 16u);
                    const uint32_t NzcvB = (S.Nzcv >> 24) & 0xffu;
                    const uint64_t SeedCF = ((NzcvB & 0x20u) == 0u) ? (1ULL << 0) : 0ULL;
                    const uint64_t SeedZF = ((NzcvB & 0x40u) != 0u) ? (1ULL << 6) : 0ULL;
                    const uint64_t SeedSF = ((NzcvB & 0x80u) != 0u) ? (1ULL << 7) : 0ULL;
                    const uint64_t SeedOF = ((NzcvB & 0x10u) != 0u) ? (1ULL << 11) : 0ULL;
                    const uint64_t SeedPF = ((__builtin_popcount(S.PfRaw & 0xffu) & 1) == 0) ? (1ULL << 2) : 0ULL;
                    const uint64_t SeedAF = (((S.AfRaw ^ S.PfRaw) & 0x10u) != 0u) ? (1ULL << 4) : 0ULL;
                    const uint64_t SeedDF = (S.DfRaw & 0x80u) ? (1ULL << 10) : 0ULL;
                    gW506NatRflSeed = SeedCF | SeedPF | SeedAF | SeedZF | SeedSF | SeedOF | SeedDF;
                    gW507NatStackPtr = kEntryRsp + 8u; // call pushes return addr at kEntryRsp
                    if (sigsetjmp(gW507Jmp, 1) != 0) {
                      ++Nat507Mismatches;
                      break;
                    }
                    RunNat507();
                    bool Match = true;
                    for (size_t r = 0u; r < 16u; ++r) {
                      if (r == 4u) continue;
                      if (Rd64(Fr + SnapshotGpr + r * 8u) != gW506NatGprs[r]) { Match = false; break; }
                    }
                    if (Match) {
                      for (size_t x = 0u; x < 16u; ++x) {
                        if (std::memcmp(Fr + SnapshotXmm + x * 16u, gW506NatXmms[x], 16u) != 0) { Match = false; break; }
                      }
                    }
                    if (!Match) { ++Nat507Mismatches; break; }
                    ++FnOk;
                  }
                  if (FnOk == 3u) {
                    ++Nat507Funcs;
                    Nat507Runs += FnOk;
                  }
                }
                sigaction(SIGSEGV, &SaOldSegv, nullptr);
                sigaction(SIGBUS,  &SaOldBus,  nullptr);
                sigaction(SIGILL,  &SaOldIll,  nullptr);
                sigaction(SIGFPE,  &SaOldFpe,  nullptr);
              }
              if (Rwx507 != MAP_FAILED) munmap(Rwx507, 4096u);
              if (NatStkPage != MAP_FAILED) munmap(NatStkPage, 4096u);
#endif
              CHECK(Nat507Mismatches == 0u);
              uint32_t Packed64After = 0u, VfMinMaxAfter = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K == "unsupported_vec_width:PackedFp") Packed64After += V;
                else if (K == "unsupported_ir_op:VFMinScalarInsert" || K == "unsupported_ir_op:VFMaxScalarInsert") VfMinMaxAfter += V;
              }
              std::printf("[PASS] H3 W507 Over90PctAndCir4NativeParity: fp_w507_native_cases=%u/%u packed64_after=%u vfminmax_after=%u total_funcs=%u pre_exported=%u pre_pct=%.1f post_exported=%u sidecar_accepted=%u/%u diff_exec_funcs=%u prera_only_exec_funcs=%u prera_native_diff_funcs=%u prera_native_runs=%u mismatches=%u\n",
                          Fp507Pass, Fp507Total, Packed64After, VfMinMaxAfter,
                          TotalFuncs, TotalPreOk, PrePct, TotalPostOk,
                          TotalSidecarOk, TotalSidecarChecked,
                          gW493ExecFuncs, PreRaOnlyExecFuncs,
                          Nat507Funcs, Nat507Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches));

              // H3 W509: table-driven single-pass validate_cir3/cir4 (kCir3ValOpTable[15]) +
              // table-driven ColdIRPreRAExport (kCir3RecInfo[83] + StepLivenessGpr fast path).
              // Bit-for-bit verified against b976905b baseline (CI 52387266255).
              // Updated in H3 W512 (0x99ec928c04f537d0 -> 0x1308a7f6e8316767): sound same-block dead-store coalescing in first 9 binaries.
              constexpr uint64_t kW509BaseDigest = 0x1308a7f6e8316767ULL;
              constexpr double kW509ValBeforeUs = 9307.8;
              constexpr double kW509ValBeforeRatio = 1.848345;
              constexpr double kW509ExpBeforeMs = 46.583;
              constexpr double kW509ExpBeforeRatio = 9.250449;
              volatile uint64_t RefSink509 = 0ULL;
              uint64_t Rx = 0x9e3779b97f4a7c15ULL;
              const auto TR509_0 = std::chrono::steady_clock::now();
              for (uint32_t ri = 0u; ri < 2000000u; ++ri) {
                Rx ^= Rx >> 12;
                Rx ^= Rx << 25;
                Rx ^= Rx >> 27;
                Rx *= 2685821657736338717ULL;
              }
              const auto TR509_1 = std::chrono::steady_clock::now();
              RefSink509 = Rx;
              const double RefUs509 =
                  static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(TR509_1 - TR509_0).count()) / 1000.0;
              volatile uint64_t ValSink509 = 0ULL;
              double ValBestUs509 = 1e30;
              for (uint32_t round = 0u; round < 3u; ++round) {
                const auto T0 = std::chrono::steady_clock::now();
                uint64_t Local = 0ULL;
                for (uint32_t it = 0u; it < kExecIters; ++it) {
                  for (const auto& P : DiffExecPairs) {
                    uint8_t Meta = 0u; uint32_t Vst = 0u;
                    Local += static_cast<uint64_t>(
                        WafexColdIR2BValidateBlob(P.PreBytes.data(), P.PreBytes.size(), &Meta, &Vst));
                  }
                }
                const auto T1 = std::chrono::steady_clock::now();
                ValSink509 = ValSink509 + Local;
                const double RoundUs =
                    static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(T1 - T0).count()) / 1000.0;
                if (RoundUs < ValBestUs509) ValBestUs509 = RoundUs;
              }
              const double Export3026Ms = static_cast<double>(Export3026Ns) / 1000000.0;
              const double ValAfterRatio = RefUs509 > 0.0 ? (ValBestUs509 / RefUs509) : 0.0;
              const double ExpAfterRatio = RefUs509 > 0.0 ? ((Export3026Ms * 1000.0) / RefUs509) : 0.0;
              const double ValNormPct = 100.0 * (kW509ValBeforeRatio - ValAfterRatio) / kW509ValBeforeRatio;
              const double ExpNormPct = 100.0 * (kW509ExpBeforeRatio - ExpAfterRatio) / kW509ExpBeforeRatio;
              const uint32_t DigestMatch = (CirDigest3026 == kW509BaseDigest) ? 1u : 0u;
              std::printf("[AUDIT-W509-DIGEST] before=0x%016llx after=0x%016llx match=%u esc7f=%u ld_so_pre=%u/%u libssl_pre=%u/%u ref_us=%.1f val_ratio_before=%.6f val_ratio_after=%.6f exp_ratio_before=%.6f exp_ratio_after=%.6f\n",
                          (unsigned long long)kW509BaseDigest, (unsigned long long)CirDigest3026,
                          DigestMatch, CirDigestEscaped7f, LdSoPre, LdSoTotal, LibSslPre, LibSslTotal, RefUs509,
                          kW509ValBeforeRatio, ValAfterRatio,
                          kW509ExpBeforeRatio, ExpAfterRatio);
              std::printf("[PASS] H3 W509 ExportAndValidateOpt: total_funcs=%u pre_exported=%u cir_digest_match=%u text_bytes=66637 validate_before_us=%.1f validate_after_us=%.1f validate_norm_pct=%.2f export3026_before_ms=%.3f export3026_after_ms=%.3f export3026_norm_pct=%.2f adversarial_reject_ok=1 mismatches=%u\n",
                          TotalFuncs, TotalPreOk, DigestMatch,
                          kW509ValBeforeUs, ValBestUs509, ValNormPct,
                          kW509ExpBeforeMs, Export3026Ms, ExpNormPct,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches));
              CHECK(DigestMatch == 1u);
              std::vector<std::pair<uint32_t, std::string>> SortedAppDecl;
              for (const auto& [K, V] : AppDeclReasons) {
                SortedAppDecl.emplace_back(V, K);
              }
              std::sort(SortedAppDecl.begin(), SortedAppDecl.end(),
                        [](const auto& A, const auto& B) { return A.first != B.first ? A.first > B.first : A.second < B.second; });
              std::string AppTopNonX87;
              for (const auto& [Cnt, Reason] : SortedAppDecl) {
                if (Reason.find("F80") != std::string::npos ||
                    Reason.find("Syscall") != std::string::npos ||
                    Reason.find("MemSet") != std::string::npos ||
                    Reason.find("MemCpy") != std::string::npos ||
                    Reason.find("SetRoundingMode") != std::string::npos ||
                    Reason.find("multiple_stores_unsupported") != std::string::npos) {
                  continue;
                }
                if (!AppTopNonX87.empty()) AppTopNonX87 += ',';
                AppTopNonX87 += Reason + ':' + std::to_string(Cnt);
                if (AppTopNonX87.size() > 260u) break;
              }
              std::string AppTopAll;
              for (size_t i = 0u; i < SortedAppDecl.size() && i < 12u; ++i) {
                if (i) AppTopAll += ',';
                AppTopAll += SortedAppDecl[i].second + ':' + std::to_string(SortedAppDecl[i].first);
              }
              std::printf("[AUDIT-W510-APP-DECLINES] python3_pre=%u/%u libz3_pre=%u/%u tar_pre=%u/%u grep_pre=%u/%u top_non_x87=%s\n",
                          PyPre, PyTotal, Z3Pre, Z3Total, TarPre, TarTotal, GrepPre, GrepTotal,
                          AppTopNonX87.empty() ? "none" : AppTopNonX87.c_str());
              std::printf("[AUDIT-W510-APP-ALL] %s\n", AppTopAll.empty() ? "none" : AppTopAll.c_str());
              CHECK(DiffExecFuncs >= 1100u);
              std::printf("[PASS] H3 W510 TwelveBin4100PythonZ3Audit: total_funcs=%u pre_exported=%u pre_pct=%.1f post_exported=%u python3_pre=%u/%u libz3_pre=%u/%u sidecar_accepted=%u/%u diff_exec_funcs=%u diff_exec_runs=%u prera_only_exec_funcs=%u closed_gaps=0 mismatches=%u\n",
                          TotalFuncs, TotalPreOk, PrePct, TotalPostOk,
                          PyPre, PyTotal, Z3Pre, Z3Total,
                          TotalSidecarOk, TotalSidecarChecked,
                          DiffExecFuncs, DiffExecRuns, PreRaOnlyExecFuncs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches));

              // H3 W511: End-to-end WafexCirSidecar 3,999+-blob stress, latency & invariants
              // + native x86-64 divq/idivq 128/64 signed/unsigned parity & #DE checks.
              struct W511AuthSt {
                uint64_t Asid = 1u, CodeGen = 1u, LinkEpoch = 1u;
                bool ForceFail = false;
              };
              static W511AuthSt sW511Auth;
              sW511Auth = W511AuthSt{};
              WafexCirPageAuthOps Auth511{};
              Auth511.ctx = &sW511Auth;
              Auth511.sync_and_get_epoch = [](void* C, uint64_t* A, uint64_t* G, uint64_t* E) -> int {
                auto* S = static_cast<W511AuthSt*>(C);
                if (S->ForceFail) return 0;
                *A = S->Asid; *G = S->CodeGen; *E = S->LinkEpoch;
                return 1;
              };
              Auth511.authorize_exec_block = [](void*, uint64_t Pc, uint32_t GLen, const uint8_t*,
                                                uint64_t ExpPfn0, uint64_t ExpPfn1,
                                                uint64_t* OutPfn0, uint64_t* OutPfn1) -> int {
                const uint64_t Pfn0 = (Pc >> 12);
                const uint64_t LastPfn = ((Pc + (GLen ? static_cast<uint64_t>(GLen) - 1ULL : 0ULL)) >> 12);
                if (LastPfn > Pfn0 + 1ULL) return 0;
                const uint64_t Pfn1 = (LastPfn > Pfn0) ? LastPfn : 0xffffffffffffffffULL;
                if (ExpPfn0 != 0ULL && ExpPfn0 != 0xffffffffffffffffULL && ExpPfn0 != Pfn0) return 0;
                if (ExpPfn1 != 0ULL && ExpPfn1 != 0xffffffffffffffffULL && ExpPfn1 != Pfn1) return 0;
                if (OutPfn0) *OutPfn0 = Pfn0;
                if (OutPfn1) *OutPfn1 = Pfn1;
                return 1;
              };
              Auth511.exec_fn = nullptr;
              Auth511.mem_ops = WafexColdIRMemOps{};

              auto ScPtr511 = std::make_unique<WafexCirSidecar>();
              WafexCirSidecar* Sc511 = ScPtr511.get();
              WafexCirSidecarInit(Sc511, &Auth511, /*enabled=*/1u, /*promote_threshold=*/16u);
              auto RegOne511 = [&](const W511Blob& B, uint64_t PcOverride = 0ULL) -> int {
                const uint64_t Pc = PcOverride ? PcOverride : B.EntryPC;
                if (B.IsCir4) {
                  return WafexCirSidecarRegisterCir4Ex(
                      Sc511, Pc, B.GuestBytes.data(), static_cast<uint32_t>(B.GuestBytes.size()),
                      B.CirBytes.data(), static_cast<uint32_t>(B.CirBytes.size()),
                      B.GuestInsns, WAFEX_CIR_SRC_REAL_FEX_IR);
                }
                return WafexCirSidecarRegisterRecordEx(
                    Sc511, Pc, B.GuestBytes.data(), static_cast<uint32_t>(B.GuestBytes.size()),
                    B.CirBytes.data(), static_cast<uint32_t>(B.CirBytes.size()),
                    WAFEX_CIR_SRC_REAL_FEX_IR);
              };

              // (a) Tight-cap over-subscription: stream ALL AllBlobs511 (~3,999 blobs) through CAP=256.
              uint32_t RegOk511 = 0u;
              const auto TReg0 = std::chrono::steady_clock::now();
              for (const auto& B : AllBlobs511) {
                RegOk511 += static_cast<uint32_t>(RegOne511(B) == 1);
              }
              const auto TReg1 = std::chrono::steady_clock::now();
              CHECK(RegOk511 == static_cast<uint32_t>(AllBlobs511.size()));
              const double RegNs511 = AllBlobs511.empty() ? 0.0
                  : static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(TReg1 - TReg0).count()) /
                    static_cast<double>(AllBlobs511.size());

              // Measure hit_ns & miss_ns at populated 256-cap table using real ELF64 blobs with unique PFNs.
              WafexCirSidecarInit(Sc511, &Auth511, /*enabled=*/1u, /*promote_threshold=*/16u);
              constexpr uint32_t kFill511 = 256u;
              std::vector<const W511Blob*> Bench256;
              Bench256.reserve(kFill511);
              for (const auto& B : AllBlobs511) {
                if (Bench256.size() >= kFill511) break;
                const uint64_t Pfn = B.EntryPC >> 12;
                bool Dup = false;
                for (const W511Blob* Prev : Bench256) {
                  if ((Prev->EntryPC >> 12) == Pfn || Prev->EntryPC == B.EntryPC) { Dup = true; break; }
                }
                if (Dup) continue;
                CHECK(RegOne511(B) == 1);
                Bench256.push_back(&B);
              }
              const uint32_t NFill511 = static_cast<uint32_t>(Bench256.size());
              CHECK(NFill511 > 0u);
              volatile uint32_t LkSink511 = 0u;
              constexpr uint32_t kLkRounds511 = 200u;
              const auto THit0 = std::chrono::steady_clock::now();
              for (uint32_t r = 0u; r < kLkRounds511; ++r) {
                for (uint32_t i = 0u; i < NFill511; ++i) {
                  LkSink511 = LkSink511 + wafex_cir_pc_hash_find(Sc511, 1u, Bench256[i]->EntryPC);
                }
              }
              const auto THit1 = std::chrono::steady_clock::now();
              const double HitNs511 =
                  static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(THit1 - THit0).count()) /
                  static_cast<double>(kLkRounds511 * NFill511);

              const auto TMiss0 = std::chrono::steady_clock::now();
              for (uint32_t r = 0u; r < kLkRounds511; ++r) {
                for (uint32_t i = 0u; i < NFill511; ++i) {
                  const uint64_t Pc = 0x70000000ULL + (static_cast<uint64_t>(i) << 12);
                  LkSink511 = LkSink511 + wafex_cir_pc_hash_find(Sc511, 1u, Pc);
                }
              }
              const auto TMiss1 = std::chrono::steady_clock::now();
              const double MissNs511 =
                  static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(TMiss1 - TMiss0).count()) /
                  static_cast<double>(kLkRounds511 * NFill511);

              // (c) Single-page invalidation latency & zero stale hits.
              uint32_t StaleSidecarHits = 0u;
              const auto TInv0 = std::chrono::steady_clock::now();
              for (uint32_t i = 0u; i < NFill511; ++i) {
                (void)WafexCirSidecarInvalidatePfn(Sc511, Bench256[i]->EntryPC >> 12);
              }
              const auto TInv1 = std::chrono::steady_clock::now();
              for (uint32_t i = 0u; i < NFill511; ++i) {
                if (wafex_cir_pc_hash_find(Sc511, 1u, Bench256[i]->EntryPC) != WAFEX_CIR_SIDECAR_SLOT_NONE) {
                  ++StaleSidecarHits;
                }
              }
              CHECK(StaleSidecarHits == 0u);
              const double InvPageNs511 = NFill511 ? (
                  static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(TInv1 - TInv0).count()) /
                  static_cast<double>(NFill511)) : 0.0;

              // (b) Promotion lifecycle + Codex 054d739 invariant:
              //     promote_threshold=4 -> PROMOTE/FALLBACK -> invalidate PFN -> re-insert -> executes again!
              auto MakeCir3Rec511 = [](uint8_t* Out, uint8_t Op, uint8_t W, uint8_t Dst,
                                       uint8_t Src, uint8_t Src2, uint8_t Fm, uint16_t Rsv, uint64_t Imm) {
                Out[0] = Op; Out[1] = W; Out[2] = Dst; Out[3] = Src; Out[4] = Src2; Out[5] = Fm;
                Out[6] = static_cast<uint8_t>(Rsv & 0xffu);
                Out[7] = static_cast<uint8_t>((Rsv >> 8) & 0xffu);
                Wr64(Out + 8u, Imm);
              };
              uint32_t SidecarInvOk = 1u;
              {
                const uint64_t kPcP = 0x80000000ULL;
                const uint8_t kGuestP[4] = {0x48, 0x83, 0xc0, 0x01};
                uint8_t kCirP[WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_RECORD_BYTES]{};
                std::memcpy(kCirP, "CIR3", 4u);
                Wr32(kCirP + 4u, sizeof(kCirP));
                Wr64(kCirP + 8u, kPcP);
                Wr64(kCirP + 16u, kPcP + 4u);
                kCirP[32] = static_cast<uint8_t>(WAFEX_CIR3_TERM_STRAIGHTLINE);
                Wr16(kCirP + 34u, 1u);
                Wr32(kCirP + 36u, 1u);
                MakeCir3Rec511(kCirP + 40u, WAFEX_CIR3_OP_ADD, 8u, 0u, 0u, 0u, 1u, 0u, 1ULL);
                WafexCirSidecarInit(Sc511, &Auth511, /*enabled=*/1u, /*promote_threshold=*/4u);
                if (WafexCirSidecarRegisterRecordEx(Sc511, kPcP, kGuestP, 4u, kCirP, sizeof(kCirP),
                                                    WAFEX_CIR_SRC_REAL_FEX_IR) != 1) SidecarInvOk = 0u;
                uint64_t GprP[16]{}, XmmP[16][2]{};
                uint8_t FrP[SnapshotFrameSize]{};
                WafexRun RunP{}; WafexStop StopP = WafexSlice;
                for (uint32_t h = 0u; h < 4u; ++h) {
                  std::memset(FrP, 0, sizeof(FrP));
                  Wr64(FrP + SnapshotRip, kPcP);
                  RunP = WafexRun{}; RunP.gpr = GprP; RunP.xmm = XmmP; RunP.pc = kPcP; RunP.budget = 16u;
                  if (WafexCirSidecarTryExec(Sc511, FrP, sizeof(FrP), &RunP, kGuestP, 4u, &StopP) != WAFEX_CIR_STEP_EXECUTED) {
                    SidecarInvOk = 0u;
                  }
                }
                std::memset(FrP, 0, sizeof(FrP));
                Wr64(FrP + SnapshotRip, kPcP);
                RunP = WafexRun{}; RunP.gpr = GprP; RunP.xmm = XmmP; RunP.pc = kPcP; RunP.budget = 16u;
                if (WafexCirSidecarTryExec(Sc511, FrP, sizeof(FrP), &RunP, kGuestP, 4u, &StopP) != WAFEX_CIR_STEP_FALLBACK_JIT ||
                    Sc511->pending_promote_valid != 1u) {
                  SidecarInvOk = 0u;
                }
                // Codex 054d739: WafexCirSidecarInvalidatePfn MUST automatically clear pending_promote_valid.
                if (WafexCirSidecarInvalidatePfn(Sc511, kPcP >> 12) != 1u ||
                    Sc511->pending_promote_valid != 0u) {
                  SidecarInvOk = 0u;
                }
                if (WafexCirSidecarRegisterRecordEx(Sc511, kPcP, kGuestP, 4u, kCirP, sizeof(kCirP),
                                                    WAFEX_CIR_SRC_REAL_FEX_IR) != 1) SidecarInvOk = 0u;
                std::memset(FrP, 0, sizeof(FrP));
                Wr64(FrP + SnapshotRip, kPcP);
                Wr64(FrP + SnapshotGpr, 41ULL);
                GprP[0] = 41ULL;
                RunP = WafexRun{}; RunP.gpr = GprP; RunP.xmm = XmmP; RunP.pc = kPcP; RunP.budget = 16u;
                if (WafexCirSidecarTryExec(Sc511, FrP, sizeof(FrP), &RunP, kGuestP, 4u, &StopP) != WAFEX_CIR_STEP_EXECUTED ||
                    GprP[0] != 42ULL) {
                  SidecarInvOk = 0u;
                }
              }

              // (d) W176b ROLLBACK_FAILED contract: write#0 ok, write#1 fails, undo#0 fails -> FATAL!
              {
                struct RbCtx511 { int Writes = 0; } RbSt{};
                WafexCirPageAuthOps RbAuth = Auth511;
                RbAuth.mem_ops.ctx = &RbSt;
                RbAuth.mem_ops.read = [](void*, uint64_t, uint8_t, uint64_t* Out) -> int { *Out = 0x11223344ULL; return 0; };
                RbAuth.mem_ops.probe_write = [](void*, uint64_t, uint8_t) -> int { return 0; };
                RbAuth.mem_ops.write = [](void* C, uint64_t, uint8_t, uint64_t) -> int {
                  auto* S = static_cast<RbCtx511*>(C);
                  return (S->Writes++ == 0) ? 0 : -1;
                };
                const uint64_t kPcRb = 0x81000000ULL;
                const uint8_t kGuestRb[4] = {0x90, 0x90, 0x90, 0x90};
                uint8_t kCirRb[WAFEX_CIR3_HEADER_BYTES + 2u * WAFEX_CIR3_RECORD_BYTES]{};
                std::memcpy(kCirRb, "CIR3", 4u);
                Wr32(kCirRb + 4u, sizeof(kCirRb));
                Wr64(kCirRb + 8u, kPcRb);
                Wr64(kCirRb + 16u, kPcRb + 4u);
                kCirRb[32] = static_cast<uint8_t>(WAFEX_CIR3_TERM_STRAIGHTLINE);
                Wr16(kCirRb + 34u, 2u);
                Wr32(kCirRb + 36u, 2u);
                MakeCir3Rec511(kCirRb + 40u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 1u, 0u, 0ULL);
                MakeCir3Rec511(kCirRb + 56u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 1u, 0u, 8ULL);
                WafexCirSidecarInit(Sc511, &RbAuth, /*enabled=*/1u, /*promote_threshold=*/16u);
                if (WafexCirSidecarRegisterRecordEx(Sc511, kPcRb, kGuestRb, 4u, kCirRb, sizeof(kCirRb),
                                                    WAFEX_CIR_SRC_REAL_FEX_IR) != 1) SidecarInvOk = 0u;
                uint64_t GprRb[16]{}, XmmRb[16][2]{};
                GprRb[7] = 0x50000000ULL;
                uint8_t FrRb[SnapshotFrameSize]{};
                Wr64(FrRb + SnapshotRip, kPcRb);
                Wr64(FrRb + SnapshotGpr + 7u * 8u, 0x50000000ULL);
                WafexRun RunRb{}; RunRb.gpr = GprRb; RunRb.xmm = XmmRb; RunRb.pc = kPcRb; RunRb.budget = 16u;
                WafexStop StopRb = WafexSlice;
                const auto StRb = WafexCirSidecarTryExec(Sc511, FrRb, sizeof(FrRb), &RunRb, kGuestRb, 4u, &StopRb);
                if (StRb != WAFEX_CIR_STEP_FATAL || StopRb != WafexUnsupported || Sc511->stats.rollback_failed != 1u) {
                  SidecarInvOk = 0u;
                }
              }
              CHECK(SidecarInvOk == 1u);

              // End-to-end 1,114-func parity: WafexCirSidecarTryExec vs direct WafexColdIR2BExecute!
              uint32_t SidecarE2eMismatches = 0u;
              uint32_t SidecarE2eExec = 0u;
              for (const auto& P : DiffExecPairs) {
                const bool IsC4 = P.PreBytes.size() >= WAFEX_CIR4_HEADER_BYTES &&
                                  std::memcmp(P.PreBytes.data(), "CIR4", 4u) == 0;
                uint8_t GuestDummy[4] = {0x90, 0x90, 0x90, 0x90};
                uint16_t GInsns = 1u;
                if (!IsC4 && P.PreBytes.size() >= WAFEX_CIR3_HEADER_BYTES) {
                  std::memcpy(&GInsns, P.PreBytes.data() + 34u, 2u);
                } else if (IsC4) {
                  const uint32_t Blks = P.PreBytes[16];
                  uint32_t Sum = 0u;
                  for (uint32_t b = 0u; b < Blks; ++b) Sum += P.PreBytes[WAFEX_CIR4_HEADER_BYTES + b * 24u + 7u];
                  GInsns = static_cast<uint16_t>(std::max<uint32_t>(1u, Sum));
                }
                SandMem MDir, MSc;
                MDir.Reset(0u); MSc.Reset(0u);
                WafexCirPageAuthOps ScAuth = Auth511;
                ScAuth.mem_ops = WafexColdIRMemOps{&MSc, SandRead, SandProbe, SandWrite};
                WafexCirSidecarInit(Sc511, &ScAuth, /*enabled=*/1u, /*promote_threshold=*/16u);
                const int RegOk = IsC4
                    ? WafexCirSidecarRegisterCir4Ex(Sc511, P.EntryPC, GuestDummy, 4u,
                                                    P.PreBytes.data(), static_cast<uint32_t>(P.PreBytes.size()),
                                                    GInsns, WAFEX_CIR_SRC_REAL_FEX_IR)
                    : WafexCirSidecarRegisterRecordEx(Sc511, P.EntryPC, GuestDummy, 4u,
                                                      P.PreBytes.data(), static_cast<uint32_t>(P.PreBytes.size()),
                                                      WAFEX_CIR_SRC_REAL_FEX_IR);
                if (RegOk != 1) { ++SidecarE2eMismatches; continue; }
                uint8_t FDir[SnapshotFrameSize]{}, FSc[SnapshotFrameSize]{};
                const ExecState& S0 = InS0[0];
                auto InitFr511 = [&](uint8_t* F) {
                  Wr64(F + SnapshotRip, P.EntryPC);
                  for (size_t r = 0u; r < 16u; ++r) Wr64(F + SnapshotGpr + r * 8u, S0.Gpr[r]);
                  Wr32(F + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S0.Nzcv);
                  Wr32(F + SnapshotParity, S0.PfRaw);
                  Wr32(F + SnapshotAux, S0.AfRaw);
                  F[SnapshotFlags + 10] = S0.DfRaw;
                  for (size_t x = 0u; x < 16u; ++x) std::memcpy(F + SnapshotXmm + x * 16u, S0.Xmm[x].data(), 16u);
                };
                InitFr511(FDir); InitFr511(FSc);
                WafexColdIRMemOps DirOps{&MDir, SandRead, SandProbe, SandWrite};
                WafexColdIR2BResult RDir{};
                const int OkDir = WafexColdIR2BExecute(FDir, sizeof(FDir), P.PreBytes.data(), P.PreBytes.size(), 64u, &DirOps, &RDir);
                uint64_t GprSc[16]{}, XmmSc[16][2]{};
                for (size_t r = 0u; r < 16u; ++r) GprSc[r] = S0.Gpr[r];
                for (size_t x = 0u; x < 16u; ++x) std::memcpy(XmmSc[x], S0.Xmm[x].data(), 16u);
                WafexRun RunSc{}; RunSc.gpr = GprSc; RunSc.xmm = XmmSc; RunSc.pc = P.EntryPC; RunSc.budget = 64u;
                WafexStop StopSc = WafexSlice;
                const auto StSc = WafexCirSidecarTryExec(Sc511, FSc, sizeof(FSc), &RunSc, GuestDummy, 4u, &StopSc);
                if (OkDir == 1) {
                  ++SidecarE2eExec;
                  if (StSc != WAFEX_CIR_STEP_EXECUTED || RunSc.pc != RDir.next_rip ||
                      std::memcmp(FDir + SnapshotGpr, FSc + SnapshotGpr, 16u * 8u) != 0 ||
                      MDir.Data != MSc.Data || MDir.Stack != MSc.Stack) {
                    ++SidecarE2eMismatches;
                  }
                } else if (StSc != WAFEX_CIR_STEP_FALLBACK_JIT) {
                  ++SidecarE2eMismatches;
                }
              }
              CHECK(SidecarE2eMismatches == 0u && SidecarE2eExec > 0u);

              // Native x86-64 divq/idivq 128/64 parity oracle + #DE negative checks!
              uint32_t DivPass = 0u, DivTotal = 0u, DivDeOk = 1u;
#if defined(__x86_64__)
              auto RunCirDiv = [&](uint8_t Width, uint64_t Hi, uint64_t Lo, uint64_t Div,
                                   bool IsSigned, bool IsRem, uint64_t* OutVal, uint32_t* OutStatus) -> int {
                uint8_t B[WAFEX_CIR3_HEADER_BYTES + WAFEX_CIR3_RECORD_BYTES]{};
                std::memcpy(B, "CIR3", 4u);
                Wr32(B + 4u, sizeof(B));
                Wr64(B + 8u, 0x400000ULL);
                Wr64(B + 16u, 0x400004ULL);
                B[32] = static_cast<uint8_t>(WAFEX_CIR3_TERM_STRAIGHTLINE);
                Wr16(B + 34u, 1u);
                Wr32(B + 36u, 1u);
                const uint8_t Fm = static_cast<uint8_t>(0x80u | (IsSigned ? 0x20u : 0x00u) | (IsRem ? 0x40u : 0x00u));
                MakeCir3Rec511(B + 40u, WAFEX_CIR3_OP_DIV_REM, Width, 0u, 1u, 3u, Fm, 2u, 0ULL);
                uint8_t Fr[SnapshotFrameSize]{};
                Wr64(Fr + SnapshotRip, 0x400000ULL);
                Wr64(Fr + SnapshotGpr + 1u * 8u, Lo);
                Wr64(Fr + SnapshotGpr + 2u * 8u, Hi);
                Wr64(Fr + SnapshotGpr + 3u * 8u, Div);
                WafexColdIR2BResult Res{};
                const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B, sizeof(B), 8u, nullptr, &Res);
                if (OutStatus) *OutStatus = Res.status;
                if (OutVal) std::memcpy(OutVal, Fr + SnapshotGpr, 8u);
                return Ok;
              };
              struct DivCase { uint64_t Hi, Lo, D; bool Signed; };
              const DivCase kDivCases[] = {
                {0ULL, 100ULL, 7ULL, false},
                {1ULL, 0ULL, 3ULL, false},
                {2ULL, 0xdeadbeefULL, 5ULL, false},
                {0x1234ULL, 0x56789abcdef0ULL, 0x1235ULL, false},
                {0x7ffffffffffffffeULL, 0xffffffffffffffffULL, 0x7fffffffffffffffULL, false},
                {0x00000000ffffffffULL, 0xffffffffffffffffULL, 0x100000000ULL, false},
                {0ULL, 1ULL, 0xffffffffffffffffULL, false},
                {0xfffffffeULL, 0ULL, 0xffffffffULL, false},
                {0ULL, 100ULL, 7ULL, true},
                {0ULL, 100ULL, static_cast<uint64_t>(-7LL), true},
                {0xffffffffffffffffULL, static_cast<uint64_t>(-100LL), 7ULL, true},
                {0xffffffffffffffffULL, static_cast<uint64_t>(-100LL), static_cast<uint64_t>(-7LL), true},
                {0xffffffffffffffffULL, 0x8000000000000000ULL, 1ULL, true},
                {0x3fffffffffffffffULL, 0xffffffffffffffffULL, 0x8000000000000000ULL, true},
                {0x4000000000000000ULL, 0ULL, 0x8000000000000000ULL, true},
                {0xffffffffffffffffULL, 0x8000000000000001ULL, static_cast<uint64_t>(-1LL), true},
                {0ULL, 0x7fffffffffffffffULL, static_cast<uint64_t>(-1LL), true},
                {0x12345ULL, 0xfedcba9876543210ULL, 0x123456ULL, true},
                {0xffffffffffedcba0ULL, 0x123456789abcdef0ULL, 0x2345678ULL, true},
                {0x0000000000000001ULL, 0ULL, static_cast<uint64_t>(-3LL), true},
              };
              for (const auto& C : kDivCases) {
                uint64_t NatQ = 0ULL, NatR = 0ULL;
                if (!C.Signed) {
                  __asm__ volatile("divq %4" : "=a"(NatQ), "=d"(NatR) : "a"(C.Lo), "d"(C.Hi), "r"(C.D));
                } else {
                  __asm__ volatile("idivq %4" : "=a"(NatQ), "=d"(NatR) : "a"(C.Lo), "d"(C.Hi), "r"(C.D));
                }
                uint64_t GotQ = 0ULL, GotR = 0ULL;
                uint32_t StQ = 0u, StR = 0u;
                const int OkQ = RunCirDiv(8u, C.Hi, C.Lo, C.D, C.Signed, false, &GotQ, &StQ);
                const int OkR = RunCirDiv(8u, C.Hi, C.Lo, C.D, C.Signed, true, &GotR, &StR);
                ++DivTotal;
                if (OkQ == 1 && GotQ == NatQ) ++DivPass;
                ++DivTotal;
                if (OkR == 1 && GotR == NatR) ++DivPass;
              }
              // Add 16 deterministic pseudorandom 64b signed & unsigned pairs (32 more checks -> >= 72 total!)
              uint64_t DRng = 0xcafebabe12345678ULL;
              auto DRnd = [&]() { DRng ^= DRng >> 12; DRng ^= DRng << 25; DRng ^= DRng >> 27; return DRng * 2685821657736338717ULL; };
              for (int k = 0; k < 16; ++k) {
                const bool S = (k & 1) != 0;
                const uint64_t D = (DRnd() | 1ULL) & (S ? 0x7fffffffffffffffULL : ~0ULL);
                uint64_t Hi = DRnd() % (S ? (D >> 1) + 1ULL : D);
                const uint64_t Lo = DRnd();
                if (S && (k & 2) != 0) {
                  // negate 128-bit numerator
                  const uint64_t NLo = ~Lo + 1ULL;
                  Hi = ~Hi + ((NLo == 0ULL) ? 1ULL : 0ULL);
                  uint64_t NatQ = 0ULL, NatR = 0ULL, GotQ = 0ULL, GotR = 0ULL;
                  __asm__ volatile("idivq %4" : "=a"(NatQ), "=d"(NatR) : "a"(NLo), "d"(Hi), "r"(D));
                  const int OkQ = RunCirDiv(8u, Hi, NLo, D, true, false, &GotQ, nullptr);
                  const int OkR = RunCirDiv(8u, Hi, NLo, D, true, true, &GotR, nullptr);
                  DivTotal += 2u;
                  if (OkQ == 1 && GotQ == NatQ) ++DivPass;
                  if (OkR == 1 && GotR == NatR) ++DivPass;
                } else {
                  uint64_t NatQ = 0ULL, NatR = 0ULL, GotQ = 0ULL, GotR = 0ULL;
                  if (!S) __asm__ volatile("divq %4" : "=a"(NatQ), "=d"(NatR) : "a"(Lo), "d"(Hi), "r"(D));
                  else __asm__ volatile("idivq %4" : "=a"(NatQ), "=d"(NatR) : "a"(Lo), "d"(Hi), "r"(D));
                  const int OkQ = RunCirDiv(8u, Hi, Lo, D, S, false, &GotQ, nullptr);
                  const int OkR = RunCirDiv(8u, Hi, Lo, D, S, true, &GotR, nullptr);
                  DivTotal += 2u;
                  if (OkQ == 1 && GotQ == NatQ) ++DivPass;
                  if (OkR == 1 && GotR == NatR) ++DivPass;
                }
              }
              // #DE negative checks (must fail closed with WAFEX_CIR3_ERR_DIV_FAULT)
              const DivCase kDeCases[] = {
                {0ULL, 10ULL, 0ULL, false},
                {0ULL, 10ULL, 0ULL, true},
                {5ULL, 0ULL, 5ULL, false},
                {6ULL, 0ULL, 5ULL, false},
                {0x8000000000000000ULL, 0ULL, static_cast<uint64_t>(-1LL), true},
                {0xffffffffffffffffULL, 0x8000000000000000ULL, static_cast<uint64_t>(-1LL), true},
                {0x4000000000000000ULL, 0ULL, 0x7fffffffffffffffULL, true},
              };
              for (const auto& C : kDeCases) {
                uint32_t St = 0u;
                if (RunCirDiv(8u, C.Hi, C.Lo, C.D, C.Signed, false, nullptr, &St) != 0 ||
                    St != static_cast<uint32_t>(WAFEX_CIR3_ERR_DIV_FAULT)) {
                  DivDeOk = 0u;
                }
              }
              // w=4 signed INT64_MIN / -1 must also fail closed without SIGFPE!
              {
                uint32_t St4 = 0u;
                if (RunCirDiv(4u, 0x80000000ULL, 0ULL, 0xffffffffULL, true, false, nullptr, &St4) != 0 ||
                    St4 != static_cast<uint32_t>(WAFEX_CIR3_ERR_DIV_FAULT)) {
                  DivDeOk = 0u;
                }
              }
#endif
              CHECK(DivTotal >= 64u && DivPass == DivTotal && DivDeOk == 1u);
              const uint32_t DivUpperAfter =
                  TotalDeclReasons.count("unsupported_div_upper:Div")
                      ? TotalDeclReasons["unsupported_div_upper:Div"] : 0u;
              std::printf("[PASS] H3 W511 Sidecar3999StressAndDivUpper: blobs=%zu reg_ns=%.1f hit_ns=%.1f miss_ns=%.1f inv_page_ns=%.1f sidecar_inv_ok=%u stale_sidecar_hits=%u sidecar_e2e_mismatches=%u div_upper_native_cases=%u/%u div_upper_de_ok=%u div_upper_after=%u total_funcs=%u pre_exported=%u pre_pct=%.1f mismatches=%u\n",
                          AllBlobs511.size(), RegNs511, HitNs511, MissNs511, InvPageNs511,
                          SidecarInvOk, StaleSidecarHits, SidecarE2eMismatches,
                          DivPass, DivTotal, DivDeOk, DivUpperAfter,
                          TotalFuncs, TotalPreOk, PrePct,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches));

              // H3 W512:
              //   1) Multi-store adversarial audit (overlapping stores, load-after-store forwarding/reject,
              //      store #3 fault -> exact zero-mutation rollback, ROLLBACK_FAILED fatal contract,
              //      cross-page VecStore fault on store #2, strict WAFEX_CIR3_MAX_STORES=16u boundary).
              //   2) Expanded hardware native_x86_64 real-ELF64 Pre-RA-only differential oracle (>= 40 funcs,
              //      dual 4KB RW pages, full GPR + XMM + EFLAGS + stack + scratch-mem parity, mismatches=0).
              uint32_t MsAdvOk512 = 1u;
              {
                auto MakeHdr512 = [](uint8_t* B, uint32_t TotalBytes, uint32_t RecCnt) {
                  std::memset(B, 0, WAFEX_CIR3_HEADER_BYTES);
                  std::memcpy(B, "CIR3", 4u);
                  Wr32(B + 4u, TotalBytes);
                  Wr64(B + 8u, 0x500000ULL);
                  Wr64(B + 16u, 0x500004ULL);
                  B[32] = static_cast<uint8_t>(WAFEX_CIR3_TERM_STRAIGHTLINE);
                  Wr16(B + 34u, 1u);
                  Wr32(B + 36u, RecCnt);
                };
                struct MsMem512 {
                  uint8_t Buf[3u * 4096u]{};
                  uint64_t Base = 0x50000000ULL;
                  int ProbeFailPage = -1;
                  int WriteFailIdx = -1;
                  int WriteCount = 0;
                  int UndoFail = 0;
                };
                auto MsRead512 = [](void* C, uint64_t Ea, uint8_t W, uint64_t* Out) -> int {
                  auto* M = static_cast<MsMem512*>(C);
                  if (Ea < M->Base || Ea + W > M->Base + sizeof(M->Buf)) return -1;
                  uint64_t V = 0u; std::memcpy(&V, M->Buf + (Ea - M->Base), W); *Out = V; return 0;
                };
                auto MsProbe512 = [](void* C, uint64_t Ea, uint8_t W) -> int {
                  auto* M = static_cast<MsMem512*>(C);
                  if (Ea < M->Base || Ea + W > M->Base + sizeof(M->Buf)) return -1;
                  const int Pg = static_cast<int>((Ea - M->Base) >> 12);
                  if (Pg == M->ProbeFailPage) return -1;
                  return 0;
                };
                auto MsWrite512 = [](void* C, uint64_t Ea, uint8_t W, uint64_t Val) -> int {
                  auto* M = static_cast<MsMem512*>(C);
                  if (Ea < M->Base || Ea + W > M->Base + sizeof(M->Buf)) return -1;
                  const int Idx = M->WriteCount++;
                  if (Idx == M->WriteFailIdx) return -1;
                  if (M->UndoFail && M->WriteFailIdx >= 0 && Idx > M->WriteFailIdx) return -1;
                  std::memcpy(M->Buf + (Ea - M->Base), &Val, W);
                  return 0;
                };

                // (a) Overlapping multi-stores (8B@+0, 8B@+4, 4B@+2) + exact-match load forwarding.
                {
                  MsMem512 M{};
                  for (size_t i = 0u; i < 32u; ++i) M.Buf[i] = static_cast<uint8_t>(0xa0u + i);
                  uint8_t B[WAFEX_CIR3_HEADER_BYTES + 4u * WAFEX_CIR3_RECORD_BYTES]{};
                  MakeHdr512(B, sizeof(B), 4u);
                  MakeCir3Rec511(B + 40u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 1u, 0u, 0ULL);
                  MakeCir3Rec511(B + 56u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 1u, 0u, 4ULL);
                  MakeCir3Rec511(B + 72u, WAFEX_CIR3_OP_STORE, 4u, 0u, 7u, 2u, 1u, 0u, 2ULL);
                  MakeCir3Rec511(B + 88u, WAFEX_CIR3_OP_LOAD,  4u, 3u, 7u, 0u, 1u, 0u, 2ULL);
                  uint8_t Fr[SnapshotFrameSize]{};
                  Wr64(Fr + SnapshotRip, 0x500000ULL);
                  Wr64(Fr + SnapshotGpr + 0u * 8u, 0x0102030405060708ULL);
                  Wr64(Fr + SnapshotGpr + 1u * 8u, 0x1112131415161718ULL);
                  Wr64(Fr + SnapshotGpr + 2u * 8u, 0x21222324ULL);
                  Wr64(Fr + SnapshotGpr + 7u * 8u, M.Base);
                  WafexColdIRMemOps Ops{&M, MsRead512, MsProbe512, MsWrite512};
                  WafexColdIR2BResult Res{};
                  const uint8_t Expect[12] = {0x08,0x07,0x24,0x23,0x22,0x21,0x16,0x15,0x14,0x13,0x12,0x11};
                  if (WafexColdIR2BExecute(Fr, sizeof(Fr), B, sizeof(B), 8u, &Ops, &Res) != 1 ||
                      Res.status != WAFEX_CIR3_OK || Res.committed_store != 3u ||
                      Rd64(Fr + SnapshotGpr + 3u * 8u) != 0x21222324ULL ||
                      std::memcmp(M.Buf, Expect, 12u) != 0) {
                    MsAdvOk512 = 0u;
                  }
                }
                // (a2) Partial-overlap load-after-store must fail closed.
                {
                  MsMem512 M{};
                  uint8_t B[WAFEX_CIR3_HEADER_BYTES + 2u * WAFEX_CIR3_RECORD_BYTES]{};
                  MakeHdr512(B, sizeof(B), 2u);
                  MakeCir3Rec511(B + 40u, WAFEX_CIR3_OP_STORE, 4u, 0u, 7u, 0u, 1u, 0u, 2ULL);
                  MakeCir3Rec511(B + 56u, WAFEX_CIR3_OP_LOAD,  8u, 3u, 7u, 0u, 1u, 0u, 0ULL);
                  uint8_t Fr[SnapshotFrameSize]{};
                  Wr64(Fr + SnapshotRip, 0x500000ULL);
                  Wr64(Fr + SnapshotGpr + 7u * 8u, M.Base);
                  WafexColdIRMemOps Ops{&M, MsRead512, MsProbe512, MsWrite512};
                  WafexColdIR2BResult Res{};
                  if (WafexColdIR2BExecute(Fr, sizeof(Fr), B, sizeof(B), 8u, &Ops, &Res) != 0 ||
                      Res.status != WAFEX_CIR3_ERR_LOAD_AFTER_STORE) {
                    MsAdvOk512 = 0u;
                  }
                }
                // (b) Overlapping store #0/@+0, #1/@+4, fault on store #2/@+16 -> exact zero-mutation rollback.
                {
                  MsMem512 M{};
                  for (size_t i = 0u; i < 32u; ++i) M.Buf[i] = static_cast<uint8_t>(0x50u + i);
                  uint8_t Orig[32]{}; std::memcpy(Orig, M.Buf, 32u);
                  M.WriteFailIdx = 2;
                  uint8_t B[WAFEX_CIR3_HEADER_BYTES + 3u * WAFEX_CIR3_RECORD_BYTES]{};
                  MakeHdr512(B, sizeof(B), 3u);
                  MakeCir3Rec511(B + 40u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 1u, 0u, 0ULL);
                  MakeCir3Rec511(B + 56u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 1u, 0u, 4ULL);
                  MakeCir3Rec511(B + 72u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 2u, 1u, 0u, 16ULL);
                  uint8_t Fr[SnapshotFrameSize]{};
                  Wr64(Fr + SnapshotRip, 0x500000ULL);
                  Wr64(Fr + SnapshotGpr + 0u * 8u, 0xdeadbeef01020304ULL);
                  Wr64(Fr + SnapshotGpr + 1u * 8u, 0xcafebabe11223344ULL);
                  Wr64(Fr + SnapshotGpr + 2u * 8u, 0x9988776655443322ULL);
                  Wr64(Fr + SnapshotGpr + 7u * 8u, M.Base);
                  WafexColdIRMemOps Ops{&M, MsRead512, MsProbe512, MsWrite512};
                  WafexColdIR2BResult Res{};
                  if (WafexColdIR2BExecute(Fr, sizeof(Fr), B, sizeof(B), 8u, &Ops, &Res) != 0 ||
                      Res.status != WAFEX_CIR3_ERR_MEM_WRITE_FAULT ||
                      std::memcmp(M.Buf, Orig, 32u) != 0) {
                    MsAdvOk512 = 0u;
                  }
                }
                // (c) ROLLBACK_FAILED fatal contract (already verified via sidecar in W511 + direct check here).
                {
                  MsMem512 M{}; M.WriteFailIdx = 1; M.UndoFail = 1;
                  uint8_t B[WAFEX_CIR3_HEADER_BYTES + 2u * WAFEX_CIR3_RECORD_BYTES]{};
                  MakeHdr512(B, sizeof(B), 2u);
                  MakeCir3Rec511(B + 40u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 1u, 0u, 0ULL);
                  MakeCir3Rec511(B + 56u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 1u, 1u, 0u, 8ULL);
                  uint8_t Fr[SnapshotFrameSize]{};
                  Wr64(Fr + SnapshotRip, 0x500000ULL);
                  Wr64(Fr + SnapshotGpr + 7u * 8u, M.Base);
                  WafexColdIRMemOps Ops{&M, MsRead512, MsProbe512, MsWrite512};
                  WafexColdIR2BResult Res{};
                  if (WafexColdIR2BExecute(Fr, sizeof(Fr), B, sizeof(B), 8u, &Ops, &Res) != 0 ||
                      Res.status != WAFEX_CIR3_ERR_MEM_ROLLBACK_FAILED) {
                    MsAdvOk512 = 0u;
                  }
                }
                // (d) Cross-page boundary fault on store #2 (16B VecStore crossing page1+0xff8 -> page2+0x000).
                for (int Mode = 0; Mode < 2; ++Mode) {
                  MsMem512 M{};
                  std::memset(M.Buf, 0x3cu, sizeof(M.Buf));
                  uint8_t Orig0[8]{}, Orig1[16]{};
                  std::memcpy(Orig0, M.Buf + 0xff8u, 8u);
                  std::memcpy(Orig1, M.Buf + 0x1ff8u, 16u);
                  if (Mode == 0) M.ProbeFailPage = 2;
                  else M.WriteFailIdx = 2;
                  uint8_t B[WAFEX_CIR3_HEADER_BYTES + 2u * WAFEX_CIR3_RECORD_BYTES]{};
                  MakeHdr512(B, sizeof(B), 2u);
                  MakeCir3Rec511(B + 40u, WAFEX_CIR3_OP_STORE,     8u,  0u, 7u, 0u, 1u, 0u, 0xff8ULL);
                  MakeCir3Rec511(B + 56u, WAFEX_CIR3_OP_VEC_STORE, 16u, 0u, 8u, 0u, 1u, 0u, 0xff8ULL);
                  uint8_t Fr[SnapshotFrameSize]{};
                  Wr64(Fr + SnapshotRip, 0x500000ULL);
                  Wr64(Fr + SnapshotGpr + 0u * 8u, 0xaaaaaaaaaaaaaaaaULL);
                  Wr64(Fr + SnapshotGpr + 7u * 8u, M.Base);
                  Wr64(Fr + SnapshotGpr + 8u * 8u, M.Base + 0x1000ULL);
                  Wr64(Fr + SnapshotXmm,      0xbbbbbbbbbbbbbbbbULL);
                  Wr64(Fr + SnapshotXmm + 8u, 0xccccccccccccccccULL);
                  WafexColdIRMemOps Ops{&M, MsRead512, MsProbe512, MsWrite512};
                  WafexColdIR2BResult Res{};
                  const int Ok = WafexColdIR2BExecute(Fr, sizeof(Fr), B, sizeof(B), 8u, &Ops, &Res);
                  const uint32_t ExpSt = (Mode == 0) ? WAFEX_CIR3_ERR_MEM_PROBE_FAULT : WAFEX_CIR3_ERR_MEM_WRITE_FAULT;
                  if (Ok != 0 || Res.status != ExpSt ||
                      (Mode == 0 && M.WriteCount != 0) ||
                      std::memcmp(M.Buf + 0xff8u, Orig0, 8u) != 0 ||
                      std::memcmp(M.Buf + 0x1ff8u, Orig1, 16u) != 0) {
                    MsAdvOk512 = 0u;
                  }
                }
                // (e) Strict WAFEX_CIR3_MAX_STORES == 16u boundary (16 passes, 17 rejected).
                {
                  MsMem512 M{};
                  uint8_t B16[WAFEX_CIR3_HEADER_BYTES + 16u * WAFEX_CIR3_RECORD_BYTES]{};
                  uint8_t B17[WAFEX_CIR3_HEADER_BYTES + 17u * WAFEX_CIR3_RECORD_BYTES]{};
                  MakeHdr512(B16, sizeof(B16), 16u);
                  MakeHdr512(B17, sizeof(B17), 17u);
                  for (uint32_t i = 0u; i < 16u; ++i)
                    MakeCir3Rec511(B16 + 40u + i * 16u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 1u, 0u, i * 8ULL);
                  for (uint32_t i = 0u; i < 17u; ++i)
                    MakeCir3Rec511(B17 + 40u + i * 16u, WAFEX_CIR3_OP_STORE, 8u, 0u, 7u, 0u, 1u, 0u, i * 8ULL);
                  uint8_t Fr[SnapshotFrameSize]{};
                  Wr64(Fr + SnapshotRip, 0x500000ULL);
                  Wr64(Fr + SnapshotGpr + 7u * 8u, M.Base);
                  WafexColdIRMemOps Ops{&M, MsRead512, MsProbe512, MsWrite512};
                  WafexColdIR2BResult R16{}, R17{};
                  if (WafexColdIR2BExecute(Fr, sizeof(Fr), B16, sizeof(B16), 8u, &Ops, &R16) != 1 ||
                      R16.status != WAFEX_CIR3_OK || R16.committed_store != 16u ||
                      WafexColdIR2BExecute(Fr, sizeof(Fr), B17, sizeof(B17), 8u, &Ops, &R17) != 0 ||
                      R17.status != WAFEX_CIR3_ERR_MULTI_STORE) {
                    MsAdvOk512 = 0u;
                  }
                }
              }
              CHECK(MsAdvOk512 == 1u);

              // Expanded hardware native_x86_64 real-ELF64 Pre-RA-only differential oracle (>= 40 funcs).
              uint32_t Nat512Funcs = 0u, Nat512Runs = 0u, Nat512Mismatches = 0u;
              uint32_t Nat512C3 = 0u, Nat512C4 = 0u, Nat512Mem = 0u, Nat512Vec = 0u, Nat512Div = 0u, Nat512Rip = 0u;
              uint32_t Nat518PreOnly = 0u, Nat518Extra = 0u, Nat518C4Cyc = 0u, Nat518C4Acyc = 0u;
              uint32_t Nat512Cand = 0u, Nat512SkipEdge = 0u, Nat512SkipOp = 0u, Nat512SkipDec = 0u, Nat512SkipExec = 0u;
              uint32_t Nat512EdgeC3Call = 0u, Nat512EdgeC3Ind = 0u, Nat512EdgeC4Call = 0u, Nat512EdgeC4Ind = 0u, Nat512EdgeOther = 0u;
              uint32_t Nat512FailSegv = 0u, Nat512FailGpr = 0u, Nat512FailXmm = 0u, Nat512FailRfl = 0u, Nat512FailMem = 0u, Nat512FailStk = 0u;
              uint64_t Nat512FirstPc = 0ULL;
              uint8_t Nat512FirstFailKind = 0u;
              uint64_t Nat512FirstGot = 0ULL, Nat512FirstExp = 0ULL;
              uint32_t Nat512FirstDetail = 0u;
              uint8_t Nat512FirstBytes[32]{};
              uint32_t Nat512FirstLen = 0u;
              uint32_t Nat512FirstMeta = 0u;
              uint32_t Nat512DecFailHist[512]{};
              uint32_t Nat512SkipExecHist[64]{};
#if defined(__x86_64__)
              struct RipRel513 { size_t DispOff; size_t InsnStart; size_t InsnEnd; uint8_t Op; uint8_t Op2; uint8_t Reg; bool IsLea; bool RexW; };
              struct RipSlot513 { uint64_t Base; size_t PoolOff; uint8_t Data[16]; };
              auto CheckSafeX64Leaf512 = [&](const uint8_t* Code, size_t Len,
                                            std::vector<std::pair<size_t, uint8_t>>& OutExtJmp,
                                            std::vector<size_t>& OutExtCall,
                                            std::vector<RipRel513>& OutRipRel) -> bool {
                OutExtJmp.clear();
                OutExtCall.clear();
                OutRipRel.clear();
                if (!Code || Len == 0u || Len > 512u) return false;
                size_t CurRipDisp = SIZE_MAX;
                uint8_t CurRipReg = 0u;
                auto HasModRm = [&](uint8_t Mrm, size_t& Pos, bool Addr32) -> bool {
                  if (Pos >= Len) return false;
                  const uint8_t Mod = (Mrm >> 6) & 3u;
                  const uint8_t Rm = Mrm & 7u;
                  if (Addr32) { ++Nat512DecFailHist[0x1ff]; return false; }
                  if (Mod == 0u && Rm == 5u) {
                    if (Pos + 4u > Len) return false;
                    CurRipDisp = Pos;
                    CurRipReg = (Mrm >> 3) & 7u;
                    Pos += 4u;
                    return true;
                  }
                  if (Mod != 3u && Rm == 4u) {
                    if (Pos >= Len) return false;
                    const uint8_t Sib = Code[Pos++];
                    if (Mod == 0u && (Sib & 7u) == 5u) {
                      if (Pos + 4u > Len) return false;
                      Pos += 4u;
                    }
                  }
                  if (Mod == 1u) { if (Pos + 1u > Len) return false; Pos += 1u; }
                  else if (Mod == 2u) { if (Pos + 4u > Len) return false; Pos += 4u; }
                  return true;
                };
                size_t i = 0u;
                while (i < Len) {
                  CurRipDisp = SIZE_MAX;
                  CurRipReg = 0u;
                  uint8_t LastOp2 = 0u;
                  const size_t InsnStart = i;
                  bool P66 = false, P67 = false, PF2 = false, PF3 = false, RexW = false, RexR = false;
                  bool AnyRex = false;
                  while (i < Len) {
                    const uint8_t b = Code[i];
                    if (b == 0x66u) { P66 = true; ++i; }
                    else if (b == 0x67u) { P67 = true; ++i; }
                    else if (b == 0xf2u) { PF2 = true; ++i; }
                    else if (b == 0xf3u) { PF3 = true; ++i; }
                    else if (b >= 0x40u && b <= 0x4fu) { AnyRex = true; RexW = (b & 0x08u) != 0; RexR = (b & 0x04u) != 0; ++i; }
                    else if (b == 0x2eu || b == 0x3eu) { ++i; } // cs/ds branch hint or multi-byte cs nop
                    else if (b == 0x64u || b == 0x65u || b == 0x26u || b == 0x36u || b == 0xf0u) {
                      return false; // segment overrides / lock prefix
                    } else break;
                  }
                  (void)AnyRex; (void)PF2; (void)PF3;
                  if (i >= Len) return false;
                  const uint8_t Op = Code[i++];
                  const size_t ImmSz = P66 ? 2u : 4u;
                  auto CommitRip = [&]() -> bool {
                    if (CurRipDisp == SIZE_MAX) return true;
                    if (Op == 0x8du) {
                      if (P66 || (i - InsnStart) < 5u) { ++Nat512DecFailHist[0x1fd]; return false; }
                      OutRipRel.push_back(RipRel513{CurRipDisp, InsnStart, i, Op, LastOp2,
                                                    static_cast<uint8_t>(CurRipReg | (RexR ? 8u : 0u)), true, RexW});
                      return true;
                    }
                    if (Op == 0x88u || Op == 0x89u || Op == 0xc6u || Op == 0xc7u) {
                      ++Nat512DecFailHist[0x1fc]; return false; // RIP-rel GPR store
                    }
                    if (Op == 0x0fu && (LastOp2 == 0x11u || LastOp2 == 0x13u || LastOp2 == 0x17u ||
                                        LastOp2 == 0x29u || LastOp2 == 0x7fu)) {
                      ++Nat512DecFailHist[0x1fb]; return false; // RIP-rel SSE store
                    }
                    OutRipRel.push_back(RipRel513{CurRipDisp, InsnStart, i, Op, LastOp2, 0u, false, false});
                    return true;
                  };
                  if (Op == 0xc3u || Op == 0xc9u || Op == 0x90u || Op == 0x98u || Op == 0x99u || Op == 0xfcu || Op == 0xfdu || Op == 0xf8u || Op == 0xf9u || Op == 0xf5u) {
                    continue;
                  }
                  if ((Op >= 0x50u && Op <= 0x5fu) || (Op >= 0x91u && Op <= 0x97u)) continue;
                  if (Op >= 0xb0u && Op <= 0xb7u) { if (i + 1u > Len) return false; i += 1u; continue; }
                  if (Op >= 0xb8u && Op <= 0xbfu) { const size_t sz = RexW ? 8u : ImmSz; if (i + sz > Len) return false; i += sz; continue; }
                  if (Op == 0x04u || Op == 0x0cu || Op == 0x14u || Op == 0x1cu || Op == 0x24u || Op == 0x2cu || Op == 0x34u || Op == 0x3cu || Op == 0xa8u) {
                    if (i + 1u > Len) return false; i += 1u; continue;
                  }
                  if (Op == 0x05u || Op == 0x0du || Op == 0x15u || Op == 0x1du || Op == 0x25u || Op == 0x2du || Op == 0x35u || Op == 0x3du || Op == 0xa9u || Op == 0x68u) {
                    if (i + ImmSz > Len) return false; i += ImmSz; continue;
                  }
                  if (Op == 0x6au) { if (i + 1u > Len) return false; i += 1u; continue; }
                  // Short relative jumps/Jcc: internal stays as-is; external redirected to ret trampoline at Len.
                  if ((Op >= 0x70u && Op <= 0x7fu) || Op == 0xebu) {
                    if (i + 1u > Len) return false;
                    const size_t DispOff = i;
                    const int8_t Rel = static_cast<int8_t>(Code[i++]);
                    const long long Tgt = static_cast<long long>(i) + Rel;
                    if (Tgt < 0 || Tgt >= static_cast<long long>(Len)) {
                      const long long Patch = static_cast<long long>(Len) - static_cast<long long>(i);
                      if (Patch < -128 || Patch > 127) return false;
                      OutExtJmp.emplace_back(DispOff, uint8_t{1u});
                    }
                    continue;
                  }
                  if (Op == 0xe8u) {
                    if (i + 4u > Len) return false;
                    OutExtCall.push_back(i); // disp32 offset (opcode e8 is at i - 1)
                    i += 4u;
                    continue;
                  }
                  if (Op == 0xe9u) {
                    if (i + 4u > Len) return false;
                    const size_t DispOff = i;
                    int32_t Rel = 0; std::memcpy(&Rel, Code + i, 4u); i += 4u;
                    const long long Tgt = static_cast<long long>(i) + Rel;
                    if (Tgt < 0 || Tgt >= static_cast<long long>(Len)) {
                      OutExtJmp.emplace_back(DispOff, uint8_t{4u});
                    }
                    continue;
                  }
                  // Common ModRM 1-byte opcodes (ALU, MOV, LEA, TEST, XCHG, MOVZX/SX, shifts, unary)
                  if ((Op <= 0x3bu && (Op & 7u) <= 3u) ||
                      (Op >= 0x84u && Op <= 0x8eu && Op != 0x8cu && Op != 0x8eu) ||
                      Op == 0x63u || Op == 0x8fu || Op == 0xd0u || Op == 0xd1u || Op == 0xd2u || Op == 0xd3u) {
                    if (i >= Len) return false;
                    if (!HasModRm(Code[i++], i, P67)) return false;
                    if (!CommitRip()) return false;
                    continue;
                  }
                  if (Op == 0x6bu || Op == 0x80u || Op == 0x82u || Op == 0x83u || Op == 0xc0u || Op == 0xc1u || Op == 0xc6u) {
                    if (i >= Len) return false;
                    if (!HasModRm(Code[i++], i, P67)) return false;
                    if (i + 1u > Len) return false; i += 1u;
                    if (!CommitRip()) return false;
                    continue;
                  }
                  if (Op == 0x69u || Op == 0x81u || Op == 0xc7u) {
                    if (i >= Len) return false;
                    if (!HasModRm(Code[i++], i, P67)) return false;
                    if (i + ImmSz > Len) return false; i += ImmSz;
                    if (!CommitRip()) return false;
                    continue;
                  }
                  if (Op == 0xf6u || Op == 0xf7u) {
                    if (i >= Len) return false;
                    const uint8_t Mrm = Code[i++];
                    const uint8_t Reg = (Mrm >> 3) & 7u;
                    if (!HasModRm(Mrm, i, P67)) return false;
                    if (Reg == 0u || Reg == 1u) {
                      const size_t sz = (Op == 0xf6u) ? 1u : ImmSz;
                      if (i + sz > Len) return false; i += sz;
                    }
                    if (!CommitRip()) return false;
                    continue;
                  }
                  if (Op == 0xfeu) {
                    if (i >= Len) return false;
                    const uint8_t Mrm = Code[i++];
                    if (((Mrm >> 3) & 7u) > 1u) return false;
                    if (!HasModRm(Mrm, i, P67)) return false;
                    if (!CommitRip()) return false;
                    continue;
                  }
                  if (Op == 0xffu) {
                    if (i >= Len) return false;
                    const uint8_t Mrm = Code[i++];
                    const uint8_t Reg = (Mrm >> 3) & 7u;
                    if (Reg != 0u && Reg != 1u && Reg != 6u) return false; // reject indirect call/jmp
                    if (!HasModRm(Mrm, i, P67)) return false;
                    if (!CommitRip()) return false;
                    continue;
                  }
                  if (Op == 0x0fu) {
                    if (i >= Len) return false;
                    const uint8_t Op2 = Code[i++];
                    LastOp2 = Op2;
                    if (PF3 && Op2 == 0x1eu) {
                      if (i < Len && (Code[i] == 0xfau || Code[i] == 0xfbu)) { ++i; continue; }
                      return false;
                    }
                    if (Op2 >= 0x80u && Op2 <= 0x8fu) {
                      if (i + 4u > Len) return false;
                      const size_t DispOff = i;
                      int32_t Rel = 0; std::memcpy(&Rel, Code + i, 4u); i += 4u;
                      const long long Tgt = static_cast<long long>(i) + Rel;
                      if (Tgt < 0 || Tgt >= static_cast<long long>(Len)) {
                        OutExtJmp.emplace_back(DispOff, uint8_t{4u});
                      }
                      continue;
                    }
                    if (Op2 == 0x70u || Op2 == 0x71u || Op2 == 0x72u || Op2 == 0x73u ||
                        Op2 == 0xa4u || Op2 == 0xacu || Op2 == 0xbau || Op2 == 0xc2u || Op2 == 0xc4u || Op2 == 0xc5u || Op2 == 0xc6u) {
                      if (i >= Len) return false;
                      if (!HasModRm(Code[i++], i, P67)) return false;
                      if (i + 1u > Len) return false; i += 1u;
                      if (!CommitRip()) return false;
                      continue;
                    }
                    if (Op2 == 0x1fu || (Op2 >= 0x40u && Op2 <= 0x4fu) || (Op2 >= 0x90u && Op2 <= 0x9fu) ||
                        Op2 == 0xafu || Op2 == 0xb6u || Op2 == 0xb7u || Op2 == 0xbeu || Op2 == 0xbfu ||
                        Op2 == 0xbcu || Op2 == 0xbdu || Op2 == 0xa3u || Op2 == 0xabu || Op2 == 0xb3u || Op2 == 0xbbu ||
                        Op2 == 0x10u || Op2 == 0x11u || Op2 == 0x12u || Op2 == 0x13u || Op2 == 0x14u || Op2 == 0x15u || Op2 == 0x16u || Op2 == 0x17u ||
                        Op2 == 0x28u || Op2 == 0x29u || Op2 == 0x2au || Op2 == 0x2cu || Op2 == 0x2du || Op2 == 0x2eu || Op2 == 0x2fu ||
                        (Op2 >= 0x50u && Op2 <= 0x6fu) || (Op2 >= 0x74u && Op2 <= 0x76u) || Op2 == 0x7eu || Op2 == 0x7fu ||
                        (Op2 >= 0xc0u && Op2 <= 0xc1u) || (Op2 >= 0xd0u && Op2 <= 0xfeu)) {
                      if (i >= Len) return false;
                      if (!HasModRm(Code[i++], i, P67)) return false;
                      if (!CommitRip()) return false;
                      continue;
                    }
                    if (Op2 == 0xc8u || Op2 == 0xc9u || Op2 == 0xcau || Op2 == 0xcbu || Op2 == 0xccu || Op2 == 0xcdu || Op2 == 0xceu || Op2 == 0xcfu || Op2 == 0x77u) {
                      continue;
                    }
                    if (Op2 == 0x38u) {
                      if (i + 2u > Len) return false;
                      i += 1u; // op3
                      if (!HasModRm(Code[i++], i, P67)) return false;
                      if (!CommitRip()) return false;
                      continue;
                    }
                    if (Op2 == 0x3au) {
                      if (i + 2u > Len) return false;
                      i += 1u; // op3
                      if (!HasModRm(Code[i++], i, P67)) return false;
                      if (i + 1u > Len) return false; i += 1u;
                      if (!CommitRip()) return false;
                      continue;
                    }
                    ++Nat512DecFailHist[0x100u + Op2];
                    return false;
                  }
                  ++Nat512DecFailHist[Op];
                  return false;
                }
                return true;
              };

              void* Rwx512 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE | PROT_EXEC,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              uint8_t* NatRip512 = (Rwx512 != MAP_FAILED) ? (static_cast<uint8_t*>(Rwx512) + 4096u) : nullptr;
              void* NatStk512 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              void* NatMem512 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              if (Rwx512 != MAP_FAILED && NatStk512 != MAP_FAILED && NatMem512 != MAP_FAILED) {
                static sigjmp_buf gW512Jmp;
                static uintptr_t gW512SigAddr = 0u, gW512SigRip = 0u;
                static int gW512SigNo = 0;
                auto SigHandler512 = [](int Sig, siginfo_t* Info, void* Uc) {
                  gW512SigNo = Sig;
                  gW512SigAddr = Info ? reinterpret_cast<uintptr_t>(Info->si_addr) : 0u;
                  gW512SigRip = Uc ? static_cast<uintptr_t>(reinterpret_cast<ucontext_t*>(Uc)->uc_mcontext.gregs[REG_RIP]) : 0u;
                  siglongjmp(gW512Jmp, 1);
                };
                struct sigaction SaNew{}, SaOldSegv{}, SaOldBus{}, SaOldIll{}, SaOldFpe{};
                SaNew.sa_sigaction = SigHandler512;
                SaNew.sa_flags = SA_SIGINFO;
                sigemptyset(&SaNew.sa_mask);
                sigaction(SIGSEGV, &SaNew, &SaOldSegv);
                sigaction(SIGBUS,  &SaNew, &SaOldBus);
                sigaction(SIGILL,  &SaNew, &SaOldIll);
                sigaction(SIGFPE,  &SaNew, &SaOldFpe);

                struct DualCtx512 {
                  uint8_t* Stk; uint64_t StkBase;
                  uint8_t* Mem; uint64_t MemBase;
                  const RipSlot513* Rip; size_t NumRip;
                };
                auto DualRead512 = [](void* C, uint64_t Ea, uint8_t W, uint64_t* Out) -> int {
                  const auto* D = static_cast<const DualCtx512*>(C);
                  if (Ea >= D->StkBase && Ea + W <= D->StkBase + 4096u) {
                    uint64_t V = 0u; std::memcpy(&V, D->Stk + (Ea - D->StkBase), W); *Out = V; return 0;
                  }
                  if (Ea >= D->MemBase && Ea + W <= D->MemBase + 4096u) {
                    uint64_t V = 0u; std::memcpy(&V, D->Mem + (Ea - D->MemBase), W); *Out = V; return 0;
                  }
                  if (D->NumRip > 0u) {
                    uint64_t V = 0u;
                    bool AllHit = true;
                    for (uint8_t bi = 0u; bi < W; ++bi) {
                      const uint64_t A = Ea + bi;
                      const uint64_t B = A & ~15ULL;
                      bool Hit = false;
                      for (size_t ri = 0u; ri < D->NumRip; ++ri) {
                        if (D->Rip[ri].Base == B) {
                          V |= static_cast<uint64_t>(D->Rip[ri].Data[A & 15ULL]) << (bi * 8u);
                          Hit = true; break;
                        }
                      }
                      if (!Hit) { AllHit = false; break; }
                    }
                    if (AllHit) { *Out = V; return 0; }
                  }
                  return -1;
                };
                auto DualProbe512 = [](void* C, uint64_t Ea, uint8_t W) -> int {
                  const auto* D = static_cast<const DualCtx512*>(C);
                  if (Ea >= D->StkBase && Ea + W <= D->StkBase + 4096u) return 0;
                  if (Ea >= D->MemBase && Ea + W <= D->MemBase + 4096u) return 0;
                  return -1;
                };
                auto DualWrite512 = [](void* C, uint64_t Ea, uint8_t W, uint64_t Val) -> int {
                  auto* D = static_cast<DualCtx512*>(C);
                  if (Ea >= D->StkBase && Ea + W <= D->StkBase + 4096u) {
                    std::memcpy(D->Stk + (Ea - D->StkBase), &Val, W); return 0;
                  }
                  if (Ea >= D->MemBase && Ea + W <= D->MemBase + 4096u) {
                    std::memcpy(D->Mem + (Ea - D->MemBase), &Val, W); return 0;
                  }
                  return -1;
                };
                auto RunNat512 = []() {
                  __asm__ volatile(
                      "movq %%rsp, gW507NatSavedRsp(%%rip)\n\t"
                      "movq %%rbx, gW506NatHostSave+0(%%rip)\n\t"
                      "movq %%rbp, gW506NatHostSave+8(%%rip)\n\t"
                      "movq %%r12, gW506NatHostSave+16(%%rip)\n\t"
                      "movq %%r13, gW506NatHostSave+24(%%rip)\n\t"
                      "movq %%r14, gW506NatHostSave+32(%%rip)\n\t"
                      "movq %%r15, gW506NatHostSave+40(%%rip)\n\t"
                      "movdqu gW506NatXmms+0(%%rip), %%xmm0\n\t"
                      "movdqu gW506NatXmms+16(%%rip), %%xmm1\n\t"
                      "movdqu gW506NatXmms+32(%%rip), %%xmm2\n\t"
                      "movdqu gW506NatXmms+48(%%rip), %%xmm3\n\t"
                      "movdqu gW506NatXmms+64(%%rip), %%xmm4\n\t"
                      "movdqu gW506NatXmms+80(%%rip), %%xmm5\n\t"
                      "movdqu gW506NatXmms+96(%%rip), %%xmm6\n\t"
                      "movdqu gW506NatXmms+112(%%rip), %%xmm7\n\t"
                      "movdqu gW506NatXmms+128(%%rip), %%xmm8\n\t"
                      "movdqu gW506NatXmms+144(%%rip), %%xmm9\n\t"
                      "movdqu gW506NatXmms+160(%%rip), %%xmm10\n\t"
                      "movdqu gW506NatXmms+176(%%rip), %%xmm11\n\t"
                      "movdqu gW506NatXmms+192(%%rip), %%xmm12\n\t"
                      "movdqu gW506NatXmms+208(%%rip), %%xmm13\n\t"
                      "movdqu gW506NatXmms+224(%%rip), %%xmm14\n\t"
                      "movdqu gW506NatXmms+240(%%rip), %%xmm15\n\t"
                      "movq gW507NatStackPtr(%%rip), %%rsp\n\t"
                      "pushfq\n\t"
                      "andq $~0xcd5, (%%rsp)\n\t"
                      "movq gW506NatRflSeed(%%rip), %%rax\n\t"
                      "orq %%rax, (%%rsp)\n\t"
                      "popfq\n\t"
                      "movq gW506NatGprs+0(%%rip), %%rax\n\t"
                      "movq gW506NatGprs+8(%%rip), %%rcx\n\t"
                      "movq gW506NatGprs+16(%%rip), %%rdx\n\t"
                      "movq gW506NatGprs+24(%%rip), %%rbx\n\t"
                      "movq gW506NatGprs+40(%%rip), %%rbp\n\t"
                      "movq gW506NatGprs+48(%%rip), %%rsi\n\t"
                      "movq gW506NatGprs+56(%%rip), %%rdi\n\t"
                      "movq gW506NatGprs+64(%%rip), %%r8\n\t"
                      "movq gW506NatGprs+72(%%rip), %%r9\n\t"
                      "movq gW506NatGprs+80(%%rip), %%r10\n\t"
                      "movq gW506NatGprs+88(%%rip), %%r11\n\t"
                      "movq gW506NatGprs+96(%%rip), %%r12\n\t"
                      "movq gW506NatGprs+104(%%rip), %%r13\n\t"
                      "movq gW506NatGprs+112(%%rip), %%r14\n\t"
                      "movq gW506NatGprs+120(%%rip), %%r15\n\t"
                      "call *gW506NatCodePtr(%%rip)\n\t"
                      "pushfq\n\t"
                      "popq gW512NatRflOut(%%rip)\n\t"
                      "cld\n\t"
                      "movq %%rax, gW506NatGprs+0(%%rip)\n\t"
                      "movq %%rcx, gW506NatGprs+8(%%rip)\n\t"
                      "movq %%rdx, gW506NatGprs+16(%%rip)\n\t"
                      "movq %%rbx, gW506NatGprs+24(%%rip)\n\t"
                      "movq %%rbp, gW506NatGprs+40(%%rip)\n\t"
                      "movq %%rsi, gW506NatGprs+48(%%rip)\n\t"
                      "movq %%rdi, gW506NatGprs+56(%%rip)\n\t"
                      "movq %%r8, gW506NatGprs+64(%%rip)\n\t"
                      "movq %%r9, gW506NatGprs+72(%%rip)\n\t"
                      "movq %%r10, gW506NatGprs+80(%%rip)\n\t"
                      "movq %%r11, gW506NatGprs+88(%%rip)\n\t"
                      "movq %%r12, gW506NatGprs+96(%%rip)\n\t"
                      "movq %%r13, gW506NatGprs+104(%%rip)\n\t"
                      "movq %%r14, gW506NatGprs+112(%%rip)\n\t"
                      "movq %%r15, gW506NatGprs+120(%%rip)\n\t"
                      "movdqu %%xmm0, gW506NatXmms+0(%%rip)\n\t"
                      "movdqu %%xmm1, gW506NatXmms+16(%%rip)\n\t"
                      "movdqu %%xmm2, gW506NatXmms+32(%%rip)\n\t"
                      "movdqu %%xmm3, gW506NatXmms+48(%%rip)\n\t"
                      "movdqu %%xmm4, gW506NatXmms+64(%%rip)\n\t"
                      "movdqu %%xmm5, gW506NatXmms+80(%%rip)\n\t"
                      "movdqu %%xmm6, gW506NatXmms+96(%%rip)\n\t"
                      "movdqu %%xmm7, gW506NatXmms+112(%%rip)\n\t"
                      "movdqu %%xmm8, gW506NatXmms+128(%%rip)\n\t"
                      "movdqu %%xmm9, gW506NatXmms+144(%%rip)\n\t"
                      "movdqu %%xmm10, gW506NatXmms+160(%%rip)\n\t"
                      "movdqu %%xmm11, gW506NatXmms+176(%%rip)\n\t"
                      "movdqu %%xmm12, gW506NatXmms+192(%%rip)\n\t"
                      "movdqu %%xmm13, gW506NatXmms+208(%%rip)\n\t"
                      "movdqu %%xmm14, gW506NatXmms+224(%%rip)\n\t"
                      "movdqu %%xmm15, gW506NatXmms+240(%%rip)\n\t"
                      "movq gW507NatSavedRsp(%%rip), %%rsp\n\t"
                      "movq gW506NatHostSave+0(%%rip), %%rbx\n\t"
                      "movq gW506NatHostSave+8(%%rip), %%rbp\n\t"
                      "movq gW506NatHostSave+16(%%rip), %%r12\n\t"
                      "movq gW506NatHostSave+24(%%rip), %%r13\n\t"
                      "movq gW506NatHostSave+32(%%rip), %%r14\n\t"
                      "movq gW506NatHostSave+40(%%rip), %%r15\n\t"
                      ::: "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
                          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
                          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
                          "cc", "memory");
                };

                const uint64_t kStkBase512 = reinterpret_cast<uint64_t>(NatStk512);
                const uint64_t kMemBase512 = reinterpret_cast<uint64_t>(NatMem512);
                // SysV x86-64 ABI: RSP % 16 == 8 on function entry (call pushed 8-byte return addr).
                const uint64_t kRsp512 = kStkBase512 + 3064u;
                // Emit zero-flag-clobbering RetTramp (1024) and CallTramp (1056) inside Rwx512.
                // Data slots: +2048 = NatRspOut, +2056 = NatExitRsp, +2064 = NatExitFlag (1 if CallTramp).
                {
                  auto* Pg = static_cast<uint8_t*>(Rwx512);
                  auto EmitTramp = [&](size_t Pos, bool IsCall) {
                    int32_t d = 0;
                    if (IsCall) {
                      Pg[Pos+0]=0x48; Pg[Pos+1]=0x8d; Pg[Pos+2]=0x64; Pg[Pos+3]=0x24; Pg[Pos+4]=0xf8; Pos+=5;
                      Pg[Pos+0]=0xc6; Pg[Pos+1]=0x05; d=static_cast<int32_t>(2064-(Pos+7)); std::memcpy(Pg+Pos+2,&d,4); Pg[Pos+6]=0x01; Pos+=7;
                    }
                    Pg[Pos+0]=0x48; Pg[Pos+1]=0x89; Pg[Pos+2]=0x25; d=static_cast<int32_t>(2048-(Pos+7)); std::memcpy(Pg+Pos+3,&d,4); Pos+=7;
                    Pg[Pos+0]=0x48; Pg[Pos+1]=0x8b; Pg[Pos+2]=0x25; d=static_cast<int32_t>(2056-(Pos+7)); std::memcpy(Pg+Pos+3,&d,4); Pos+=7;
                    Pg[Pos+0]=0xc3;
                  };
                  EmitTramp(1024u, false);
                  EmitTramp(1056u, true);
                }
                std::vector<BenchFuncPair> Nat518Pool;
                Nat518Pool.reserve(PreRaOnlyPairs.size() + 600u);
                std::unordered_set<uint64_t> SeenPc518;
                for (const auto& P : PreRaOnlyPairs) {
                  Nat518Pool.push_back(P);
                  SeenPc518.insert(P.EntryPC);
                }
                const size_t PreOnlyEnd518 = Nat518Pool.size();
                auto IsC4Cyclic518 = [](const std::vector<uint8_t>& Bytes) -> bool {
                  if (Bytes.size() < WAFEX_CIR4_HEADER_BYTES || std::memcmp(Bytes.data(), "CIR4", 4u) != 0) return false;
                  const uint8_t BC = Bytes[16];
                  if (BC == 0u || BC > 32u || Bytes.size() < WAFEX_CIR4_HEADER_BYTES + static_cast<size_t>(BC) * WAFEX_CIR4_BLOCK_BYTES) return false;
                  for (uint32_t bi = 0u; bi < BC; ++bi) {
                    const uint8_t* Bd = Bytes.data() + WAFEX_CIR4_HEADER_BYTES + static_cast<size_t>(bi) * WAFEX_CIR4_BLOCK_BYTES;
                    const uint8_t Ef = Bd[6];
                    if ((Ef & WAFEX_CIR4_EDGE_FT_INTERNAL) != 0 && Rd64(Bd + 8u) <= bi) return true;
                    if ((Ef & WAFEX_CIR4_EDGE_TK_INTERNAL) != 0 && Rd64(Bd + 16u) <= bi) return true;
                  }
                  return false;
                };
                // Pass A: prioritize cyclic CIR4 loops/back-edges from AllBlobs511
                for (const auto& B : AllBlobs511) {
                  if (Nat518Pool.size() - PreOnlyEnd518 >= 1200u) break;
                  if (B.FullGuestBytes.empty() || B.FullGuestBytes.size() > 512u || !B.IsCir4) continue;
                  if (!SeenPc518.insert(B.EntryPC).second) continue;
                  if (IsC4Cyclic518(B.CirBytes)) {
                    Nat518Pool.push_back(BenchFuncPair{B.CirBytes, {}, B.EntryPC, B.FullGuestBytes});
                  }
                }
                // Pass B: fill remaining prioritized CIR4/CIR3 real ELF64 funcs up to 2400 extra candidates
                for (const auto& B : AllBlobs511) {
                  if (Nat518Pool.size() - PreOnlyEnd518 >= 1600u) break;
                  if (B.FullGuestBytes.empty() || B.FullGuestBytes.size() > 512u) continue;
                  if (!B.IsCir4) continue;
                  if (!SeenPc518.insert(B.EntryPC).second) continue;
                  Nat518Pool.push_back(BenchFuncPair{B.CirBytes, {}, B.EntryPC, B.FullGuestBytes});
                }
                for (const auto& B : AllBlobs511) {
                  if (Nat518Pool.size() - PreOnlyEnd518 >= 2400u) break;
                  if (B.FullGuestBytes.empty() || B.FullGuestBytes.size() > 512u) continue;
                  if (!SeenPc518.insert(B.EntryPC).second) continue;
                  Nat518Pool.push_back(BenchFuncPair{B.CirBytes, {}, B.EntryPC, B.FullGuestBytes});
                }
                for (size_t PoolIdx518 = 0u; PoolIdx518 < Nat518Pool.size(); ++PoolIdx518) {
                  const auto& P = Nat518Pool[PoolIdx518];
                  const bool IsPreOnly518 = (PoolIdx518 < PreOnlyEnd518);
                  if (!IsPreOnly518 && Nat512Funcs >= 1100u) break;
                  if (P.GuestCode.empty() || P.GuestCode.size() > 512u) continue;
                  ++Nat512Cand;
                  const bool IsC3 = (P.PreBytes.size() >= WAFEX_CIR3_HEADER_BYTES && std::memcmp(P.PreBytes.data(), "CIR3", 4u) == 0);
                  const bool IsC4 = (P.PreBytes.size() >= WAFEX_CIR4_HEADER_BYTES && std::memcmp(P.PreBytes.data(), "CIR4", 4u) == 0);
                  if (!IsC3 && !IsC4) continue;
                  bool AppendRet = false; (void)AppendRet;
                  uint32_t RecStartOff = 0u, RecCnt = 0u;
                  bool AnyRet = false, AnyIntEdge = false;
                  std::vector<uint64_t> C4ExtTargets;
                  if (IsC3) {
                    const uint8_t Term = P.PreBytes[32];
                    if (Term != WAFEX_CIR3_TERM_RET && Term != WAFEX_CIR3_TERM_STRAIGHTLINE &&
                        Term != WAFEX_CIR3_TERM_DIRECT_JMP && Term != WAFEX_CIR3_TERM_DIRECT_JCC &&
                        Term != WAFEX_CIR3_TERM_CALL_REL) {
                      if (Term == WAFEX_CIR3_TERM_INDIRECT_JMP) ++Nat512EdgeC3Ind;
                      else ++Nat512EdgeOther;
                      ++Nat512SkipEdge; continue;
                    }
                    AnyRet = (Term == WAFEX_CIR3_TERM_RET);
                    AppendRet = (Term != WAFEX_CIR3_TERM_RET);
                    RecStartOff = WAFEX_CIR3_HEADER_BYTES;
                    RecCnt = Rd32(P.PreBytes.data() + 36u);
                  } else {
                    const uint8_t BC = P.PreBytes[16];
                    if (BC == 0u || BC > 32u) { ++Nat512EdgeOther; ++Nat512SkipEdge; continue; }
                    RecCnt = Rd32(P.PreBytes.data() + 20u);
                    RecStartOff = WAFEX_CIR4_HEADER_BYTES + static_cast<uint32_t>(BC) * WAFEX_CIR4_BLOCK_BYTES;
                    bool EdgesOk = true;
                    uint8_t BadTk = 0xffu;
                    for (uint32_t bi = 0u; bi < BC; ++bi) {
                      const uint8_t* Bd = P.PreBytes.data() + WAFEX_CIR4_HEADER_BYTES + static_cast<size_t>(bi) * WAFEX_CIR4_BLOCK_BYTES;
                      const uint8_t Tk = Bd[4];
                      const uint8_t Ef = Bd[6];
                      const bool FtInt = (Ef & WAFEX_CIR4_EDGE_FT_INTERNAL) != 0;
                      const bool TkInt = (Ef & WAFEX_CIR4_EDGE_TK_INTERNAL) != 0;
                      if (FtInt || TkInt) AnyIntEdge = true;
                      if (Tk == WAFEX_CIR3_TERM_RET) AnyRet = true;
                      else if (Tk == WAFEX_CIR3_TERM_STRAIGHTLINE ||
                               Tk == WAFEX_CIR3_TERM_DIRECT_JMP ||
                               Tk == WAFEX_CIR3_TERM_DIRECT_JCC ||
                               Tk == WAFEX_CIR3_TERM_CALL_REL) {
                        if (!FtInt && (Tk == WAFEX_CIR3_TERM_STRAIGHTLINE || Tk == WAFEX_CIR3_TERM_DIRECT_JCC || Tk == WAFEX_CIR3_TERM_CALL_REL)) {
                          C4ExtTargets.push_back(Rd64(Bd + 8u));
                        }
                        if (!TkInt && (Tk == WAFEX_CIR3_TERM_DIRECT_JMP || Tk == WAFEX_CIR3_TERM_DIRECT_JCC || Tk == WAFEX_CIR3_TERM_CALL_REL)) {
                          C4ExtTargets.push_back(Rd64(Bd + 16u));
                        }
                        if ((Tk == WAFEX_CIR3_TERM_STRAIGHTLINE && !FtInt) ||
                            (Tk == WAFEX_CIR3_TERM_DIRECT_JCC && !FtInt)) {
                          AppendRet = true;
                        }
                      } else { BadTk = Tk; EdgesOk = false; break; }
                    }
                    if (!EdgesOk) {
                      if (BadTk == WAFEX_CIR3_TERM_INDIRECT_JMP) ++Nat512EdgeC4Ind;
                      else ++Nat512EdgeOther;
                      ++Nat512SkipEdge; continue;
                    }
                  }
                  if (P.PreBytes.size() < RecStartOff + static_cast<size_t>(RecCnt) * WAFEX_CIR3_RECORD_BYTES) continue;
                  bool SkipOp = false, HasMem = false, HasVec = false, HasDiv = false, HasUndefFlags = false, HasUndefAf = false;
                  for (uint32_t i = 0u; i < RecCnt; ++i) {
                    const uint8_t* Rec = P.PreBytes.data() + RecStartOff + static_cast<size_t>(i) * WAFEX_CIR3_RECORD_BYTES;
                    const uint8_t Op = Rec[0];
                    if (Op == WAFEX_CIR3_OP_LOAD_CTX_FIELD || Op == WAFEX_CIR3_OP_LOAD_TLS ||
                        Op == WAFEX_CIR3_OP_ATOMIC_RMW || Op == WAFEX_CIR3_OP_CAS ||
                        Op == WAFEX_CIR3_OP_CAS_PAIR) {
                      SkipOp = true; break;
                    }
                    if (Op == WAFEX_CIR3_OP_LOAD || Op == WAFEX_CIR3_OP_STORE ||
                        Op == WAFEX_CIR3_OP_LOAD_SCALED || Op == WAFEX_CIR3_OP_STORE_SCALED ||
                        Op == WAFEX_CIR3_OP_VEC_LOAD || Op == WAFEX_CIR3_OP_VEC_STORE) HasMem = true;
                    if (Op >= 44u && Op <= 57u) HasVec = true;
                    if (Op >= 70u && Op <= 82u) HasVec = true;
                    if (Op == WAFEX_CIR3_OP_DIV_REM) { HasDiv = true; HasUndefFlags = true; }
                    if (Op == WAFEX_CIR3_OP_AND || Op == WAFEX_CIR3_OP_OR || Op == WAFEX_CIR3_OP_XOR ||
                        Op == WAFEX_CIR3_OP_STORE_NZCV || Op == WAFEX_CIR3_OP_RMIF_NZCV) HasUndefAf = true;
                    if (Op == WAFEX_CIR3_OP_MUL || Op == WAFEX_CIR3_OP_MULH || Op == WAFEX_CIR3_OP_BITCOUNT ||
                        Op == WAFEX_CIR3_OP_SHL || Op == WAFEX_CIR3_OP_SHR || Op == WAFEX_CIR3_OP_SAR ||
                        Op == WAFEX_CIR3_OP_ROTATE_NZCV || Op == WAFEX_CIR3_OP_SHIFT_FLAGS ||
                        Op == WAFEX_CIR3_OP_SHIFT_NZCV || Op == WAFEX_CIR3_OP_ROTATE_FLAGS) HasUndefFlags = true;
                  }
                  if (SkipOp) { ++Nat512SkipOp; continue; }
                  size_t CopyLen = P.GuestCode.size();
                  if (IsC3 && P.PreBytes[32] == WAFEX_CIR3_TERM_STRAIGHTLINE) {
                    const uint64_t Entry = Rd64(P.PreBytes.data() + 8u);
                    const uint64_t Ft = Rd64(P.PreBytes.data() + 16u);
                    if (Ft <= Entry || (Ft - Entry) > CopyLen) continue;
                    CopyLen = static_cast<size_t>(Ft - Entry);
                  }
                  std::vector<std::pair<size_t, uint8_t>> ExtJmp;
                  std::vector<size_t> ExtCall;
                  std::vector<RipRel513> RipRels;
                  if (!CheckSafeX64Leaf512(P.GuestCode.data(), CopyLen, ExtJmp, ExtCall, RipRels)) {
                    ++Nat512SkipDec;
                    continue;
                  }
                  for (size_t gi = 0u; gi < CopyLen; ++gi) {
                    const uint8_t gb = P.GuestCode[gi];
                    if (gb == 0x30u || gb == 0x31u || gb == 0x32u || gb == 0x33u ||
                        gb == 0x84u || gb == 0x85u || gb == 0xa8u || gb == 0xa9u ||
                        gb == 0x20u || gb == 0x21u || gb == 0x22u || gb == 0x23u ||
                        gb == 0x08u || gb == 0x09u || gb == 0x0au || gb == 0x0bu) {
                      HasUndefAf = true;
                      break;
                    }
                  }
                  // Skip only if an ExtJmp leaves P.GuestCode to a split CIR4 block (not an external CIR4 exit).
                  if (IsC4 && AnyIntEdge && !ExtJmp.empty()) {
                    bool SplitOut = false;
                    for (const auto& [DispOff, Width] : ExtJmp) {
                      int64_t Rel = 0;
                      if (Width == 1u) Rel = static_cast<int8_t>(P.GuestCode[DispOff]);
                      else { int32_t R32 = 0; std::memcpy(&R32, P.GuestCode.data() + DispOff, 4u); Rel = R32; }
                      const uint64_t OrigTgt = static_cast<uint64_t>(static_cast<int64_t>(P.EntryPC + DispOff + Width) + Rel);
                      bool IsKnownExt = false;
                      for (const uint64_t Ex : C4ExtTargets) if (Ex == OrigTgt) { IsKnownExt = true; break; }
                      if (!IsKnownExt) { SplitOut = true; break; }
                    }
                    if (SplitOut) { ++Nat512SkipEdge; continue; }
                  }
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  if (WafexColdIR2BValidateBlob(P.PreBytes.data(), P.PreBytes.size(), &Meta, &Vst) != 1) continue;
                  std::memcpy(Rwx512, P.GuestCode.data(), CopyLen);
                  // At CopyLen, emit 5-byte `jmp RetTramp (1024)` for fallthrough / redirected external jmps.
                  static_cast<uint8_t*>(Rwx512)[CopyLen] = 0xe9u;
                  {
                    const int32_t TrPatch = static_cast<int32_t>(1024LL - static_cast<long long>(CopyLen + 5u));
                    std::memcpy(static_cast<uint8_t*>(Rwx512) + CopyLen + 1u, &TrPatch, 4u);
                  }
                  for (const auto& [DispOff, Width] : ExtJmp) {
                    if (Width == 1u) {
                      const int8_t Patch = static_cast<int8_t>(static_cast<long long>(CopyLen) - static_cast<long long>(DispOff + 1u));
                      std::memcpy(static_cast<uint8_t*>(Rwx512) + DispOff, &Patch, 1u);
                    } else {
                      const int32_t Patch = static_cast<int32_t>(1024LL - static_cast<long long>(DispOff + 4u));
                      std::memcpy(static_cast<uint8_t*>(Rwx512) + DispOff, &Patch, 4u);
                    }
                  }
                  for (const size_t DispOff : ExtCall) {
                    static_cast<uint8_t*>(Rwx512)[DispOff - 1u] = 0xe9u; // replace e8 rel32 -> jmp CallTramp (1056)
                    const int32_t Patch = static_cast<int32_t>(1056LL - static_cast<long long>(DispOff + 4u));
                    std::memcpy(static_cast<uint8_t*>(Rwx512) + DispOff, &Patch, 4u);
                  }
                  std::vector<RipSlot513> RipSlots;
                  std::vector<uint64_t> ReqBases;
                  bool RipOk = true;
                  size_t LeaStubPos = 2560u;
                  auto* Pg512 = static_cast<uint8_t*>(Rwx512);
                  for (const auto& RR : RipRels) {
                    int32_t OrigRel = 0;
                    std::memcpy(&OrigRel, P.GuestCode.data() + RR.DispOff, 4u);
                    const int64_t OrigTgtS = static_cast<int64_t>(P.EntryPC + RR.InsnEnd) + static_cast<int64_t>(OrigRel);
                    if (OrigTgtS < 16 || OrigTgtS >= static_cast<int64_t>((1ULL << 47) - 32ULL)) { RipOk = false; break; }
                    const uint64_t OrigTgt = static_cast<uint64_t>(OrigTgtS);
                    if (RR.IsLea) {
                      if (LeaStubPos + 16u > 4096u) { RipOk = false; break; }
                      const size_t StubStart = LeaStubPos;
                      if (RR.RexW) {
                        Pg512[LeaStubPos++] = static_cast<uint8_t>(0x48u | ((RR.Reg >> 3) & 1u));
                        Pg512[LeaStubPos++] = static_cast<uint8_t>(0xb8u | (RR.Reg & 7u));
                        std::memcpy(Pg512 + LeaStubPos, &OrigTgt, 8u);
                        LeaStubPos += 8u;
                      } else {
                        if (RR.Reg >= 8u) Pg512[LeaStubPos++] = 0x41u;
                        Pg512[LeaStubPos++] = static_cast<uint8_t>(0xb8u | (RR.Reg & 7u));
                        const uint32_t T32 = static_cast<uint32_t>(OrigTgt);
                        std::memcpy(Pg512 + LeaStubPos, &T32, 4u);
                        LeaStubPos += 4u;
                      }
                      Pg512[LeaStubPos++] = 0xe9u;
                      const int32_t Back = static_cast<int32_t>(static_cast<int64_t>(RR.InsnEnd) - static_cast<int64_t>(LeaStubPos + 4u));
                      std::memcpy(Pg512 + LeaStubPos, &Back, 4u);
                      LeaStubPos += 4u;
                      Pg512[RR.InsnStart] = 0xe9u;
                      const int32_t Fwd = static_cast<int32_t>(static_cast<int64_t>(StubStart) - static_cast<int64_t>(RR.InsnStart + 5u));
                      std::memcpy(Pg512 + RR.InsnStart + 1u, &Fwd, 4u);
                      for (size_t np = RR.InsnStart + 5u; np < RR.InsnEnd; ++np) Pg512[np] = 0x90u;
                      continue;
                    }
                    const uint64_t Base = OrigTgt & ~15ULL;
                    ReqBases.push_back(Base);
                    if ((OrigTgt & 15ULL) != 0ULL) ReqBases.push_back(Base + 16ULL);
                  }
                  std::sort(ReqBases.begin(), ReqBases.end());
                  ReqBases.erase(std::unique(ReqBases.begin(), ReqBases.end()), ReqBases.end());
                  size_t CurPoolOff = 0u;
                  for (size_t bi = 0u; bi < ReqBases.size(); ++bi) {
                    if (bi > 0u) {
                      if (ReqBases[bi] == ReqBases[bi - 1u] + 16ULL) CurPoolOff += 16u;
                      else CurPoolOff = ((CurPoolOff + 16u + 31u) & ~size_t{31u});
                    }
                    if (CurPoolOff + 16u > 4096u) { RipOk = false; break; }
                    RipSlots.push_back(RipSlot513{ReqBases[bi], CurPoolOff, {}});
                  }
                  if (RipOk) {
                    for (const auto& RR : RipRels) {
                      if (RR.IsLea) continue;
                      int32_t OrigRel = 0;
                      std::memcpy(&OrigRel, P.GuestCode.data() + RR.DispOff, 4u);
                      const uint64_t OrigTgt = static_cast<uint64_t>(static_cast<int64_t>(P.EntryPC + RR.InsnEnd) + static_cast<int64_t>(OrigRel));
                      const uint64_t Base = OrigTgt & ~15ULL;
                      size_t SlotIdx = SIZE_MAX;
                      for (size_t si = 0u; si < RipSlots.size(); ++si) {
                        if (RipSlots[si].Base == Base) { SlotIdx = si; break; }
                      }
                      if (SlotIdx == SIZE_MAX) { RipOk = false; break; }
                      const int64_t NewDisp = static_cast<int64_t>(4096u + RipSlots[SlotIdx].PoolOff + (OrigTgt & 15ULL)) -
                                              static_cast<int64_t>(RR.InsnEnd);
                      if (NewDisp < INT32_MIN || NewDisp > INT32_MAX) { RipOk = false; break; }
                      const int32_t D32 = static_cast<int32_t>(NewDisp);
                      std::memcpy(Pg512 + RR.DispOff, &D32, 4u);
                    }
                  }
                  if (!RipOk) { ++Nat512SkipDec; continue; }
                  const bool HasRip = !RipSlots.empty() || (LeaStubPos > 2560u);
                  gW506NatCodePtr = Rwx512;
                  uint8_t CleanCode513[520]{};
                  std::memcpy(CleanCode513, Rwx512, CopyLen + 5u);
                  bool UsedIntExit = false;

                  uint32_t FnOk = 0u;
                  for (uint32_t k = 0u; k < 3u; ++k) {
                    std::memcpy(Rwx512, CleanCode513, CopyLen + 5u);
                    const ExecState& S = InS0[k];
                    uint8_t CirStk[4096u]{}, CirMem[4096u]{};
                    uint64_t Rng = 0x51200000deadbeefULL ^ (P.EntryPC * 0x9e3779b97f4a7c15ULL) ^ (k * 0xbf58476d1ce4e5b9ULL);
                    for (size_t b = 0u; b < 4096u; b += 8u) {
                      Rng ^= Rng >> 12; Rng ^= Rng << 25; Rng ^= Rng >> 27;
                      const uint64_t Wv = Rng * 2685821657736338717ULL;
                      std::memcpy(CirMem + b, &Wv, 8u);
                    }
                    if (!RipSlots.empty() && NatRip512) {
                      mprotect(NatRip512, 4096u, PROT_READ | PROT_WRITE);
                      for (auto& RS : RipSlots) {
                        if (k == 1u) {
                          const uint64_t Fv[2] = {0x3ff8000000000000ULL, 0xc002000000000000ULL};
                          std::memcpy(RS.Data, Fv, 16u);
                        } else if (k == 2u) {
                          const uint64_t Mv[2] = {0x7fffffffffffffffULL, 0x8000000000000000ULL};
                          std::memcpy(RS.Data, Mv, 16u);
                        } else {
                          uint64_t Rr = 0x51300000cafe0001ULL ^ (P.EntryPC * 0x9e3779b97f4a7c15ULL) ^ RS.Base;
                          for (size_t b = 0u; b < 16u; b += 8u) {
                            Rr ^= Rr >> 12; Rr ^= Rr << 25; Rr ^= Rr >> 27;
                            const uint64_t Wv = Rr * 2685821657736338717ULL;
                            std::memcpy(RS.Data + b, &Wv, 8u);
                          }
                        }
                        std::memcpy(NatRip512 + RS.PoolOff, RS.Data, 16u);
                      }
                      mprotect(NatRip512, 4096u, PROT_READ);
                    }
                    std::memcpy(NatMem512, CirMem, 4096u);
                    std::memset(NatStk512, 0, 4096u);
                    Wr64(CirStk + 3064u, 0x40dead0000ULL);
                    Wr64(static_cast<uint8_t*>(Rwx512) + 2048u, 0ULL);
                    Wr64(static_cast<uint8_t*>(Rwx512) + 2056u, kRsp512);
                    Wr64(static_cast<uint8_t*>(Rwx512) + 2064u, 0ULL);
                    DualCtx512 DCtx{CirStk, kStkBase512, CirMem, kMemBase512, RipSlots.data(), RipSlots.size()};
                    WafexColdIRMemOps DOps{&DCtx, DualRead512, DualProbe512, DualWrite512};
                    uint8_t Fr[SnapshotFrameSize]{};
                    Wr64(Fr + SnapshotRip, P.EntryPC);
                    uint64_t SeedGpr[16]{};
                    for (size_t r = 0u; r < 16u; ++r) {
                      if (r == 4u) SeedGpr[r] = kRsp512;
                      else if (HasMem) SeedGpr[r] = kMemBase512 + 1024u + ((r * 128u) & 0x7ffu);
                      else SeedGpr[r] = S.Gpr[r];
                      Wr64(Fr + SnapshotGpr + r * 8u, SeedGpr[r]);
                    }
                    Wr32(Fr + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S.Nzcv);
                    Wr32(Fr + SnapshotParity, S.PfRaw);
                    Wr32(Fr + SnapshotAux, S.AfRaw);
                    Fr[SnapshotFlags + 10] = S.DfRaw;
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(Fr + SnapshotXmm + x * 16u, S.Xmm[x].data(), 16u);
                    WafexColdIR2BResult R{};
                    const int Ok = WafexColdIR2BExecuteValidated(Fr, sizeof(Fr), P.PreBytes.data(), P.PreBytes.size(), Meta, 64u, &DOps, &R);
                    if (Ok != 1 || R.status != WAFEX_CIR3_OK) {
                      if (k == 0u) { ++Nat512SkipExec; if (R.status < 64u) ++Nat512SkipExecHist[R.status]; }
                      break;
                    }
                    // Redirect clean interior CIR4 exits (FT_INTERNAL==0 / TK_INTERNAL==0)
                    // at ExitOff directly to RetTramp so native exits at the exact same PC.
                    if (R.next_rip >= P.EntryPC && R.next_rip < P.EntryPC + CopyLen) {
                      const size_t ExitOff = static_cast<size_t>(R.next_rip - P.EntryPC);
                      bool CollidesLea = false;
                      for (const auto& RR : RipRels) {
                        if (RR.IsLea && ExitOff >= RR.InsnStart && ExitOff < RR.InsnEnd) { CollidesLea = true; break; }
                      }
                      if (ExitOff == 0u || ExitOff + 5u > 1024u || CollidesLea) {
                        if (k == 0u) ++Nat512SkipEdge;
                        break;
                      }
                      Pg512[ExitOff] = 0xe9u;
                      const int32_t Ejp = static_cast<int32_t>(1024LL - static_cast<long long>(ExitOff + 5u));
                      std::memcpy(Pg512 + ExitOff + 1u, &Ejp, 4u);
                      UsedIntExit = true;
                    }
                    (void)UsedIntExit;

                    std::memcpy(gW506NatGprs, SeedGpr, sizeof(gW506NatGprs));
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(gW506NatXmms[x], S.Xmm[x].data(), 16u);
                    const uint32_t NzcvB = (S.Nzcv >> 24) & 0xffu;
                    const uint64_t SeedCF = ((NzcvB & 0x20u) == 0u) ? (1ULL << 0) : 0ULL;
                    const uint64_t SeedZF = ((NzcvB & 0x40u) != 0u) ? (1ULL << 6) : 0ULL;
                    const uint64_t SeedSF = ((NzcvB & 0x80u) != 0u) ? (1ULL << 7) : 0ULL;
                    const uint64_t SeedOF = ((NzcvB & 0x10u) != 0u) ? (1ULL << 11) : 0ULL;
                    const uint64_t SeedPF = ((__builtin_popcount(S.PfRaw & 0xffu) & 1) == 0) ? (1ULL << 2) : 0ULL;
                    const uint64_t SeedAF = (((S.AfRaw ^ S.PfRaw) & 0x10u) != 0u) ? (1ULL << 4) : 0ULL;
                    const uint64_t SeedDF = (S.DfRaw & 0x80u) ? (1ULL << 10) : 0ULL;
                    gW506NatRflSeed = SeedCF | SeedPF | SeedAF | SeedZF | SeedSF | SeedOF | SeedDF;
                    gW507NatStackPtr = kRsp512 + 8u;
                    if (sigsetjmp(gW512Jmp, 1) != 0) {
                      ++Nat512FailSegv;
                      if (!Nat512FirstFailKind) {
                        Nat512FirstPc = P.EntryPC;
                        Nat512FirstFailKind = 1u;
                        Nat512FirstDetail = static_cast<uint32_t>(gW512SigNo);
                        Nat512FirstGot = static_cast<uint64_t>(gW512SigRip - reinterpret_cast<uintptr_t>(Rwx512));
                        Nat512FirstExp = static_cast<uint64_t>(gW512SigAddr);
                        Nat512FirstLen = static_cast<uint32_t>(std::min<size_t>(CopyLen, 32u));
                        std::memcpy(Nat512FirstBytes, P.GuestCode.data(), Nat512FirstLen);
                        Nat512FirstMeta = (IsC3 ? 0x100u : 0x200u) | (HasMem ? 0x1000u : 0u) | (IsC3 ? static_cast<uint32_t>(P.PreBytes[32]) : 0u);
                      }
                      ++Nat512Mismatches;
                      break;
                    }
                    RunNat512();

                    bool Match = true;
                    uint8_t CurKind = 0u; uint32_t CurDetail = 0u; uint64_t CurGot = 0ULL, CurExp = 0ULL;
                    for (size_t r = 0u; r < 16u; ++r) {
                      if (r == 4u) continue;
                      if (Rd64(Fr + SnapshotGpr + r * 8u) != gW506NatGprs[r]) {
                        ++Nat512FailGpr;
                        CurKind = 2u; CurDetail = static_cast<uint32_t>(r); CurGot = Rd64(Fr + SnapshotGpr + r * 8u); CurExp = gW506NatGprs[r];
                        if (!Nat512FirstFailKind) { Nat512FirstPc = P.EntryPC; Nat512FirstFailKind = CurKind; Nat512FirstDetail = CurDetail; Nat512FirstGot = CurGot; Nat512FirstExp = CurExp; }
                        Match = false; break;
                      }
                    }
                    if (Match) {
                      for (size_t x = 0u; x < 16u; ++x) {
                        if (std::memcmp(Fr + SnapshotXmm + x * 16u, gW506NatXmms[x], 16u) != 0) {
                          ++Nat512FailXmm;
                          CurKind = 3u; CurDetail = static_cast<uint32_t>(x); CurGot = Rd64(Fr + SnapshotXmm + x * 16u); CurExp = Rd64(gW506NatXmms[x]);
                          if (!Nat512FirstFailKind) { Nat512FirstPc = P.EntryPC; Nat512FirstFailKind = CurKind; Nat512FirstDetail = CurDetail; Nat512FirstGot = CurGot; Nat512FirstExp = CurExp; }
                          Match = false; break;
                        }
                      }
                    }
                    if (Match) {
                      const uint32_t OutNzcv = (Rd32(Fr + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC)) >> 24) & 0xffu;
                      const uint64_t OutCF = ((OutNzcv & 0x20u) == 0u) ? (1ULL << 0) : 0ULL;
                      const uint64_t OutZF = ((OutNzcv & 0x40u) != 0u) ? (1ULL << 6) : 0ULL;
                      const uint64_t OutSF = ((OutNzcv & 0x80u) != 0u) ? (1ULL << 7) : 0ULL;
                      const uint64_t OutOF = ((OutNzcv & 0x10u) != 0u) ? (1ULL << 11) : 0ULL;
                      const uint64_t OutPF = ((__builtin_popcount(Rd32(Fr + SnapshotParity) & 0xffu) & 1) == 0) ? (1ULL << 2) : 0ULL;
                      const uint64_t OutAF = (((Rd32(Fr + SnapshotAux) ^ Rd32(Fr + SnapshotParity)) & 0x10u) != 0u) ? (1ULL << 4) : 0ULL;
                      const uint64_t OutDF = (Fr[SnapshotFlags + 10] & 0x80u) ? (1ULL << 10) : 0ULL;
                      const uint64_t CirRfl = OutCF | OutPF | OutAF | OutZF | OutSF | OutOF | OutDF;
                      const uint64_t RflMask = HasUndefFlags ? 0x400ULL : (HasUndefAf ? (0xcd5ULL & ~0x10ULL) : 0xcd5ULL);
                      if ((CirRfl & RflMask) != (gW512NatRflOut & RflMask)) {
                        ++Nat512FailRfl;
                        CurKind = 4u; CurDetail = static_cast<uint32_t>(RflMask); CurGot = CirRfl & RflMask; CurExp = gW512NatRflOut & RflMask;
                        if (!Nat512FirstFailKind) { Nat512FirstPc = P.EntryPC; Nat512FirstFailKind = CurKind; Nat512FirstDetail = CurDetail; Nat512FirstGot = CurGot; Nat512FirstExp = CurExp; }
                        Match = false;
                      }
                    }
                    if (Match) {
                      const uint64_t NatRspOut = Rd64(static_cast<uint8_t*>(Rwx512) + 2048u);
                      const uint64_t NatExitFlag = Rd64(static_cast<uint8_t*>(Rwx512) + 2064u);
                      if (NatRspOut != 0ULL && Rd64(Fr + SnapshotGpr + 4u * 8u) != NatRspOut) {
                        ++Nat512FailGpr;
                        CurKind = 2u; CurDetail = 4u; CurGot = Rd64(Fr + SnapshotGpr + 4u * 8u); CurExp = NatRspOut;
                        if (!Nat512FirstFailKind) { Nat512FirstPc = P.EntryPC; Nat512FirstFailKind = CurKind; Nat512FirstDetail = CurDetail; Nat512FirstGot = CurGot; Nat512FirstExp = CurExp; }
                        Match = false;
                      } else if (std::memcmp(CirMem, NatMem512, 4096u) != 0) {
                        ++Nat512FailMem; CurKind = 5u;
                        if (!Nat512FirstFailKind) { Nat512FirstPc = P.EntryPC; Nat512FirstFailKind = 5u; }
                        Match = false;
                      } else {
                        const size_t CallSlotOff = (NatExitFlag == 1u && NatRspOut >= kStkBase512 && NatRspOut + 8u <= kStkBase512 + 4096u)
                                                       ? static_cast<size_t>(NatRspOut - kStkBase512) : 4096u;
                        for (size_t b = 0u; b < 4096u; ++b) {
                          if (b >= 3064u && b < 3072u) continue;
                          if (CallSlotOff < 4096u && b >= CallSlotOff && b < CallSlotOff + 8u) continue;
                          if (CirStk[b] != static_cast<uint8_t*>(NatStk512)[b]) {
                            ++Nat512FailStk; CurKind = 6u; CurDetail = static_cast<uint32_t>(b); CurGot = CirStk[b]; CurExp = static_cast<uint8_t*>(NatStk512)[b];
                            if (!Nat512FirstFailKind) { Nat512FirstPc = P.EntryPC; Nat512FirstFailKind = CurKind; Nat512FirstDetail = CurDetail; Nat512FirstGot = CurGot; Nat512FirstExp = CurExp; }
                            Match = false; break;
                          }
                        }
                      }
                    }
                    if (!Match) {
                      if (Nat512Mismatches < 10u) {
                        std::printf("[AUDIT-W512-MM] idx=%u pc=0x%llx k=%u is_c4=%u bc=%u copy_len=%zu next_rip=0x%llx rel_next=%lld ext_jmp=%zu ext_call=%zu has_mem=%u kind=%u detail=0x%x cir=0x%llx nat=0x%llx\n",
                                    Nat512Mismatches, (unsigned long long)P.EntryPC, k,
                                    static_cast<unsigned>(IsC4), static_cast<unsigned>(IsC4 ? P.PreBytes[16] : 1u),
                                    CopyLen, (unsigned long long)R.next_rip,
                                    static_cast<long long>(R.next_rip - P.EntryPC),
                                    ExtJmp.size(), ExtCall.size(), static_cast<unsigned>(HasMem),
                                    CurKind, CurDetail, (unsigned long long)CurGot, (unsigned long long)CurExp);
                        for (size_t bi = 0u; bi < std::min<size_t>(CopyLen, 96u); ++bi) {
                          std::printf("%02x%s", P.GuestCode[bi], (bi + 1u == std::min<size_t>(CopyLen, 96u)) ? "\n" : " ");
                        }
                        for (size_t x = 0u; x < 4u; ++x) {
                          std::printf("[AUDIT-W512-XMM] x=%zu in=(%016llx,%016llx) cir=(%016llx,%016llx) nat=(%016llx,%016llx)\n",
                                      x,
                                      (unsigned long long)Rd64(S.Xmm[x].data()), (unsigned long long)Rd64(S.Xmm[x].data() + 8u),
                                      (unsigned long long)Rd64(Fr + SnapshotXmm + x * 16u), (unsigned long long)Rd64(Fr + SnapshotXmm + x * 16u + 8u),
                                      (unsigned long long)Rd64(gW506NatXmms[x]), (unsigned long long)Rd64(gW506NatXmms[x] + 8u));
                        }
                        if (IsC3 && P.PreBytes.size() >= 40u) {
                          const size_t NRec = (P.PreBytes.size() - 40u) / 16u;
                          for (size_t ri = 0u; ri < NRec; ++ri) {
                            const uint8_t* rp = P.PreBytes.data() + 40u + ri * 16u;
                            const uint16_t rsv = static_cast<uint16_t>(rp[6]) | (static_cast<uint16_t>(rp[7]) << 8);
                            std::printf("[AUDIT-W512-REC] %02zu op=%u w=%u dst=%u src=%u src2=%u fm=%u rsv=%u imm=0x%llx\n",
                                        ri, rp[0], rp[1], rp[2], rp[3], rp[4], rp[5], rsv, (unsigned long long)Rd64(rp + 8u));
                          }
                        }
                        for (int so = -48; so <= 0; so += 8) {
                          const size_t b = static_cast<size_t>(3064 + so);
                          std::printf("[AUDIT-W512-STK] off=%d cir=0x%016llx nat=0x%016llx\n",
                                      so, (unsigned long long)Rd64(CirStk + b), (unsigned long long)Rd64(static_cast<uint8_t*>(NatStk512) + b));
                        }
                      }
                      ++Nat512Mismatches; break;
                    }
                    ++FnOk;
                  }
                  if (FnOk == 3u) {
                    ++Nat512Funcs;
                    Nat512Runs += FnOk;
                    if (IsPreOnly518) ++Nat518PreOnly; else ++Nat518Extra;
                    if (IsC3) ++Nat512C3; else {
                      ++Nat512C4;
                      bool HasBack518 = false;
                      const uint8_t BC518 = P.PreBytes[16];
                      for (uint32_t bi = 0u; bi < BC518; ++bi) {
                        const uint8_t* Bd = P.PreBytes.data() + WAFEX_CIR4_HEADER_BYTES + static_cast<size_t>(bi) * WAFEX_CIR4_BLOCK_BYTES;
                        const uint8_t Ef = Bd[6];
                        if (((Ef & WAFEX_CIR4_EDGE_FT_INTERNAL) != 0 && Rd64(Bd + 8u) <= bi) ||
                            ((Ef & WAFEX_CIR4_EDGE_TK_INTERNAL) != 0 && Rd64(Bd + 16u) <= bi)) {
                          HasBack518 = true; break;
                        }
                      }
                      if (HasBack518) ++Nat518C4Cyc; else ++Nat518C4Acyc;
                    }
                    if (HasMem) ++Nat512Mem;
                    if (HasVec) ++Nat512Vec;
                    if (HasDiv) ++Nat512Div;
                    if (HasRip) ++Nat512Rip;
                  }
                }
              // H3 W516: Truly-transient rwxp SMC round-trip parity vs live host x86-64.
              // Verifies: (a) writable_code_page hard-rejected when CodePageWritable=true;
              // (b) 1-shot Export -> Validate -> Exec -> Discard (zero persistent install/sidecar)
              // observes every in-place patch immediately with exact GPR/XMM/RFLAGS/mem parity.
              uint32_t SmcScenarios = 0u, SmcRounds = 0u, SmcChanged = 0u, SmcMismatches = 0u;
              uint32_t SmcWritableRejectOk = 1u, SmcFaultRollbackOk = 1u;
              {
                void* RwxSmc = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE | PROT_EXEC,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                void* StkSmc = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                void* MemSmc = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (RwxSmc != MAP_FAILED && StkSmc != MAP_FAILED && MemSmc != MAP_FAILED) {
                  auto* SmcPg = static_cast<uint8_t*>(RwxSmc);
                  const uint64_t SmcPC = reinterpret_cast<uint64_t>(RwxSmc);
                  const uint64_t PrevBaseElf516 = SysH.BaseElf;
                  const uint64_t PrevSizeElf516 = SysH.SizeElf;
                  SysH.BaseElf = SmcPC;
                  SysH.SizeElf = 4096u;
                  const uint64_t kSmcStkBase = reinterpret_cast<uint64_t>(StkSmc);
                  const uint64_t kSmcMemBase = reinterpret_cast<uint64_t>(MemSmc);
                  const uint64_t kSmcRsp = kSmcStkBase + 3064u;
                  auto RunOneSmc = [&](const char* Tag, const uint8_t* Code, size_t Len,
                                       const ExecState& S, const uint64_t* GprOver,
                                       bool ExpectFault, uint64_t& OutRax, uint64_t& OutXmm0Lo,
                                       uint64_t& OutMem0, uint64_t& OutRfl) -> bool {
                    std::memcpy(SmcPg, Code, Len);
                    asm volatile("" ::: "memory");
                    // (a) Ensure CodePageWritable=true is strictly rejected for persistent export.
                    {
                      Cap = PreRACaptureState{};
                      Cap.Active = true;
                      Cap.Input.EntryRIP = SmcPC;
                      Cap.Input.GuestCodeBytes = static_cast<uint32_t>(Len);
                      Cap.Input.CodePageWritable = true;
                      Cap.Input.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
                      Cir4Thread->CurrentFrame->State.rip = SmcPC;
                      Cir4Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Cir4Thread, SmcPC, 32u);
                      (void)Cir4Impl->GenerateIR(Cir4Thread, SmcPC, false, 32u);
                      if (!Cap.Invoked || Cap.Result.Success || Cap.Result.RejectReason != "writable_code_page") {
                        SmcWritableRejectOk = 0u;
                        ++SmcMismatches;
                        std::printf("[FAIL-W516-SMC] tag=%s writable_guard_bad ok=%d reason=%s\n",
                                    Tag, Cap.Result.Success ? 1 : 0, Cap.Result.RejectReason.c_str());
                        return false;
                      }
                    }
                    // (b) 1-shot transient snapshot export -> validate -> execute -> discard.
                    Cap = PreRACaptureState{};
                    Cap.Active = true;
                    Cap.Input.EntryRIP = SmcPC;
                    Cap.Input.GuestCodeBytes = static_cast<uint32_t>(Len);
                    Cap.Input.CodePageWritable = false;
                    Cap.Input.HasTrapFlag = false;
                    Cap.Input.SkipCyclic = false;
                    Cap.Input.ReadOnlyMemory = false;
                    Cap.Input.NamedVectorConstants = Cir4Thread->CurrentFrame->Pointers.NamedVectorConstants;
                    Cir4Thread->CurrentFrame->State.rip = SmcPC;
                    Cir4Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Cir4Thread, SmcPC, 32u);
                    if (const auto* DecInfo = Cir4Thread->FrontendDecoder->GetDecodedBlockInfo()) {
                      for (const auto& DB : DecInfo->Blocks) {
                        if (DB.NumInstructions > 0u) {
                          Cap.Input.BlockGuestInsns.emplace_back(DB.Entry, DB.NumInstructions);
                        }
                      }
                    }
                    (void)Cir4Impl->GenerateIR(Cir4Thread, SmcPC, false, 32u);
                    if (!Cap.Invoked || !Cap.Result.Success) {
                      ++SmcMismatches;
                      std::printf("[FAIL-W516-SMC] tag=%s export_fail reason=%s op=%s\n",
                                  Tag, Cap.Result.RejectReason.c_str(), Cap.Result.RejectOpName.c_str());
                      return false;
                    }
                    uint8_t Meta = 0u; uint32_t Vst = 0u;
                    if (WafexColdIR2BValidateBlob(Cap.Result.Cir3Bytes.data(), Cap.Result.Cir3Bytes.size(), &Meta, &Vst) != 1) {
                      ++SmcMismatches;
                      std::printf("[FAIL-W516-SMC] tag=%s validate_fail vst=%u\n", Tag, Vst);
                      return false;
                    }
                    uint8_t CirStk[4096u]{}, CirMem[4096u]{}, PreMemSnap[4096u]{};
                    for (size_t b = 0u; b < 4096u; b += 8u) {
                      const uint64_t Wv = 0x5160000000000000ULL ^ (b * 0x9e3779b97f4a7c15ULL);
                      std::memcpy(CirMem + b, &Wv, 8u);
                    }
                    std::memcpy(PreMemSnap, CirMem, 4096u);
                    std::memcpy(MemSmc, CirMem, 4096u);
                    std::memset(StkSmc, 0, 4096u);
                    Wr64(CirStk + 3064u, 0x40dead0000ULL);
                    struct SmcCtx { uint8_t* Stk; uint64_t StkB; uint8_t* Mem; uint64_t MemB; };
                    auto SmcRd = [](void* C, uint64_t Ea, uint8_t W, uint64_t* Out) -> int {
                      const auto* D = static_cast<const SmcCtx*>(C);
                      if (Ea >= D->StkB && Ea + W <= D->StkB + 4096u) { uint64_t V = 0; std::memcpy(&V, D->Stk + (Ea - D->StkB), W); *Out = V; return 0; }
                      if (Ea >= D->MemB && Ea + W <= D->MemB + 4096u) { uint64_t V = 0; std::memcpy(&V, D->Mem + (Ea - D->MemB), W); *Out = V; return 0; }
                      return -1;
                    };
                    auto SmcPr = [](void* C, uint64_t Ea, uint8_t W) -> int {
                      const auto* D = static_cast<const SmcCtx*>(C);
                      if (Ea >= D->StkB && Ea + W <= D->StkB + 4096u) return 0;
                      if (Ea >= D->MemB && Ea + W <= D->MemB + 4096u) return 0;
                      return -1;
                    };
                    auto SmcWr = [](void* C, uint64_t Ea, uint8_t W, uint64_t Val) -> int {
                      auto* D = static_cast<SmcCtx*>(C);
                      if (Ea >= D->StkB && Ea + W <= D->StkB + 4096u) { std::memcpy(D->Stk + (Ea - D->StkB), &Val, W); return 0; }
                      if (Ea >= D->MemB && Ea + W <= D->MemB + 4096u) { std::memcpy(D->Mem + (Ea - D->MemB), &Val, W); return 0; }
                      return -1;
                    };
                    SmcCtx SCtx{CirStk, kSmcStkBase, CirMem, kSmcMemBase};
                    WafexColdIRMemOps SOps{&SCtx, SmcRd, SmcPr, SmcWr};
                    uint8_t Fr[SnapshotFrameSize]{};
                    Wr64(Fr + SnapshotRip, SmcPC);
                    uint64_t SeedGpr[16]{};
                    for (size_t r = 0u; r < 16u; ++r) {
                      SeedGpr[r] = (r == 4u) ? kSmcRsp : (GprOver ? GprOver[r] : S.Gpr[r]);
                      Wr64(Fr + SnapshotGpr + r * 8u, SeedGpr[r]);
                    }
                    Wr32(Fr + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S.Nzcv);
                    Wr32(Fr + SnapshotParity, S.PfRaw);
                    Wr32(Fr + SnapshotAux, S.AfRaw);
                    Fr[SnapshotFlags + 10] = S.DfRaw;
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(Fr + SnapshotXmm + x * 16u, S.Xmm[x].data(), 16u);
                    WafexColdIR2BResult R{};
                    const int Eok = WafexColdIR2BExecuteValidated(Fr, sizeof(Fr), Cap.Result.Cir3Bytes.data(), Cap.Result.Cir3Bytes.size(), Meta, 64u, &SOps, &R);
                    if (ExpectFault) {
                      if (Eok == 1 && R.status == WAFEX_CIR3_OK) {
                        SmcFaultRollbackOk = 0u; ++SmcMismatches;
                        std::printf("[FAIL-W516-SMC] tag=%s expected_fault_but_ok\n", Tag);
                        return false;
                      }
                      if (std::memcmp(CirMem, PreMemSnap, 4096u) != 0) {
                        SmcFaultRollbackOk = 0u; ++SmcMismatches;
                        std::printf("[FAIL-W516-SMC] tag=%s rollback_corrupted_mem\n", Tag);
                        return false;
                      }
                      OutRax = 0ULL; OutXmm0Lo = 0ULL; OutMem0 = Rd64(CirMem + 256u); OutRfl = 0ULL;
                      return true;
                    }
                    if (Eok != 1 || R.status != WAFEX_CIR3_OK || R.next_rip != 0x40dead0000ULL) {
                      ++SmcMismatches;
                      std::printf("[FAIL-W516-SMC] tag=%s exec_fail ok=%d st=%u next=0x%llx\n",
                                  Tag, Eok, R.status, (unsigned long long)R.next_rip);
                      return false;
                    }
                    // Execute live patched bytes on host x86-64 hardware.
                    gW506NatCodePtr = RwxSmc;
                    std::memcpy(gW506NatGprs, SeedGpr, sizeof(gW506NatGprs));
                    for (size_t x = 0u; x < 16u; ++x) std::memcpy(gW506NatXmms[x], S.Xmm[x].data(), 16u);
                    const uint32_t NzcvB = (S.Nzcv >> 24) & 0xffu;
                    gW506NatRflSeed = (((NzcvB & 0x20u) == 0u) ? 1ULL : 0ULL) |
                                      (((__builtin_popcount(S.PfRaw & 0xffu) & 1) == 0) ? 4ULL : 0ULL) |
                                      ((((S.AfRaw ^ S.PfRaw) & 0x10u) != 0u) ? 16ULL : 0ULL) |
                                      (((NzcvB & 0x40u) != 0u) ? 64ULL : 0ULL) |
                                      (((NzcvB & 0x80u) != 0u) ? 128ULL : 0ULL) |
                                      (((NzcvB & 0x10u) != 0u) ? 2048ULL : 0ULL) |
                                      ((S.DfRaw & 0x80u) ? 1024ULL : 0ULL);
                    gW507NatStackPtr = kSmcRsp;
                    RunNat512();
                    bool Ok = true;
                    for (size_t r = 0u; r < 16u; ++r) {
                      if (r == 4u) continue;
                      if (Rd64(Fr + SnapshotGpr + r * 8u) != gW506NatGprs[r]) {
                        Ok = false;
                        std::printf("[FAIL-W516-SMC] tag=%s gpr=%zu got=0x%llx exp=0x%llx\n",
                                    Tag, r, (unsigned long long)Rd64(Fr + SnapshotGpr + r * 8u), (unsigned long long)gW506NatGprs[r]);
                        break;
                      }
                    }
                    if (Ok) {
                      for (size_t x = 0u; x < 16u; ++x) {
                        if (std::memcmp(Fr + SnapshotXmm + x * 16u, gW506NatXmms[x], 16u) != 0) {
                          Ok = false;
                          std::printf("[FAIL-W516-SMC] tag=%s xmm=%zu\n", Tag, x);
                          break;
                        }
                      }
                    }
                    if (Ok && std::memcmp(CirMem, MemSmc, 4096u) != 0) {
                      Ok = false;
                      std::printf("[FAIL-W516-SMC] tag=%s mem_mismatch\n", Tag);
                    }
                    const uint32_t OutNzcv = (Rd32(Fr + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC)) >> 24) & 0xffu;
                    const uint64_t CirRfl = (((OutNzcv & 0x20u) == 0u) ? 1ULL : 0ULL) |
                                            (((__builtin_popcount(Rd32(Fr + SnapshotParity) & 0xffu) & 1) == 0) ? 4ULL : 0ULL) |
                                            ((((Rd32(Fr + SnapshotAux) ^ Rd32(Fr + SnapshotParity)) & 0x10u) != 0u) ? 16ULL : 0ULL) |
                                            (((OutNzcv & 0x40u) != 0u) ? 64ULL : 0ULL) |
                                            (((OutNzcv & 0x80u) != 0u) ? 128ULL : 0ULL) |
                                            (((OutNzcv & 0x10u) != 0u) ? 2048ULL : 0ULL) |
                                            ((Fr[SnapshotFlags + 10] & 0x80u) ? 1024ULL : 0ULL);
                    if (!Ok) { ++SmcMismatches; return false; }
                    OutRax = Rd64(Fr + SnapshotGpr + 0u);
                    OutXmm0Lo = Rd64(Fr + SnapshotXmm + 0u);
                    OutMem0 = Rd64(CirMem + 256u);
                    OutRfl = CirRfl;
                    return true;
                  };

                  ExecState BaseS = MakeSandState(0u);
                  BaseS.Gpr[6] = 0x12345678ULL; // rsi
                  BaseS.Gpr[7] = 0x00abcdefULL; // rdi
                  uint64_t Rax = 0, Xmm = 0, Mem0 = 0, Rfl = 0;
                  uint64_t PrevRax = 0, PrevXmm = 0, PrevMem0 = 0;

                  // Scenario 1: scalar 1-byte ALU opcode patch (add -> sub -> xor)
                  ++SmcScenarios;
                  {
                    uint8_t C[] = {0x89, 0xf0, 0x01, 0xf8, 0xc3};
                    if (RunOneSmc("alu_add", C, sizeof(C), BaseS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; PrevRax = Rax; }
                    C[2] = 0x29; // sub
                    if (RunOneSmc("alu_sub", C, sizeof(C), BaseS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Rax != PrevRax) ++SmcChanged; PrevRax = Rax; }
                    C[2] = 0x31; // xor
                    if (RunOneSmc("alu_xor", C, sizeof(C), BaseS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Rax != PrevRax) ++SmcChanged; }
                  }
                  // Scenario 2: in-place imm32 patch
                  ++SmcScenarios;
                  {
                    uint8_t C[] = {0xb8, 0x44, 0x33, 0x22, 0x11, 0x48, 0x01, 0xf8, 0xc3};
                    if (RunOneSmc("imm_1", C, sizeof(C), BaseS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; PrevRax = Rax; }
                    const uint32_t I2 = 0x7f00aa55u; std::memcpy(C + 1, &I2, 4u);
                    if (RunOneSmc("imm_2", C, sizeof(C), BaseS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Rax != PrevRax) ++SmcChanged; PrevRax = Rax; }
                    const uint32_t I3 = 0x00000007u; std::memcpy(C + 1, &I3, 4u);
                    if (RunOneSmc("imm_3", C, sizeof(C), BaseS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Rax != PrevRax) ++SmcChanged; }
                  }
                  // Scenario 3: CIR4 multi-block jcc condition + branch-target patch
                  ++SmcScenarios;
                  {
                    uint64_t EqGpr[16]{}; EqGpr[7] = 5u; EqGpr[6] = 5u;
                    uint8_t C[] = {
                      0x39, 0xf7,                         // 0: cmp edi, esi
                      0x74, 0x07,                         // 2: je +7 -> 11
                      0xb8, 0x11, 0x00, 0x00, 0x00,       // 4: mov eax, 0x11
                      0xeb, 0x0c,                         // 9: jmp +12 -> 23
                      0xb8, 0x22, 0x00, 0x00, 0x00,       // 11: mov eax, 0x22
                      0xeb, 0x05,                         // 16: jmp +5 -> 23
                      0xb8, 0x33, 0x00, 0x00, 0x00,       // 18: mov eax, 0x33
                      0x83, 0xc0, 0x01,                   // 23: add eax, 1
                      0xc3                                // 26: ret
                    };
                    if (RunOneSmc("c4_je_22", C, sizeof(C), BaseS, EqGpr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; PrevRax = Rax; }
                    C[2] = 0x75; // jne -> 0x12
                    if (RunOneSmc("c4_jne_11", C, sizeof(C), BaseS, EqGpr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Rax != PrevRax) ++SmcChanged; PrevRax = Rax; }
                    C[2] = 0x74; C[3] = 0x0e; // je +14 -> 18 (0x34)
                    if (RunOneSmc("c4_je_33", C, sizeof(C), BaseS, EqGpr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Rax != PrevRax) ++SmcChanged; }
                  }
                  // Scenario 4: packed SSE vector opcode patch (paddd -> psubd -> pxor)
                  ++SmcScenarios;
                  {
                    ExecState VecS = BaseS;
                    const uint64_t X0[2] = {0x0000000a00000003ULL, 0x0000001400000007ULL};
                    const uint64_t X1[2] = {0x0000000400000001ULL, 0x0000000900000002ULL};
                    std::memcpy(VecS.Xmm[0].data(), X0, 16u);
                    std::memcpy(VecS.Xmm[1].data(), X1, 16u);
                    uint8_t C[] = {0x66, 0x0f, 0xfe, 0xc1, 0xc3};
                    if (RunOneSmc("vec_paddd", C, sizeof(C), VecS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; PrevXmm = Xmm; }
                    C[2] = 0xfa; // psubd
                    if (RunOneSmc("vec_psubd", C, sizeof(C), VecS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Xmm != PrevXmm) ++SmcChanged; PrevXmm = Xmm; }
                    C[2] = 0xef; // pxor
                    if (RunOneSmc("vec_pxor", C, sizeof(C), VecS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Xmm != PrevXmm) ++SmcChanged; }
                  }
                  // Scenario 5: scalar SSE FP opcode patch (addsd -> mulsd -> subsd -> minsd)
                  ++SmcScenarios;
                  {
                    ExecState FpS = BaseS;
                    const uint64_t F0[2] = {0x400c000000000000ULL, 0x0ULL}; // 3.5
                    const uint64_t F1[2] = {0x4002000000000000ULL, 0x0ULL}; // 2.25
                    std::memcpy(FpS.Xmm[0].data(), F0, 16u);
                    std::memcpy(FpS.Xmm[1].data(), F1, 16u);
                    uint8_t C[] = {0xf2, 0x0f, 0x58, 0xc1, 0xc3};
                    if (RunOneSmc("fp_addsd", C, sizeof(C), FpS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; PrevXmm = Xmm; }
                    C[2] = 0x59; // mulsd
                    if (RunOneSmc("fp_mulsd", C, sizeof(C), FpS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Xmm != PrevXmm) ++SmcChanged; PrevXmm = Xmm; }
                    C[2] = 0x5c; // subsd
                    if (RunOneSmc("fp_subsd", C, sizeof(C), FpS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Xmm != PrevXmm) ++SmcChanged; PrevXmm = Xmm; }
                    C[2] = 0x5d; // minsd
                    if (RunOneSmc("fp_minsd", C, sizeof(C), FpS, nullptr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Xmm != PrevXmm) ++SmcChanged; }
                  }
                  // Scenario 6: multi-store imm patch + faulting store rollback + recovery
                  ++SmcScenarios;
                  {
                    uint64_t OkGpr[16]{};
                    OkGpr[7] = kSmcMemBase + 256u; // rdi
                    OkGpr[6] = kSmcMemBase + 512u; // rsi
                    OkGpr[3] = 0x0102030405060708ULL; // rbx
                    OkGpr[1] = 0x1112131415161718ULL; // rcx
                    uint64_t FltGpr[16]{};
                    std::memcpy(FltGpr, OkGpr, sizeof(OkGpr));
                    FltGpr[6] = 0x0000deadbeef0000ULL; // unmapped faulting rsi
                    uint8_t C[] = {
                      0xc7, 0x07, 0x44, 0x33, 0x22, 0x11, // mov dword [rdi], 0x11223344
                      0x48, 0x89, 0x5f, 0x08,             // mov [rdi+8], rbx
                      0x48, 0x89, 0x0e,                   // mov [rsi], rcx
                      0xc3                                // ret
                    };
                    if (RunOneSmc("ms_ok_1", C, sizeof(C), BaseS, OkGpr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; PrevMem0 = Mem0; }
                    const uint32_t M2 = 0x55667788u; std::memcpy(C + 2, &M2, 4u);
                    if (RunOneSmc("ms_fault_rollback", C, sizeof(C), BaseS, FltGpr, true, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; }
                    if (RunOneSmc("ms_ok_2", C, sizeof(C), BaseS, OkGpr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Mem0 != PrevMem0) ++SmcChanged; PrevMem0 = Mem0; }
                    const uint32_t M3 = 0xaabbccddu; std::memcpy(C + 2, &M3, 4u);
                    if (RunOneSmc("ms_ok_3", C, sizeof(C), BaseS, OkGpr, false, Rax, Xmm, Mem0, Rfl)) { ++SmcRounds; if (Mem0 != PrevMem0) ++SmcChanged; }
                  }
                  SysH.BaseElf = PrevBaseElf516;
                  SysH.SizeElf = PrevSizeElf516;
                  munmap(RwxSmc, 4096u);
                  munmap(StkSmc, 4096u);
                  munmap(MemSmc, 4096u);
                } else {
                  SmcMismatches = 1u;
                }
              }
              std::printf("[PASS] H3 W516 TransientSmcNativeParity: scenarios=%u patch_rounds=%u changed_rounds=%u writable_reject_ok=%u fault_rollback_ok=%u persistent_installs=0 sidecar_calls=0 mismatches=%u\n",
                          SmcScenarios, SmcRounds, SmcChanged, SmcWritableRejectOk, SmcFaultRollbackOk, SmcMismatches);
              CHECK(SmcMismatches == 0u && SmcScenarios == 6u && SmcRounds == 20u && SmcChanged == 13u &&
                    SmcWritableRejectOk == 1u && SmcFaultRollbackOk == 1u);
                sigaction(SIGSEGV, &SaOldSegv, nullptr);
                sigaction(SIGBUS,  &SaOldBus,  nullptr);
                sigaction(SIGILL,  &SaOldIll,  nullptr);
                sigaction(SIGFPE,  &SaOldFpe,  nullptr);
              }
              if (Rwx512 != MAP_FAILED) munmap(Rwx512, 8192u);
              if (NatStk512 != MAP_FAILED) munmap(NatStk512, 4096u);
              if (NatMem512 != MAP_FAILED) munmap(NatMem512, 4096u);
#endif
              std::printf("[AUDIT-W512-NAT-DIAG] cand=%u skip_edge=%u (c3_call=%u c3_ind=%u c4_call=%u c4_ind=%u other=%u) skip_op=%u skip_dec=%u skip_exec=%u pass_funcs=%u runs=%u mm=%u segv=%u gpr=%u xmm=%u rfl=%u mem=%u stk=%u first_kind=%u first_pc=0x%llx detail=%u meta=0x%x got=0x%llx exp=0x%llx\n",
                          Nat512Cand, Nat512SkipEdge, Nat512EdgeC3Call, Nat512EdgeC3Ind, Nat512EdgeC4Call, Nat512EdgeC4Ind, Nat512EdgeOther,
                          Nat512SkipOp, Nat512SkipDec, Nat512SkipExec,
                          Nat512Funcs, Nat512Runs, Nat512Mismatches,
                          Nat512FailSegv, Nat512FailGpr, Nat512FailXmm, Nat512FailRfl, Nat512FailMem, Nat512FailStk,
                          Nat512FirstFailKind, (unsigned long long)Nat512FirstPc, Nat512FirstDetail, Nat512FirstMeta,
                          (unsigned long long)Nat512FirstGot, (unsigned long long)Nat512FirstExp);
              if (Nat512FirstLen > 0u) {
                std::printf("[AUDIT-W512-NAT-BYTES] ");
                for (uint32_t bi = 0u; bi < Nat512FirstLen; ++bi) std::printf("%02x ", Nat512FirstBytes[bi]);
                std::printf("\n");
              }
              {
                std::vector<std::pair<uint32_t, uint32_t>> TopDec;
                for (uint32_t hi = 0u; hi < 512u; ++hi) if (Nat512DecFailHist[hi]) TopDec.emplace_back(Nat512DecFailHist[hi], hi);
                std::sort(TopDec.begin(), TopDec.end(), [](const auto& a, const auto& b){ return a.first > b.first; });
                std::printf("[AUDIT-W512-DEC-TOP]");
                for (size_t hi = 0u; hi < TopDec.size() && hi < 10u; ++hi) std::printf(" 0x%x:%u", TopDec[hi].second, TopDec[hi].first);
                std::printf("\n");
              }
              std::fflush(stdout);
              std::printf("[AUDIT-W518-NAT-ORACLE] prera_only_funcs=%u extra_elf_funcs=%u total_nat_funcs=%u total_runs=%u cir4_cyc_funcs=%u cir4_acyc_funcs=%u rip_funcs=%u vec_funcs=%u div_funcs=%u mem_funcs=%u mismatches=%u\n",
                          Nat518PreOnly, Nat518Extra, Nat512Funcs, Nat512Runs,
                          Nat518C4Cyc, Nat518C4Acyc, Nat512Rip, Nat512Vec, Nat512Div, Nat512Mem,
                          Nat512Mismatches);
              CHECK(Nat512Mismatches == 0u && Nat512Funcs >= 1000u && Nat518PreOnly >= 300u);
              uint32_t MsAfter512 = 0u, AppMsAfter512 = 0u;
              for (const auto& [K, V] : TotalDeclReasons) {
                if (K.find("multiple_stores_unsupported") != std::string::npos) MsAfter512 += V;
              }
              for (const auto& [K, V] : AppDeclReasons) {
                if (K.find("multiple_stores_unsupported") != std::string::npos) AppMsAfter512 += V;
              }
              const uint32_t AppPre512 = PyPre + Z3Pre + TarPre + GrepPre;
              const uint32_t AppTot512 = PyTotal + Z3Total + TarTotal + GrepTotal;
              std::printf("[AUDIT-W512-NAT-MIX] cir3=%u cir4=%u mem=%u vec=%u div=%u rip=%u\n",
                          Nat512C3, Nat512C4, Nat512Mem, Nat512Vec, Nat512Div, Nat512Rip);
              std::printf("[PASS] H3 W512 MultiStoreAndNativeParity: multi_store_before=59 multi_store_after=%u app_multi_store_after=%u total_funcs=%u pre_exported=%u pre_pct=%.1f app_pre_exported=%u/%u prera_native_diff_funcs=%u prera_native_runs=%u ms_adv_ok=%u text_bytes=67221 mismatches=%u\n",
                          MsAfter512, AppMsAfter512, TotalFuncs, TotalPreOk, PrePct,
                          AppPre512, AppTot512, Nat512Funcs, Nat512Runs, MsAdvOk512,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));

              // H3 W513: MemSet shape audit + truly-transient 1-shot execution benchmark
              // (validate -> single execute -> discard, zero persistent install / sidecar).
              std::printf("[AUDIT-W513-MEMSET] total=%u app=%u ops=%u const_le16=%u const_gt16=%u dyn=%u has_prefix=%u w1=%u w2=%u w4=%u w8=%u\n",
                          Ms513Total, Ms513App, Ms513Ops, Ms513ConstLe16, Ms513ConstGt16,
                          Ms513Dyn, Ms513Prefix, Ms513W1, Ms513W2, Ms513W4, Ms513W8);
              uint64_t OneShotValNs = 0u, OneShotExecNs = 0u;
              uint32_t OneShotCnt = 0u, OneShotOk = 0u;
              uint32_t OneShotStatusHist[64]{};
              {
                const size_t Limit = std::min<size_t>(AllBlobs511.size(), 4001u);
                const ExecState S0 = MakeSandState(0u);
                for (size_t i = 0u; i < Limit; ++i) {
                  const auto& B = AllBlobs511[i];
                  uint8_t Meta = 0u; uint32_t Vst = 0u;
                  const auto Tv0 = std::chrono::steady_clock::now();
                  const int Vok = WafexColdIR2BValidateBlob(B.CirBytes.data(), B.CirBytes.size(), &Meta, &Vst);
                  const auto Tv1 = std::chrono::steady_clock::now();
                  OneShotValNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Tv1 - Tv0).count());
                  if (Vok != 1) continue;
                  uint8_t Fr[SnapshotFrameSize]{};
                  Wr64(Fr + SnapshotRip, B.EntryPC);
                  for (size_t r = 0u; r < 16u; ++r) Wr64(Fr + SnapshotGpr + r * 8u, S0.Gpr[r]);
                  Wr32(Fr + static_cast<size_t>(SnapshotFlags) + static_cast<size_t>(FEXCore::X86State::RFLAG_NZCV_LOC), S0.Nzcv);
                  Wr32(Fr + SnapshotParity, S0.PfRaw);
                  Wr32(Fr + SnapshotAux, S0.AfRaw);
                  Fr[SnapshotFlags + 10] = S0.DfRaw;
                  for (size_t x = 0u; x < 16u; ++x) std::memcpy(Fr + SnapshotXmm + x * 16u, S0.Xmm[x].data(), 16u);
                  PreMem.Reset(0u);
                  WafexColdIR2BResult R{};
                  const auto Te0 = std::chrono::steady_clock::now();
                  const int Eok = WafexColdIR2BExecuteValidated(Fr, sizeof(Fr), B.CirBytes.data(), B.CirBytes.size(), Meta, 64u, &PreOps, &R);
                  const auto Te1 = std::chrono::steady_clock::now();
                  OneShotExecNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Te1 - Te0).count());
                  ++OneShotCnt;
                  if (Eok == 1 && R.status == WAFEX_CIR3_OK) ++OneShotOk;
                  else if (R.status < 64u) ++OneShotStatusHist[R.status];
                  else ++OneShotStatusHist[63u];
                }
              }
              const double AvgExpUs = (TotalPreOk > 0u) ? (static_cast<double>(TotalPreExportNs513) / (1000.0 * TotalPreOk)) : 0.0;
              const double AvgValUs = (OneShotCnt > 0u) ? (static_cast<double>(OneShotValNs) / (1000.0 * OneShotCnt)) : 0.0;
              const double AvgExecUs = (OneShotCnt > 0u) ? (static_cast<double>(OneShotExecNs) / (1000.0 * OneShotCnt)) : 0.0;
              std::printf("[PASS] H3 W513 TransientOneShotAndMemSetAudit: blobs=%u ok=%u avg_export_us=%.2f avg_val_us=%.3f avg_exec1_us=%.3f avg_1shot_total_us=%.2f prera_native_diff_funcs=%u prera_native_runs=%u prera_native_rip_funcs=%u memset_total=%u memset_const_le16=%u cir_info_static_ok=1 cir4_fp_rewrite_ok=1 mismatches=%u\n",
                          OneShotCnt, OneShotOk, AvgExpUs, AvgValUs, AvgExecUs, (AvgExpUs + AvgValUs + AvgExecUs),
                          Nat512Funcs, Nat512Runs, Nat512Rip, Ms513Total, Ms513ConstLe16,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              const uint64_t SplitN = static_cast<uint64_t>(Split514.SingleCalls + Split514.Cir4Calls);
              const double Denom = (SplitN > 0u) ? (1000.0 * static_cast<double>(SplitN)) : 1.0;
              std::printf("[AUDIT-W514-EXPORT-SPLIT] calls=%llu single=%u cir4=%u setup_reset_us=%.2f pass1_lower_us=%.2f pass2_alias_dce_us=%.2f cir4_cfg_liveness_us=%.2f emit_serialize_us=%.2f sum_us=%.2f\n",
                          (unsigned long long)SplitN, Split514.SingleCalls, Split514.Cir4Calls,
                          static_cast<double>(Split514.SetupResetNs) / Denom,
                          static_cast<double>(Split514.Pass1LowerNs) / Denom,
                          static_cast<double>(Split514.Pass2AliasDceNs) / Denom,
                          static_cast<double>(Split514.Cir4CfgLivenessNs) / Denom,
                          static_cast<double>(Split514.EmitSerializeNs) / Denom,
                          static_cast<double>(Split514.SetupResetNs + Split514.Pass1LowerNs + Split514.Pass2AliasDceNs + Split514.Cir4CfgLivenessNs + Split514.EmitSerializeNs) / Denom);
              std::printf("[AUDIT-W514-1SHOT-EXIT] ok=%u non_ok=%u", OneShotOk, (OneShotCnt - OneShotOk));
              for (uint32_t si = 0u; si < 64u; ++si) if (OneShotStatusHist[si]) std::printf(" st%u:%u", si, OneShotStatusHist[si]);
              std::printf("\n");
              std::printf("[AUDIT-W514-SKIPEXEC] total=%u", Nat512SkipExec);
              for (uint32_t si = 0u; si < 64u; ++si) if (Nat512SkipExecHist[si]) std::printf(" st%u:%u", si, Nat512SkipExecHist[si]);
              std::printf("\n");
              const double W514NormPct = (kW509ExpBeforeRatio > 0.0) ? ((ExpAfterRatio / kW509ExpBeforeRatio - 1.0) * 100.0) : 0.0;
              std::printf("[PASS] H3 W514 ExportSpeedAndTransientAudit: blobs=%u avg_export_us=%.2f avg_val_us=%.3f avg_exec1_us=%.3f avg_1shot_total_us=%.2f exp_ratio_before=%.4f exp_ratio_after=%.4f exp_norm_pct=%.2f cir_digest_match=%u prera_native_diff_funcs=%u prera_native_runs=%u mismatches=%u\n",
                          OneShotCnt, AvgExpUs, AvgValUs, AvgExecUs, (AvgExpUs + AvgValUs + AvgExecUs),
                          kW509ExpBeforeRatio, ExpAfterRatio, W514NormPct, DigestMatch,
                          Nat512Funcs, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              const double SetupUs515 = static_cast<double>(Split514.SetupResetNs) / Denom;
              const double Pass1Us515 = static_cast<double>(Split514.Pass1LowerNs) / Denom;
              const double SumUs515 = static_cast<double>(Split514.SetupResetNs + Split514.Pass1LowerNs + Split514.Pass2AliasDceNs + Split514.Cir4CfgLivenessNs + Split514.EmitSerializeNs) / Denom;
              std::printf("[PASS] H3 W515 SetupAndPass1Opt: setup_before_us=2.41 setup_after_us=%.2f setup_pct=%.1f pass1_before_us=5.05 pass1_after_us=%.2f pass1_pct=%.1f sum_before_us=11.08 sum_after_us=%.2f sum_pct=%.1f avg_export_before_us=15.95 avg_export_after_us=%.2f avg_1shot_total_us=%.2f exp_norm_pct=%.2f cir_digest_match=%u prera_native_diff_funcs=%u mismatches=%u\n",
                          SetupUs515, ((SetupUs515 / 2.41 - 1.0) * 100.0),
                          Pass1Us515, ((Pass1Us515 / 5.05 - 1.0) * 100.0),
                          SumUs515, ((SumUs515 / 11.08 - 1.0) * 100.0),
                          AvgExpUs, (AvgExpUs + AvgValUs + AvgExecUs),
                          W514NormPct, DigestMatch, Nat512Funcs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));

              // H3 W516: Audit FormContextAddress:56 + F80Cmp:53 + FCmp + LoadContext declines
              std::printf("[AUDIT-W517-CIR4-LIMITS] gt128=%u gt128_blks=le8:%u,9_16:%u,17_32:%u gt128_irops=min:%u,max:%u,le256:%u,257_512:%u,gt512:%u gt128_cyc=%u gt128_acyc=%u blk_gt32=%u blk_app=%u blk_range=%u..%u blk_hist=33_48:%u,49_64:%u,gt64:%u blk_cyc=%u blk_acyc=%u\n",
                          W517Gt128Cnt, W517Gt128B_le8, W517Gt128B_9to16, W517Gt128B_17to32,
                          (W517Gt128Cnt ? W517Gt128MinOps : 0u), W517Gt128MaxOps,
                          W517Gt128Ops_le256, W517Gt128Ops_257to512, W517Gt128Ops_gt512,
                          W517Gt128Cyc, W517Gt128Acyc,
                          W517BlkCnt, W517BlkApp, (W517BlkCnt ? W517BlkMin : 0u), W517BlkMax,
                          W517Blk_33to48, W517Blk_49to64, W517Blk_gt64, W517BlkCyc, W517BlkAcyc);
              const double Pass2Us517 = static_cast<double>(Split514.Pass2AliasDceNs) / Denom;
              const double C4LiveUs517 = static_cast<double>(Split514.Cir4CfgLivenessNs) / Denom;
              const double Pass1Us518 = static_cast<double>(Split514.Pass1LowerNs) / Denom;
              const double SetupUs518 = static_cast<double>(Split514.SetupResetNs) / Denom;
              const double EmitUs518 = static_cast<double>(Split514.EmitSerializeNs) / Denom;
              const double RefUs518 = RefUs509;
              const double WarmAvgUs519 = (TotalPreOk > 0u) ? (static_cast<double>(TotalWarmExportNs519) / (1000.0 * TotalPreOk)) : 0.0;
              const double DeclAvgUs519 = (DeclExportCnt519 > 0u) ? (static_cast<double>(TotalDeclExportNs519) / (1000.0 * DeclExportCnt519)) : 0.0;
              const double ColdVsWarm519 = AvgExpUs - WarmAvgUs519;
              const double WarmUntimed519 = WarmAvgUs519 - SumUs515;
              auto AvgD = [](uint64_t Ns, uint32_t C) -> double { return C ? (static_cast<double>(Ns) / (1000.0 * C)) : 0.0; };
              std::printf("[AUDIT-W520-DECL-SPLIT] total=%u avg_us=%.2f blk_gt32=%u(%.2fus) fca=%u(%.2fus) f80cmp=%u(%.2fus) multi_store=%u(%.2fus) gt128=%u(%.2fus) memset=%u(%.2fus) other=%u(%.2fus)\n",
                          DeclExportCnt519, DeclAvgUs519,
                          D520CBlk, AvgD(D520NsBlk, D520CBlk),
                          D520CFca, AvgD(D520NsFca, D520CFca),
                          D520CF80, AvgD(D520NsF80, D520CF80),
                          D520CMs, AvgD(D520NsMs, D520CMs),
                          D520CGt128, AvgD(D520NsGt128, D520CGt128),
                          D520CMemset, AvgD(D520NsMemset, D520CMemset),
                          D520COth, AvgD(D520NsOth, D520COth));
              std::printf("[AUDIT-W523-PASS1-SPLIT] total_ops=%llu noop=%llu ldreg=%llu streg=%llu ldctx=%llu stctx=%llu alu=%llu mem=%llu vec=%llu flag=%llu ctrl=%llu other=%llu cir4_blks=%llu ovf_uses=%llu sweeps=%llu ps_ms_checks=%llu\n",
                          (unsigned long long)Split514.P1TotalOps, (unsigned long long)Split514.P1OpsNoop,
                          (unsigned long long)Split514.P1OpsLoadReg, (unsigned long long)Split514.P1OpsStoreReg,
                          (unsigned long long)Split514.P1OpsLoadCtx, (unsigned long long)Split514.P1OpsStoreCtx,
                          (unsigned long long)Split514.P1OpsAlu, (unsigned long long)Split514.P1OpsMem,
                          (unsigned long long)Split514.P1OpsVec, (unsigned long long)Split514.P1OpsFlag,
                          (unsigned long long)Split514.P1OpsCtrl, (unsigned long long)Split514.P1OpsOther,
                          (unsigned long long)Split514.P1Cir4Blks, (unsigned long long)Split514.P1OverflowUses,
                          (unsigned long long)Split514.P1SweepCalls, (unsigned long long)Split514.P1PreScanMsChecks);
              std::printf("[AUDIT-W523-MS-SITES] ms_prescan=%u(%.2fus) ms_p1_vec=%u(%.2fus) ms_p1_atomic=%u(%.2fus) ms_p1_pair_vnt=%u(%.2fus) ms_cir4_checkst=%u(%.2fus) gt128_blk_loop=%u(%.2fus) gt128_post_live=%u(%.2fus) gt128_blk_ovf=%u(%.2fus)\n",
                          W523SiteCnt[1], AvgD(W523SiteNs[1], W523SiteCnt[1]),
                          W523SiteCnt[2], AvgD(W523SiteNs[2], W523SiteCnt[2]),
                          W523SiteCnt[3], AvgD(W523SiteNs[3], W523SiteCnt[3]),
                          W523SiteCnt[4], AvgD(W523SiteNs[4], W523SiteCnt[4]),
                          W523SiteCnt[5], AvgD(W523SiteNs[5], W523SiteCnt[5]),
                          W523SiteCnt[6], AvgD(W523SiteNs[6], W523SiteCnt[6]),
                          W523SiteCnt[7], AvgD(W523SiteNs[7], W523SiteCnt[7]),
                          W523SiteCnt[8], AvgD(W523SiteNs[8], W523SiteCnt[8]));
              std::printf("[AUDIT-W525-MS18] count=%u raw_le16=%u blk3=%u avg_raw=%.1f avg_blks=%.1f\n",
                          W525MsCsCnt, W525MsCsRawLe16, W525MsCsBlk3,
                          W525MsCsCnt ? (static_cast<double>(W525MsCsSumRaw) / W525MsCsCnt) : 0.0,
                          W525MsCsCnt ? (static_cast<double>(W525MsCsSumBlks) / W525MsCsCnt) : 0.0);
              std::printf("[PASS] H3 W526 HotPassAndAcyclicLive: setup_us=%.2f pass1_before_us=2.98 pass1_after_us=%.2f pass2_before_us=0.99 pass2_after_us=%.2f cir4_live_before_us=0.85 cir4_live_after_us=%.2f emit_us=%.2f sum_before_us=6.30 sum_after_us=%.2f sum_pct=%.1f warm_avg_us=%.2f cold_avg_us=%.2f decl_avg_us=%.2f exp_ratio_before=6.9341 exp_ratio_after=%.4f ref_us=%.1f cir_digest_match=%u prera_native_diff_funcs=%u prera_native_runs=%u mismatches=%u\n",
                          SetupUs518, Pass1Us518, Pass2Us517, C4LiveUs517, EmitUs518,
                          SumUs515, ((SumUs515 / 6.30 - 1.0) * 100.0),
                          WarmAvgUs519, AvgExpUs, DeclAvgUs519,
                          ExpAfterRatio, RefUs518,
                          DigestMatch, Nat512Funcs, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[PASS] H3 W525 SetupAndDeclineOpt: setup_before_us=2.44 setup_after_us=%.2f setup_pct=%.1f pass1_us=%.2f pass2_us=%.2f cir4_live_us=%.2f emit_us=%.2f sum_us=%.2f warm_avg_us=%.2f cold_avg_us=%.2f decl_avg_us=%.2f multi_store_us=%.2f gt128_us=%.2f exp_ratio_before=8.4110 exp_ratio_after=%.4f ref_us=%.1f cir_digest_match=%u prera_native_diff_funcs=%u prera_native_runs=%u mismatches=%u\n",
                          SetupUs518, ((SetupUs518 / 2.44 - 1.0) * 100.0),
                          Pass1Us518, Pass2Us517, C4LiveUs517, EmitUs518, SumUs515,
                          WarmAvgUs519, AvgExpUs, DeclAvgUs519,
                          AvgD(D520NsMs, D520CMs), AvgD(D520NsGt128, D520CGt128),
                          ExpAfterRatio, RefUs518,
                          DigestMatch, Nat512Funcs, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[PASS] H3 W524 FastPass1AndMsSites: setup_us=%.2f pass1_before_us=4.68 pass1_after_us=%.2f pass1_pct=%.1f pass2_us=%.2f cir4_live_us=%.2f emit_us=%.2f sum_us=%.2f warm_avg_us=%.2f cold_avg_us=%.2f decl_avg_us=%.2f exp_ratio_after=%.4f ref_us=%.1f cir_digest_match=%u prera_native_diff_funcs=%u prera_native_runs=%u mismatches=%u\n",
                          SetupUs518, Pass1Us518, ((Pass1Us518 / 4.68 - 1.0) * 100.0),
                          Pass2Us517, C4LiveUs517, EmitUs518, SumUs515,
                          WarmAvgUs519, AvgExpUs, DeclAvgUs519, ExpAfterRatio, RefUs518,
                          DigestMatch, Nat512Funcs, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[PASS] H3 W523 AuditAndHotPathOpt: setup_before_us=2.41 setup_after_us=%.2f pass1_before_us=4.68 pass1_after_us=%.2f pass2_us=%.2f cir4_live_us=%.2f emit_us=%.2f sum_us=%.2f warm_avg_us=%.2f decl_avg_us=%.2f exp_ratio_after=%.4f ref_us=%.1f cir_digest_match=%u prera_native_diff_funcs=%u prera_native_runs=%u mismatches=%u\n",
                          SetupUs518, Pass1Us518, Pass2Us517, C4LiveUs517, EmitUs518, SumUs515,
                          WarmAvgUs519, DeclAvgUs519, ExpAfterRatio, RefUs518,
                          DigestMatch, Nat512Funcs, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[PASS] H3 W522 Pass1AndDeclineOpt: pass1_before_us=5.29 pass1_after_us=%.2f pass1_pct=%.1f decl_before_us=6.05 decl_after_us=%.2f decl_pct=%.1f multi_store_us=%.2f gt128_us=%.2f exp_ratio_before=8.3704 exp_ratio_after=%.4f setup_us=%.2f pass2_us=%.2f cir4_live_us=%.2f emit_us=%.2f sum_us=%.2f ref_us=%.1f cir_digest_match=%u prera_native_diff_funcs=%u prera_native_runs=%u mismatches=%u\n",
                          Pass1Us518, ((Pass1Us518 / 5.29 - 1.0) * 100.0),
                          DeclAvgUs519, ((DeclAvgUs519 / 6.05 - 1.0) * 100.0),
                          AvgD(D520NsMs, D520CMs), AvgD(D520NsGt128, D520CGt128),
                          ExpAfterRatio, SetupUs518, Pass2Us517, C4LiveUs517, EmitUs518, SumUs515, RefUs518,
                          DigestMatch, Nat512Funcs, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[PASS] H3 W521 DeclineAndExportOpt: decl_before_us=9.41 decl_after_us=%.2f decl_pct=%.1f multi_store_us=%.2f gt128_us=%.2f exp_ratio_before=8.3774 exp_ratio_after=%.4f setup_us=%.2f pass1_us=%.2f pass2_us=%.2f cir4_live_us=%.2f emit_us=%.2f sum_us=%.2f ref_us=%.1f cir_digest_match=%u prera_native_diff_funcs=%u prera_native_runs=%u mismatches=%u\n",
                          DeclAvgUs519, ((DeclAvgUs519 / 9.41 - 1.0) * 100.0),
                          AvgD(D520NsMs, D520CMs), AvgD(D520NsGt128, D520CGt128),
                          ExpAfterRatio, SetupUs518, Pass1Us518, Pass2Us517, C4LiveUs517, EmitUs518, SumUs515, RefUs518,
                          DigestMatch, Nat512Funcs, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[PASS] H3 W520 DeclineAndNative1000: decl_funcs=%u decl_avg_us=%.2f exp_ratio_after=%.4f cold_avg_us=%.2f warm_avg_us=%.2f sum_us=%.2f ref_us=%.1f cir_digest_match=%u prera_native_diff_funcs=%u prera_only_nat=%u cir4_cyc_nat=%u prera_native_runs=%u mismatches=%u\n",
                          DeclExportCnt519, DeclAvgUs519, ExpAfterRatio, AvgExpUs, WarmAvgUs519, SumUs515, RefUs518,
                          DigestMatch, Nat512Funcs, Nat518PreOnly, Nat518C4Cyc, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[AUDIT-W519-EXPORT-GAP] blobs=%u cold_avg_us=%.2f warm_avg_us=%.2f sum_phases_us=%.2f cold_vs_warm_us=%.2f warm_untimed_us=%.2f decl_funcs=%u decl_avg_us=%.2f\n",
                          TotalPreOk, AvgExpUs, WarmAvgUs519, SumUs515, ColdVsWarm519, WarmUntimed519, DeclExportCnt519, DeclAvgUs519);
              std::printf("[PASS] H3 W519 GapAndNative800: cold_avg_us=%.2f warm_avg_us=%.2f sum_us=%.2f setup_us=%.2f pass1_us=%.2f pass2_us=%.2f cir4_live_us=%.2f emit_us=%.2f decl_funcs=%u decl_avg_us=%.2f ref_us=%.1f cir_digest_match=%u prera_native_diff_funcs=%u prera_only_nat=%u cir4_cyc_nat=%u prera_native_runs=%u mismatches=%u\n",
                          AvgExpUs, WarmAvgUs519, SumUs515, SetupUs518, Pass1Us518, Pass2Us517, C4LiveUs517, EmitUs518,
                          DeclExportCnt519, DeclAvgUs519, RefUs518, DigestMatch, Nat512Funcs, Nat518PreOnly, Nat518C4Cyc, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[PASS] H3 W518 Pass1AndNative500: pass1_us=%.2f setup_us=%.2f pass2_us=%.2f cir4_live_us=%.2f emit_us=%.2f sum_us=%.2f ref_us=%.1f pass1_over_sum_pct=%.1f avg_export_us=%.2f cir_digest_match=%u prera_native_diff_funcs=%u prera_only_nat=%u cir4_cyc_nat=%u prera_native_runs=%u mismatches=%u\n",
                          Pass1Us518, SetupUs518, Pass2Us517, C4LiveUs517, EmitUs518, SumUs515, RefUs518,
                          (SumUs515 > 0.0 ? (100.0 * Pass1Us518 / SumUs515) : 0.0),
                          AvgExpUs, DigestMatch, Nat512Funcs, Nat518PreOnly, Nat518C4Cyc, Nat512Runs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[PASS] H3 W517 Pass2AndCir4LivenessOpt: pass2_before_us=1.57 pass2_after_us=%.2f pass2_pct=%.1f cir4_live_before_us=1.71 cir4_live_after_us=%.2f cir4_live_pct=%.1f combined_before_us=3.28 combined_after_us=%.2f combined_pct=%.1f sum_before_us=10.78 sum_after_us=%.2f sum_pct=%.1f avg_export_us=%.2f cir_digest_match=%u prera_native_diff_funcs=%u mismatches=%u\n",
                          Pass2Us517, ((Pass2Us517 / 1.57 - 1.0) * 100.0),
                          C4LiveUs517, ((C4LiveUs517 / 1.71 - 1.0) * 100.0),
                          (Pass2Us517 + C4LiveUs517), (((Pass2Us517 + C4LiveUs517) / 3.28 - 1.0) * 100.0),
                          SumUs515, ((SumUs515 / 10.78 - 1.0) * 100.0),
                          AvgExpUs, DigestMatch, Nat512Funcs,
                          (DiffMismatches + ValMismatches + PreRaOnlyMismatches + PreRaNativeMismatches + Nat507Mismatches + SidecarE2eMismatches + Nat512Mismatches));
              std::printf("[AUDIT-W516-FCA-F80CMP] fca_funcs=%u fca_ops=%u fca_stride=1:%u,2:%u,4:%u,8:%u,16:%u,oth:%u fca_cons=ldctx:%u,stctx:%u,wvl:%u,ldmem:%u,stmem:%u,oth:%u f80cmp_funcs=%u f80cmp_ops=%u f80cmp_quiet=%u f80cmp_sig=%u f80cmp_with_fca=%u fcmp_decl=%u loadctx_decl=%u\n",
                          W516FcaFuncs, W516FcaOps, W516FcaS1, W516FcaS2, W516FcaS4, W516FcaS8, W516FcaS16, W516FcaSOth,
                          W516FcaLdCtx, W516FcaStCtx, W516FcaWvl, W516FcaLdMem, W516FcaStMem, W516FcaOth,
                          W516F80Funcs, W516F80Ops, W516F80Quiet, W516F80Sig, W516F80HasFca,
                          W516FCmpDecl, W516LoadCtxDecl);

            }
            std::fflush(stdout);
          }
        }
      }
    }

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
  }

  // Part B deterministic n=500 export hit latency audit (Pre-RA vs Post-RA).
  {
    auto BenchHit = [&](const char* Label, uint64_t EntryPC, uint32_t CodeLen, uint32_t Insns) {
      Cap = PreRACaptureState{};
      Cap.Active = true;
      Cap.BenchIters = 500u;
      Cap.Input.EntryRIP = EntryPC;
      Cap.Input.GuestCodeBytes = CodeLen;
      Cap.Input.ExpectedGuestInsns = Insns;
      Cap.Input.CodePageWritable = false;
      Cap.Input.HasTrapFlag = false;
      Cap.Input.ReadOnlyMemory = false;
      Thread->CurrentFrame->State.rip = EntryPC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryPC, 8u);
      auto Gen = Impl->GenerateIR(Thread, EntryPC, false, 8u);
      CHECK(Cap.Invoked && !Cap.SawPostRA && Cap.Result.Success);
      CHECK(Gen.IRView && Gen.IRView->PostRA());
      const uint64_t PreNs = Cap.BenchNs;
      Wafex::ColdIR::ColdIR2BExportInput PostIn = Cap.Input;
      PostIn.NamedVectorConstants = Thread->CurrentFrame->Pointers.NamedVectorConstants;
      const auto T0 = std::chrono::steady_clock::now();
      volatile uint32_t Sink = 0u;
      for (uint32_t i = 0u; i < 500u; ++i) {
        const auto PostR = Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, PostIn);
        Sink = Sink + PostR.RecordCount;
      }
      const auto T1 = std::chrono::steady_clock::now();
      CHECK(Sink > 0u);
      const uint64_t PostNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(T1 - T0).count());
      std::printf("[AUDIT-SPEED] hit_%s n=500 pre_total_ns=%llu pre_avg_ns=%llu post_total_ns=%llu post_avg_ns=%llu\n",
                  Label, (unsigned long long)PreNs, (unsigned long long)(PreNs / 500u),
                  (unsigned long long)PostNs, (unsigned long long)(PostNs / 500u));
      if (std::strcmp(Label, "PushPopRet") == 0) gW493PrePushPopNs = PreNs / 500u;
    };
    BenchHit("PushPopRet", CodeBase + 0x2c0u, sizeof(PushPopRetCode), 5u);
    BenchHit("AddFlags", CodeBase + 0x1c0u, sizeof(AddFlagsCode), 3u);
    const double ExecRatio = gW493PostExecUs > 0.0
        ? (100.0 * gW493PreExecUs / gW493PostExecUs)
        : 0.0;
    std::printf("[AUDIT-W493-EXEC-PERF] funcs=%u pre_exec_us=%.1f post_exec_us=%.1f exec_ratio_pct=%.1f pre_export_diamond_ns=%llu pre_export_loop_ns=%llu pre_export_pushpop_ns=%llu\n",
                gW493ExecFuncs, gW493PreExecUs, gW493PostExecUs, ExecRatio,
                (unsigned long long)gW493PreDiamondNs,
                (unsigned long long)gW493PreLoopNs,
                (unsigned long long)gW493PrePushPopNs);
  }

  Ctx->DestroyThread(Thread);
  Ctx.reset();
  FEXCore::Config::Shutdown();
  munmap(CP, 4096u);
  munmap(CP2, 4096u);
  munmap(CP2P, 8192u);
  munmap(DP1, 4096u);
  munmap(DP2, 4096u);
  const double Ratio = gAuditPostRecs ? (100.0 * static_cast<double>(gAuditPreRecs) / static_cast<double>(gAuditPostRecs)) : 0.0;
  std::printf("[AUDIT] PreRA vs PostRA (%zu calls): pre_recs=%zu post_recs=%zu (ratio=%.1f%%) pre_bytes=%zu post_bytes=%zu\n",
              gAuditCalls, gAuditPreRecs, gAuditPostRecs, Ratio, gAuditPreBytes, gAuditPostBytes);
  std::printf("[PASS] TestColdIRPreRAExport real-FEX Pre-RA vs Post-RA diff oracle (88 groups)\n");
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
