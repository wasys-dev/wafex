// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseCache.h"
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"
#include "Interface/Core/GuestIRCompiler.h"
#include "Interface/Core/Interpreter/ColdIR2BExecute.h"
#include "Interface/Core/Interpreter/ColdIR2BExport.h"
#include "Interface/Core/Interpreter/ColdIRPreRAExport.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/PassManager.h"
#include "Interface/IR/WasmPasses.h"

#include <Common/HostFeatures.h>
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/IR/IR.h>
#include <Interface/Context/Context.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <vector>

namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
} // namespace FEX

namespace {
void Require(bool Cond, const char* Msg, int Line) {
  if (!Cond) {
    std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, Line, Msg);
    std::exit(1);
  }
}
#define CHECK(cond) Require((cond), #cond, __LINE__)

struct MemState {
  uint64_t Base {0};
  std::vector<uint8_t> Data;
  bool AllowRead {true};
  uint32_t ReadCalls {0};
  uint64_t LastReadAddr {0};
  uint8_t LastReadWidth {0};
  bool AllowWrite {false};
  bool AllowCommit {true};
  uint32_t ProbeCalls {0}, WriteCalls {0};
};

int MemRead(void* Ctx, uint64_t Addr, uint8_t Width, uint64_t* OutVal) {
  auto* M = static_cast<MemState*>(Ctx);
  if (!M) return -1;
  ++M->ReadCalls;
  M->LastReadAddr = Addr;
  M->LastReadWidth = Width;
  if (!M->AllowRead || Addr < M->Base) return -1;
  const uint64_t Off = Addr - M->Base;
  if (Off > M->Data.size() || Width > M->Data.size() - Off) return -1;
  uint64_t V = 0;
  std::memcpy(&V, M->Data.data() + Off, Width);
  *OutVal = V;
  return 0;
}
int MemProbeWrite(void* Ctx, uint64_t Addr, uint8_t Width) {
  auto* M = static_cast<MemState*>(Ctx);
  if (!M) return -1;
  ++M->ProbeCalls;
  if (!M->AllowWrite || Addr < M->Base) return -1;
  const uint64_t Off = Addr - M->Base;
  return Off <= M->Data.size() && Width <= M->Data.size() - Off ? 0 : -1;
}
int MemWrite(void* Ctx, uint64_t Addr, uint8_t Width, uint64_t Value) {
  auto* M = static_cast<MemState*>(Ctx);
  if (!M) return -1;
  ++M->WriteCalls;
  if (!M->AllowWrite || !M->AllowCommit || Addr < M->Base) return -1;
  const uint64_t Off = Addr - M->Base;
  if (Off > M->Data.size() || Width > M->Data.size() - Off) return -1;
  std::memcpy(M->Data.data() + Off, &Value, Width);
  return 0;
}

// Construct a pre-RA block with explicit entry literals. Guest decoding may
// already fold these expressions, so it cannot reliably exercise this case.
struct OperandIR {
  std::vector<uint8_t> Data, List;
  OperandIR() {
    Data.reserve(4096u);
    List.reserve(4096u);
    List.resize(sizeof(FEXCore::IR::OrderedNode), 0u); // invalid node
  }
  template<typename T>
  FEXCore::IR::OrderedNodeWrapper Append(FEXCore::IR::IROps Op, FEXCore::IR::OpSize Size, T** Out) {
    const size_t DataAt = Data.size();
    Data.resize(DataAt + ((sizeof(T) + 7u) & ~size_t{7u}), 0u);
    auto* H = reinterpret_cast<FEXCore::IR::IROp_Header*>(Data.data() + DataAt);
    H->Op = Op;
    H->Size = H->ElementSize = Size;
    const size_t NodeAt = List.size();
    List.resize(NodeAt + sizeof(FEXCore::IR::OrderedNode), 0u);
    auto* Node = reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + NodeAt);
    Node->Header.Value.SetOffset(0u, static_cast<uint32_t>(DataAt));
    *Out = reinterpret_cast<T*>(Data.data() + DataAt);
    FEXCore::IR::OrderedNodeWrapper W;
    W.SetOffset(0u, static_cast<uint32_t>(NodeAt));
    return W;
  }
  void Link(FEXCore::IR::OrderedNodeWrapper A, FEXCore::IR::OrderedNodeWrapper B) {
    reinterpret_cast<FEXCore::IR::OrderedNode*>(List.data() + A.NodeOffset)->Header.Next = B;
  }
};

Wafex::ColdIR::ColdIR2BExportResult ExportAddressOperands(uint64_t PC, unsigned Form, uint8_t Scale = 1u) {
  using namespace FEXCore::IR;
  OperandIR B;
  IROp_IRHeader* Header = nullptr;
  const auto HW = B.Append(IROps::OP_IRHEADER, OpSize::iInvalid, &Header);
  IROp_CodeBlock* Block = nullptr;
  const auto BW = B.Append(IROps::OP_CODEBLOCK, OpSize::iInvalid, &Block);
  Block->EntryPoint = true;
  Block->GuestBlockBoundary = true;
  Block->GuestEntryOffset = 0u;
  IROp_BeginBlock* Begin = nullptr;
  const auto BeginW = B.Append(IROps::OP_BEGINBLOCK, OpSize::iInvalid, &Begin);
  Block->Begin = BeginW;
  auto Entry = [&](uint64_t Offset) {
    IROp_InlineEntrypointOffset* P = nullptr;
    const auto W = B.Append(IROps::OP_INLINEENTRYPOINTOFFSET, OpSize::i64Bit, &P);
    P->Offset = Offset;
    return W;
  };
  auto Imm = [&](uint64_t Value) {
    IROp_InlineConstant* P = nullptr;
    const auto W = B.Append(IROps::OP_INLINECONSTANT, OpSize::i64Bit, &P);
    P->Constant = Value;
    return W;
  };
  // 0: entry + disp, 1: disp + entry, 2: entry - disp,
  // 3: plain - entry, 4: entry + entry (neither is relocatable by one delta).
  const auto E = Entry(Form == 2u ? 0x40u : 0u);
  const auto D = Imm(Form == 3u ? 2u * PC + 0x20u : 0x20u);
  const auto Base = Imm(0x10u);
  const auto LoadOff = Entry(0x10u);
  const auto StoreOff = Entry(0x30u);
  const auto Next = Entry(0x60u);
  IROp_Add* Add = nullptr;
  IROp_Sub* Sub = nullptr;
  FEXCore::IR::OrderedNodeWrapper MathW;
  if (Form == 2u || Form == 3u) {
    MathW = B.Append(IROps::OP_SUB, OpSize::i64Bit, &Sub);
    Sub->Src1 = Form == 2u ? E : D;
    Sub->Src2 = Form == 2u ? D : E;
  } else {
    MathW = B.Append(IROps::OP_ADD, OpSize::i64Bit, &Add);
    Add->Src1 = Form == 1u ? D : E;
    Add->Src2 = Form == 4u ? E : (Form == 1u ? E : D);
  }
  IROp_LoadMem* L1 = nullptr;
  const auto L1W = B.Append(IROps::OP_LOADMEM, OpSize::i64Bit, &L1);
  L1->Class = RegClass::GPR;
  L1->Addr = MathW;
  IROp_LoadMem* L2 = nullptr;
  const auto L2W = B.Append(IROps::OP_LOADMEM, OpSize::i64Bit, &L2);
  L2->Class = RegClass::GPR;
  L2->Addr = Base;
  L2->Offset = LoadOff;
  L2->OffsetType = MemOffsetType::SXTX;
  L2->OffsetScale = Scale;
  IROp_StoreMem* St = nullptr;
  const auto StW = B.Append(IROps::OP_STOREMEM, OpSize::i64Bit, &St);
  St->Class = RegClass::GPR;
  St->Addr = Base;
  St->Offset = StoreOff;
  St->OffsetType = MemOffsetType::SXTX;
  St->OffsetScale = Scale;
  St->Value = L2W;
  IROp_ExitFunction* Exit = nullptr;
  const auto ExitW = B.Append(IROps::OP_EXITFUNCTION, OpSize::i64Bit, &Exit);
  Exit->NewRIP = Next;
  Exit->Hint = BranchHint::None;
  IROp_EndBlock* End = nullptr;
  const auto EndW = B.Append(IROps::OP_ENDBLOCK, OpSize::iInvalid, &End);
  End->BlockHeader = BW;
  Block->Last = EndW;
  Header->BlockCount = 1u;
  Header->PostRA = false;
  Header->Blocks = BW;
  B.Link(BeginW, MathW);
  B.Link(MathW, L1W);
  B.Link(L1W, L2W);
  B.Link(L2W, StW);
  B.Link(StW, ExitW);
  B.Link(ExitW, EndW);
  FEXCore::IR::IRListView View(B.Data.data(), B.List.data(), B.Data.size(), B.List.size());
  Wafex::ColdIR::ColdIR2BExportInput In{};
  In.EntryRIP = PC;
  In.GuestCodeBytes = 1u;
  In.ExpectedGuestInsns = 1u;
  return Wafex::ColdIR::ExportPreRAToCIR3(View, In);
}

using XmmFrame = std::array<uint8_t, 16u * 16u>;

WafexColdIR2BResult ExecCir3(const std::vector<uint8_t>& Bytes,
                             uint64_t EntryRIP,
                             const std::array<uint64_t, 16>& InGpr,
                             MemState* Mem,
                             int* OutRc,
                             std::array<uint64_t, 16>& OutGpr,
                             const XmmFrame* InXmm = nullptr,
                             XmmFrame* OutXmm = nullptr, bool* Unchanged = nullptr) {
  std::vector<uint8_t> Frame(sizeof(FEXCore::Core::CpuStateFrame), 0u);
  std::memcpy(Frame.data() + offsetof(FEXCore::Core::CpuStateFrame, State.rip), &EntryRIP, 8u);
  std::memcpy(Frame.data() + offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]),
              InGpr.data(), sizeof(InGpr));
  constexpr size_t XmmOffset = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data[0]);
  if (InXmm) std::memcpy(Frame.data() + XmmOffset, InXmm->data(), InXmm->size());
  std::vector<uint8_t> Original;
  if (Unchanged) Original = Frame;
  WafexColdIRMemOps Ops {Mem, MemRead, MemProbeWrite, MemWrite};
  WafexColdIR2BResult Res {};
  *OutRc = WafexColdIR2BExecute(Frame.data(), Frame.size(),
                                Bytes.data(), Bytes.size(), 64u, &Ops, &Res);
  std::memcpy(OutGpr.data(),
              Frame.data() + offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]),
              sizeof(OutGpr));
  if (OutXmm) std::memcpy(OutXmm->data(), Frame.data() + XmmOffset, OutXmm->size());
  if (Unchanged) *Unchanged = Frame == Original;
  return Res;
}

// Helper for differential oracle: compiles the exact same x86-64 bytes through
// full FEX passes + RA and exports Post-RA CIR3 via ExportPostRAToCIR2B.
struct PostRAOracle {
  struct DummySig final : public FEXCore::SignalDelegator {};
  struct DummySys final : public FEXCore::HLE::SyscallHandler {
    std::vector<std::pair<uint64_t, uint64_t>> Ranges;
    void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
    FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
        FEXCore::Core::InternalThreadState*, uint64_t Address) override {
      for (const auto& [Base, Size] : Ranges) {
        if (Address >= Base && Address < Base + Size) {
          return {Base, Size, false};
        }
      }
      return {0, 0, false};
    }
    std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
        FEXCore::Core::InternalThreadState*, uint64_t) override {
      return std::nullopt;
    }
  };
  DummySig Sig;
  DummySys Sys;
  fextl::unique_ptr<FEXCore::Context::Context> Ctx;
  FEXCore::Context::ContextImpl* Impl {nullptr};
  FEXCore::Core::InternalThreadState* Thread {nullptr};
  alignas(16) FEXCore::Core::CPUState::gdt_segment GDT[32] {};

  PostRAOracle() {
    // Relies on GuestIRCompiler having already initialized FEXCore::Config.
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    auto HF = FEX::FetchHostFeatures();
    FEX::ApplyWasmHostFeatures(HF);
    HF.SupportsCodeByteValidation = false;
    Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx->SetSignalDelegator(&Sig);
    Ctx->SetSyscallHandler(&Sys);
    CHECK(Ctx->InitCore());
    Impl = static_cast<FEXCore::Context::ContextImpl*>(Ctx.get());
    Thread = Ctx->CreateThread();
    CHECK(Thread && Thread->PassManager);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thread->PassManager);
    auto* F = Thread->CurrentFrame;
    F->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = GDT;
    F->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = GDT;
    F->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
    auto* CS = FEXCore::Core::CPUState::GetSegmentFromIndex(F->State, F->State.cs_idx);
    FEXCore::Core::CPUState::SetGDTBase(CS, 0);
    FEXCore::Core::CPUState::SetGDTLimit(CS, 0xfffff);
    F->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*CS);
    CS->L = 1; CS->D = 0;
  }
  ~PostRAOracle() {
    if (Ctx && Thread) Ctx->DestroyThread(Thread);
    Ctx.reset();
  }

  std::vector<uint8_t> ExportPostRA(uint64_t EntryPC, uint32_t CodeBytes, uint32_t MaxInsns) {
    Sys.Ranges.push_back({EntryPC, CodeBytes});
    Thread->FrontendDecoder->ResetExecutableRangeCache();
    Thread->CurrentFrame->State.rip = EntryPC;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryPC, MaxInsns);
    auto Gen = Impl->GenerateIR(Thread, EntryPC, false, MaxInsns);
    CHECK(Gen.IRView && Gen.IRView->PostRA());
    Wafex::ColdIR::ColdIR2BExportInput In {};
    In.EntryRIP = EntryPC;
    In.GuestCodeBytes = CodeBytes;
    In.ExpectedGuestInsns = static_cast<uint32_t>(Gen.TotalInstructions);
    In.SkipCyclic = true;
    auto Res = Wafex::ColdIR::ExportPostRAToCIR2B(*Gen.IRView, In);
    CHECK(Res.Success && !Res.Cir3Bytes.empty());
    return std::move(Res.Cir3Bytes);
  }
};

void AssertDiffMatch(const char* Name,
                     const std::vector<uint8_t>& PreCir,
                     const std::vector<uint8_t>& PostCir,
                     uint64_t EntryPC,
                     const std::array<uint64_t, 16>& InGpr,
                     MemState* Mem,
                     uint32_t ExpStatus,
                     uint64_t ExpNextRip,
                     uint32_t ExpInsns,
                     std::array<uint64_t, 16>& OutGpr) {
  int PreRc = -1, PostRc = -1;
  std::array<uint64_t, 16> PostGpr {};
  const auto PreRes = ExecCir3(PreCir, EntryPC, InGpr, Mem, &PreRc, OutGpr);
  const auto PostRes = ExecCir3(PostCir, EntryPC, InGpr, Mem, &PostRc, PostGpr);
  if (PreRc != PostRc || PreRes.status != PostRes.status ||
      PreRes.completed_insns != PostRes.completed_insns ||
      PreRes.next_rip != PostRes.next_rip || OutGpr != PostGpr) {
    std::fprintf(stderr, "DIFF MISMATCH on %s: rc=%d/%d status=%u/%u insns=%u/%u rip=0x%llx/0x%llx\n",
                 Name, PreRc, PostRc, PreRes.status, PostRes.status,
                 PreRes.completed_insns, PostRes.completed_insns,
                 (unsigned long long)PreRes.next_rip, (unsigned long long)PostRes.next_rip);
    std::exit(1);
  }
  if (PreRes.status != ExpStatus) {
    std::fprintf(stderr, "STATUS MISMATCH on %s: got=%u exp=%u rc=%d\n",
                 Name, PreRes.status, ExpStatus, PreRc);
    std::exit(1);
  }
  if (ExpStatus == WAFEX_CIR3_OK) {
    CHECK(PreRc == 1);
    CHECK(PreRes.next_rip == ExpNextRip);
    CHECK(PreRes.completed_insns == ExpInsns);
  }
}
} // namespace

int main() {
  // Opt into single-block decode on host to match cir-compiler.wasm (dispatch_snapshot()).
  setenv("WAFEX_HOST_SINGLEBLOCK", "1", 1);
  using Wafex::GuestIR::ColdFrontendReuseCache;
  using Wafex::GuestIR::ColdFrontendReuseKey;
  using Wafex::GuestIR::ColdFrontendArtifact;
  using Wafex::GuestIR::FrontendRegionKind;
  using Wafex::GuestIR::GuestIRCompiler;
  using Wafex::GuestIR::ReuseRejectReason;

  // Real x86-64 guest sequences (identical to H3 W454 real-FEX coverage).
  static constexpr uint8_t kMovCopy[]     = {0x48u, 0x89u, 0xf8u, 0x48u, 0x89u, 0xf1u, 0xebu, 0x20u};
  static constexpr uint8_t kZeroExtConst[]= {0x89u, 0xf8u, 0xb9u, 0x78u, 0x56u, 0x34u, 0x12u, 0xebu, 0x20u};
  static constexpr uint8_t kLeaChain[]    = {0x48u, 0x8du, 0x44u, 0x37u, 0x20u,
                                             0x48u, 0x8du, 0x48u, 0x10u,
                                             0x48u, 0x89u, 0xcau, 0xebu, 0x20u};
  static constexpr uint8_t kNot[]         = {0x48u, 0xf7u, 0xd7u, 0x48u, 0x89u, 0xf8u, 0xebu, 0x20u};
  static constexpr uint8_t kLoadMem[]     = {0x48u, 0x8bu, 0x47u, 0x08u, 0xebu, 0x20u};
  // Guaranteed unsupported by Pre-RA CIR3 exporter -> must decline and run RA once on same IR.
  // Use `mfence; ret` (OP_FENCE) instead of `rdtsc` because host GuestIRCompiler has no CycleCounter import.
  static constexpr uint8_t kRdtsc[]       = {0x48u, 0x89u, 0xf8u, 0x0fu, 0xaeu, 0xf0u, 0xc3u};
  static constexpr uint8_t kIndJmp[]      = {0xffu, 0xe0u};
  static constexpr uint8_t kIndJmpR11[]   = {0x41u, 0xffu, 0xe3u};
  static constexpr uint8_t kMovIndJmp[]    = {0x48u, 0x89u, 0xf8u, 0xffu, 0xe0u};
  static constexpr uint8_t kIndJmpMem[]   = {0xffu, 0x20u};
  static constexpr uint8_t kIndJmpDisp[]  = {0xffu, 0x67u, 0x08u};
  static constexpr uint8_t kIndJmpRip[]   = {0xffu, 0x25u, 0x00u, 0x00u, 0x00u, 0x00u};
  static constexpr uint8_t kIndCall[]     = {0xffu, 0xd0u};
  static constexpr uint8_t kIndCallRsp[]  = {0xffu, 0xd4u};
  static constexpr uint8_t kIndCallMem[]  = {0xffu, 0x57u, 0x08u};
  static constexpr uint8_t kIndCallAlias[]= {0xffu, 0x54u, 0x24u, 0xf8u};
  static constexpr uint8_t kIndCallRip[]  = {0xffu, 0x15u, 0x00u, 0x00u, 0x00u, 0x00u};

  static constexpr uint8_t kMovapsLoad[]  = {0x0fu, 0x28u, 0x07u, 0xebu, 0x20u};
  static constexpr uint8_t kMovapsStore[] = {0x0fu, 0x29u, 0x07u, 0xebu, 0x20u};
  static constexpr uint8_t kMovupsLoad[]  = {0x0fu, 0x10u, 0x07u, 0xebu, 0x20u};
#if defined(ARCHITECTURE_wasm64)
  static constexpr uint8_t kMovapsRip[] = {0x0fu, 0x28u, 0x05u, 0x09u, 0x00u, 0x00u, 0x00u, 0xebu, 0x20u};
#endif

  GuestIRCompiler Compiler;
  PostRAOracle Oracle;

  auto RunPositive = [&](const char* Name, const uint8_t* Code, size_t Len,
                         uint64_t EntryPC, uint32_t ExpInsns,
                         const std::array<uint64_t, 16>& InGpr,
                         MemState* Mem, uint32_t ExpStatus,
                         std::array<uint64_t, 16>& OutGpr) {
    std::fprintf(stderr, "[STEP] positive %s\n", Name);
    std::fflush(stderr);
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Res = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, Code, Len, EntryPC, EntryPC, 16u);
    if (!Res.Success || !Res.ShortCircuitedBeforeRA) {
      std::fprintf(stderr, "POSITIVE FAILED on %s: ok=%d short=%d reason=%s op=%s err=%s\n",
                   Name, Res.Success ? 1 : 0, Res.ShortCircuitedBeforeRA ? 1 : 0,
                   Res.PreRARejectReason.c_str(), Res.PreRARejectOpName.c_str(),
                   Res.Error.c_str());
      std::exit(1);
    }
    CHECK(Res.Success);
    CHECK(Res.ShortCircuitedBeforeRA);
    CHECK(Res.Telemetry.ShortCircuitedBeforeRA);
    CHECK(Res.Telemetry.PreRAHookInvoked);
    CHECK(Res.Telemetry.PreRAHookAccepted);
    CHECK(Res.Telemetry.RARunCount == 0u);
    CHECK(Res.Telemetry.FrontendDecodeCount == 1u);
    CHECK(!Res.Telemetry.PostRA);
    CHECK(Res.WasmModuleBytes.empty());
    CHECK(Res.PreRAPayloadBytes.size() >= Wafex::ColdIR::kCir3HeaderBytes);
    CHECK(std::memcmp(Res.PreRAPayloadBytes.data(), Wafex::ColdIR::kCir3Magic, 4u) == 0);

    const auto PostCir = Oracle.ExportPostRA(EntryPC, static_cast<uint32_t>(Len), 16u);
    AssertDiffMatch(Name, Res.PreRAPayloadBytes, PostCir, EntryPC, InGpr, Mem,
                    ExpStatus, EntryPC + Len + 0x20ULL, ExpInsns, OutGpr);
  };

  // Part 1: Real Pre-RA CIR3 Hits (RARunCount == 0, FrontendDecodeCount == 1)
  {
    std::array<uint64_t, 16> In{}, Out{};
    In[7] = 0x1122334455667788ULL; In[6] = 0xaabbccddeeff0011ULL;
    RunPositive("MovCopy", kMovCopy, sizeof(kMovCopy), 0x51000000ULL, 3u, In, nullptr, WAFEX_CIR3_OK, Out);
    CHECK(Out[0] == In[7] && Out[1] == In[6]);
  }
  {
    std::array<uint64_t, 16> In{}, Out{};
    In[7] = 0xffffffffdeadbeefULL;
    RunPositive("ZeroExtConst", kZeroExtConst, sizeof(kZeroExtConst), 0x51001000ULL, 3u, In, nullptr, WAFEX_CIR3_OK, Out);
    CHECK(Out[0] == 0x00000000deadbeefULL && Out[1] == 0x0000000012345678ULL);
  }
  {
    std::array<uint64_t, 16> In{}, Out{};
    In[7] = 0x1000ULL; In[6] = 0x234ULL;
    RunPositive("LeaChain", kLeaChain, sizeof(kLeaChain), 0x51002000ULL, 4u, In, nullptr, WAFEX_CIR3_OK, Out);
    CHECK(Out[0] == 0x1254ULL && Out[1] == 0x1264ULL && Out[2] == 0x1264ULL);
  }
  {
    std::array<uint64_t, 16> In{}, Out{};
    In[7] = 0x0f0f0f0f12345678ULL;
    RunPositive("Not", kNot, sizeof(kNot), 0x51003000ULL, 3u, In, nullptr, WAFEX_CIR3_OK, Out);
    CHECK(Out[7] == ~In[7] && Out[0] == ~In[7]);
  }
  {
    MemState Mem {0x60000000ULL, std::vector<uint8_t>(16u, 0u), true};
    const uint64_t Magic = 0x0123456789abcdefULL;
    std::memcpy(Mem.Data.data() + 8u, &Magic, 8u);
    std::array<uint64_t, 16> In{}, Out{};
    In[7] = 0x60000000ULL;
    RunPositive("LoadMemHit", kLoadMem, sizeof(kLoadMem), 0x51004000ULL, 2u, In, &Mem, WAFEX_CIR3_OK, Out);
    CHECK(Out[0] == Magic);

    // Unmapped load fault -> exact rollback (GPRs preserved).
    Mem.AllowRead = false;
    std::array<uint64_t, 16> FaultOut{};
    In[0] = 0xfeedfacecafebeefULL;
    RunPositive("LoadMemFault", kLoadMem, sizeof(kLoadMem), 0x51004000ULL, 2u, In, &Mem, WAFEX_CIR3_ERR_MEM_READ_FAULT, FaultOut);
    CHECK(FaultOut[0] == In[0]);
  }

  // Register jumps must execute from the captured guest value, not a PC
  // embedded in the exported artifact. Compare the full frame with Post-RA.
  auto RunIndirect = [&](const char* Name, const uint8_t* Code, size_t Len,
                         uint64_t EntryPC, uint32_t Insns,
                         const std::array<uint64_t, 16>& In, uint64_t Target,
                         uint32_t Status, MemState* Mem = nullptr) {
    std::fprintf(stderr, "[STEP] indirect %s\n", Name);
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Res = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, Code, Len, EntryPC, EntryPC, 16u);
    CHECK(Res.Success && Res.ShortCircuitedBeforeRA);
    CHECK(Res.Telemetry.PreRAHookAccepted && Res.Telemetry.RARunCount == 0u);
    CHECK(Res.PreRAPayloadBytes.size() >= Wafex::ColdIR::kCir3HeaderBytes);
    CHECK(Res.PreRAPayloadBytes[32] == static_cast<uint8_t>(Wafex::ColdIR::Cir3TermKind::IndirectJmp));
    CHECK(Res.PreRAPayloadBytes[33] >= Wafex::ColdIR::kCir3TempSlotBase &&
          Res.PreRAPayloadBytes[33] <= Wafex::ColdIR::kCir3MaxTempSlot);
    CHECK(Res.Telemetry.ColdHeaderRelocations == 1u);
    CHECK(Res.Telemetry.ColdExpandedHeaderRelocations == 1u);
    const auto PostCir = Oracle.ExportPostRA(EntryPC, static_cast<uint32_t>(Len), 16u);
    std::array<uint64_t, 16> Out{};
    AssertDiffMatch(Name, Res.PreRAPayloadBytes, PostCir, EntryPC, In, Mem,
                    Status, Target, Insns, Out);
    if (Status != WAFEX_CIR3_OK) CHECK(Out == In);
  };
  {
    std::array<uint64_t, 16> In{};
    In[0] = 0x123456789abcULL;
    RunIndirect("jmp rax", kIndJmp, sizeof(kIndJmp), 0x51006000ULL, 1u, In, In[0], WAFEX_CIR3_OK);
    // Noncanonical targets must fail without committing architectural state.
    In[0] = 0x0000800000000000ULL;
    RunIndirect("noncanonical rax", kIndJmp, sizeof(kIndJmp), 0x51006000ULL, 1u, In, In[0],
                WAFEX_CIR3_ERR_BAD_RET_RIP);
  }
  {
    std::array<uint64_t, 16> In{};
    In[11] = 0x76543210abcULL;
    RunIndirect("jmp r11", kIndJmpR11, sizeof(kIndJmpR11), 0x53007000ULL, 1u, In, In[11], WAFEX_CIR3_OK);
    In[7] = 0x456789abcdefULL;
    RunIndirect("mov then jmp", kMovIndJmp, sizeof(kMovIndJmp), 0x53008000ULL, 2u, In, In[7], WAFEX_CIR3_OK);
  }

  {
    MemState Mem {0x60000000ULL, std::vector<uint8_t>(16u, 0u), true};
    const uint64_t Target = 0x23456789abcdULL;
    std::memcpy(Mem.Data.data(), &Target, sizeof(Target));
    std::memcpy(Mem.Data.data() + 8u, &Target, sizeof(Target));
    std::array<uint64_t, 16> In{};
    In[0] = Mem.Base;
    In[7] = Mem.Base;
    RunIndirect("jmp [rax]", kIndJmpMem, sizeof(kIndJmpMem), 0x5300b000ULL, 1u,
                In, Target, WAFEX_CIR3_OK, &Mem);
    CHECK(Mem.ReadCalls == 2u && Mem.LastReadAddr == Mem.Base && Mem.LastReadWidth == 8u);
    Mem.ReadCalls = 0u;
    RunIndirect("jmp [rdi+8]", kIndJmpDisp, sizeof(kIndJmpDisp), 0x5300c000ULL, 1u,
                In, Target, WAFEX_CIR3_OK, &Mem);
    CHECK(Mem.ReadCalls == 2u && Mem.LastReadAddr == Mem.Base + 8u && Mem.LastReadWidth == 8u);

    Mem.AllowRead = false;
    Mem.ReadCalls = 0u;
    RunIndirect("fault [rdi+8]", kIndJmpDisp, sizeof(kIndJmpDisp), 0x5300c000ULL, 1u,
                In, 0u, WAFEX_CIR3_ERR_MEM_READ_FAULT, &Mem);
    CHECK(Mem.ReadCalls == 2u && Mem.LastReadAddr == Mem.Base + 8u && Mem.LastReadWidth == 8u);

    Mem.AllowRead = true;
    const uint64_t BadTarget = 0x0000800000000000ULL;
    std::memcpy(Mem.Data.data() + 8u, &BadTarget, sizeof(BadTarget));
    RunIndirect("noncanonical [rdi+8]", kIndJmpDisp, sizeof(kIndJmpDisp), 0x5300c000ULL, 1u,
                In, 0u, WAFEX_CIR3_ERR_BAD_RET_RIP, &Mem);

    Mem.ReadCalls = 0u;
    In[7] = Mem.Base + 0xff4u;
    RunIndirect("page crossing [rdi+8]", kIndJmpDisp, sizeof(kIndJmpDisp), 0x5300c000ULL, 1u,
                In, 0u, WAFEX_CIR3_ERR_BAD_EA, &Mem);
    CHECK(Mem.ReadCalls == 0u);
  }

  // The Post-RA CIR exporter does not support indirect CALL. Check the
  // architectural effects directly, including a target aliased with the
  // pushed return slot, faults and a rebased return literal.
  enum class CallTarget { Rax, Rsp, Memory, StackAlias };
  auto RunCall = [&](const uint8_t* Code, size_t Len, uint64_t PC, CallTarget Kind) {
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Res = Compiler.CompileRegion(FEXCore::GuestArch::X86_64, Code, Len, PC, PC, 16u);
    if (!Res.Success || !Res.ShortCircuitedBeforeRA) {
      std::fprintf(stderr, "INDIRECT CALL DECLINED pc=%llx reason=%s/%s\n",
                   (unsigned long long)PC, Res.PreRARejectReason.c_str(), Res.PreRARejectOpName.c_str());
      std::exit(1);
    }
    CHECK(Res.Telemetry.PreRAHookAccepted && Res.Telemetry.RARunCount == 0u);
    CHECK(Res.PreRAPayloadBytes.size() >= Wafex::ColdIR::kCir3HeaderBytes);
    CHECK(Res.PreRAPayloadBytes[32] == static_cast<uint8_t>(Wafex::ColdIR::Cir3TermKind::IndirectJmp));
    CHECK(Res.Telemetry.ColdExpandedHeaderRelocations == 1u);
    CHECK(Res.Telemetry.ColdBodyRelocations.Count >= 1u);
    const bool HasMemoryTarget = Kind == CallTarget::Memory || Kind == CallTarget::StackAlias;
    constexpr uint64_t Base = 0x60000000ULL;
    constexpr uint64_t Target = 0x123456789abcULL;
    constexpr uint64_t BadTarget = 0x0000800000000000ULL;
    std::array<uint64_t, 16> In{}, Out{};
    In[4] = Base + 64u;
    In[0] = Target;
    In[7] = Base + 8u;
    const uint64_t TargetAddr = Kind == CallTarget::StackAlias ? In[4] - 8u : In[7] + 8u;
    const uint64_t ActualTarget = Kind == CallTarget::Rsp ? In[4] : Target;
    for (unsigned Case = 0u; Case < (HasMemoryTarget ? 5u : 4u); ++Case) {
      // RSP itself is a valid stack address; its noncanonical case would
      // instead test a bad stack address. Other targets can vary separately.
      if (Case == 1u && Kind == CallTarget::Rsp) continue;
      MemState Mem {Base, std::vector<uint8_t>(96u, 0x5au), true};
      Mem.AllowWrite = Case != 2u;
      Mem.AllowCommit = Case != 3u;
      Mem.AllowRead = Case != 4u;
      auto Regs = In;
      if (Case == 1u) Regs[0] = BadTarget;
      const uint64_t StoredTarget = Case == 1u ? BadTarget : Target;
      if (HasMemoryTarget) std::memcpy(Mem.Data.data() + (TargetAddr - Base), &StoredTarget, 8u);
      const auto Before = Mem.Data;
      int Rc = -1;
      const auto Exec = ExecCir3(Res.PreRAPayloadBytes, PC, Regs, &Mem, &Rc, Out);
      const uint32_t Expected = Case == 1u ? WAFEX_CIR3_ERR_BAD_RET_RIP :
          Case == 2u ? WAFEX_CIR3_ERR_MEM_PROBE_FAULT :
          Case == 3u ? WAFEX_CIR3_ERR_MEM_WRITE_FAULT :
          Case == 4u ? WAFEX_CIR3_ERR_MEM_READ_FAULT : WAFEX_CIR3_OK;
      CHECK(Exec.status == Expected && !!Rc == (Expected == WAFEX_CIR3_OK));
      CHECK(Mem.ReadCalls == (HasMemoryTarget ? 1u : 0u));
      if (HasMemoryTarget) CHECK(Mem.LastReadAddr == TargetAddr && Mem.LastReadWidth == 8u);
      if (Expected == WAFEX_CIR3_OK) {
        auto ExpectedRegs = Regs;
        ExpectedRegs[4] -= 8u;
        CHECK(Out == ExpectedRegs && Exec.next_rip == ActualTarget && Exec.taken == 1u &&
              Exec.completed_insns == 1u && Exec.committed_store == 1u);
        auto ExpectedMem = Before;
        const uint64_t Ret = PC + Len;
        std::memcpy(ExpectedMem.data() + 56u, &Ret, 8u);
        CHECK(Mem.Data == ExpectedMem && Mem.ProbeCalls == 1u && Mem.WriteCalls == 1u);
      } else {
        CHECK(Out == Regs && Mem.Data == Before && !Exec.completed_insns && !Exec.next_rip &&
              !Exec.committed_store && !Exec.taken);
        CHECK(Mem.WriteCalls == (Case == 3u ? 1u : 0u));
        if (Case == 4u) CHECK(Mem.ProbeCalls == 0u);
      }
    }
    // Replay at a new PC with only the proven entry and return literal fixed
    // up. The dynamic target must remain the original runtime value.
    auto Rebased = Res.PreRAPayloadBytes;
    constexpr uint64_t Delta = 0x100000ULL;
    const uint64_t NewPC = PC + Delta;
    std::memcpy(Rebased.data() + 8u, &NewPC, 8u);
    for (uint8_t I = 0; I < Res.Telemetry.ColdBodyRelocations.Count; ++I) {
      const auto Fix = Res.Telemetry.ColdBodyRelocations.Entries[I];
      CHECK(Fix.Width == 8u && static_cast<size_t>(Fix.Offset) + 8u <= Rebased.size());
      uint64_t Value = 0u;
      std::memcpy(&Value, Rebased.data() + Fix.Offset, 8u);
      Value += Delta;
      std::memcpy(Rebased.data() + Fix.Offset, &Value, 8u);
    }
    MemState Mem {Base, std::vector<uint8_t>(96u, 0u), true};
    Mem.AllowWrite = true;
    if (HasMemoryTarget) std::memcpy(Mem.Data.data() + (TargetAddr - Base), &Target, 8u);
    int Rc = -1;
    const auto Exec = ExecCir3(Rebased, NewPC, In, &Mem, &Rc, Out);
    uint64_t SavedReturn = 0u;
    std::memcpy(&SavedReturn, Mem.Data.data() + 56u, 8u);
    CHECK(Rc == 1 && Exec.status == WAFEX_CIR3_OK && Exec.next_rip == ActualTarget &&
          Out[4] == In[4] - 8u && SavedReturn == NewPC + Len);
    CHECK(Mem.ReadCalls == (HasMemoryTarget ? 1u : 0u));
  };
  RunCall(kIndCall, sizeof(kIndCall), 0x6f12c0010000ULL, CallTarget::Rax);
  RunCall(kIndCallRsp, sizeof(kIndCallRsp), 0x6f12c0020000ULL, CallTarget::Rsp);
  RunCall(kIndCallMem, sizeof(kIndCallMem), 0x6f12c0030000ULL, CallTarget::Memory);
  RunCall(kIndCallAlias, sizeof(kIndCallAlias), 0x6f12c0040000ULL, CallTarget::StackAlias);

  // Force entry-derived address arithmetic and entry-relative memory offsets
  // into real CIR records. Rebase the compiler's exact fixups and check the
  // loads, store and exit against the new address space, including faults.
  {
    constexpr uint64_t PC = 0x51000000ULL, Delta = 0x100000ULL;
    constexpr uint64_t Magic = 0x123456789abcdef0ULL;
    for (unsigned Form = 0; Form < 3u; ++Form) {
      const auto R = ExportAddressOperands(PC, Form);
      CHECK(R.Success && R.ExpandedHeaderRelocations == 5u && R.BodyRelocations.Count == 3u);
      for (uint64_t Shift : std::array<uint64_t, 2>{0u, Delta}) {
        auto Bytes = R.Cir3Bytes;
        const uint64_t NewPC = PC + Shift;
        // Header bits 0..2 describe the entry, fallthrough and taken RIP.
        // The direct branch target is not one of the body fixups.
        for (unsigned I = 0; I != 3u; ++I) {
          if (!(R.ExpandedHeaderRelocations & (1u << I))) continue;
          uint64_t Value = 0;
          std::memcpy(&Value, Bytes.data() + 8u * (I + 1u), 8u);
          Value += Shift;
          std::memcpy(Bytes.data() + 8u * (I + 1u), &Value, 8u);
        }
        for (uint8_t I = 0; I < R.BodyRelocations.Count; ++I) {
          const auto F = R.BodyRelocations.Entries[I];
          CHECK(F.Width == 8u && static_cast<size_t>(F.Offset) + 8u <= Bytes.size());
          uint64_t V = 0u;
          std::memcpy(&V, Bytes.data() + F.Offset, 8u);
          V += Shift;
          std::memcpy(Bytes.data() + F.Offset, &V, 8u);
        }
        std::array<uint64_t, 16> In{}, Out{};
        In[0] = 0xfeedfacecafebeefULL;
        for (unsigned Case = 0; Case < 3u; ++Case) {
          MemState Mem {NewPC + 0x10u, std::vector<uint8_t>(0x50u, 0u), Case != 1u};
          Mem.AllowWrite = Case != 2u;
          std::memcpy(Mem.Data.data() + 0x10u, &Magic, 8u);
          const auto Before = Mem.Data;
          int Rc = -1;
          bool Unchanged = false;
          const auto Exec = ExecCir3(Bytes, NewPC, In, &Mem, &Rc, Out, nullptr, nullptr, &Unchanged);
          CHECK(Out == In);
          if (Case == 0u) {
            uint64_t Saved = 0u;
            std::memcpy(&Saved, Mem.Data.data() + 0x30u, 8u);
            CHECK(Rc == 1 && Exec.status == WAFEX_CIR3_OK && Exec.next_rip == NewPC + 0x60u);
            CHECK(Exec.completed_insns == 1u && Saved == Magic);
            CHECK(Mem.ReadCalls == 2u && Mem.LastReadAddr == NewPC + 0x20u);
            CHECK(Mem.ProbeCalls && Mem.WriteCalls);
          } else {
            CHECK(Rc == 0 && Unchanged && Mem.Data == Before && !Mem.WriteCalls);
            CHECK(Exec.status == (Case == 1u ? WAFEX_CIR3_ERR_MEM_READ_FAULT : WAFEX_CIR3_ERR_MEM_PROBE_FAULT));
            CHECK(Mem.ReadCalls == (Case == 1u ? 1u : 2u));
            CHECK((Case == 1u) ? !Mem.ProbeCalls : !!Mem.ProbeCalls);
          }
        }
      }
    }
    // A coefficient other than one, or a scaled entry offset, must not
    // acquire the same delta-only relocation proof.
    for (unsigned Form : {3u, 4u}) {
      const auto R = ExportAddressOperands(PC, Form);
      CHECK(R.Success && R.ExpandedHeaderRelocations == 0u);
    }
    const auto Scaled = ExportAddressOperands(PC, 0u, 2u);
    CHECK(Scaled.Success && Scaled.ExpandedHeaderRelocations == 0u);
  }

  // Alignment checks must run before data access, even for an unmapped
  // address. Compare the entire vector state and the faulted frame with Post-RA.
  auto RunAlignedMove = [&](bool Store, bool RequireAlign, bool Allowed, uint64_t Offset,
                            uint32_t Status, uint64_t EntryPC) {
    const uint8_t* Code = Store ? kMovapsStore : (RequireAlign ? kMovapsLoad : kMovupsLoad);
    constexpr size_t Len = sizeof(kMovapsLoad);
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Res = Compiler.CompileRegion(FEXCore::GuestArch::X86_64, Code, Len, EntryPC, EntryPC, 16u);
    CHECK(Res.Success && Res.ShortCircuitedBeforeRA && Res.Telemetry.RARunCount == 0u);
    CHECK(Res.PreRAPayloadBytes.size() >= Wafex::ColdIR::kCir3HeaderBytes);
    CHECK((Res.PreRAPayloadBytes.size() - Wafex::ColdIR::kCir3HeaderBytes) %
          Wafex::ColdIR::kCir3RecordBytes == 0u);
    unsigned Checks = 0;
    for (size_t I = Wafex::ColdIR::kCir3HeaderBytes; I < Res.PreRAPayloadBytes.size();
         I += Wafex::ColdIR::kCir3RecordBytes) {
      if (Res.PreRAPayloadBytes[I] != static_cast<uint8_t>(Wafex::ColdIR::Cir3Op::CheckAlign)) continue;
      ++Checks;
      uint64_t Align = 0u;
      std::memcpy(&Align, Res.PreRAPayloadBytes.data() + I + 8u, sizeof(Align));
      CHECK(Align == 16u);
    }
#if defined(ARCHITECTURE_wasm64)
    CHECK(Checks == (RequireAlign ? 1u : 0u));
#else
    // FEX emits WasmCheckAlignment only for the wasm64 target.
    CHECK(Checks == 0u);
#endif
    const auto PostCir = Oracle.ExportPostRA(EntryPC, Len, 16u);
    MemState PreMem {0x60000000ULL, std::vector<uint8_t>(64u), Allowed};
    PreMem.AllowWrite = Allowed;
    for (size_t I = 0; I < PreMem.Data.size(); ++I) PreMem.Data[I] = static_cast<uint8_t>(0x80u + I);
    const auto OriginalMem = PreMem.Data;
    MemState PostMem = PreMem;
    std::array<uint64_t, 16> In{}, PreGpr{}, PostGpr{};
    In[7] = PreMem.Base + Offset;
    XmmFrame InXmm{}, PreXmm{}, PostXmm{};
    for (size_t I = 0; I < InXmm.size(); ++I) InXmm[I] = static_cast<uint8_t>(I ^ 0x5au);
    int PreRc = -1, PostRc = -1;
    bool PreUnchanged = false, PostUnchanged = false;
    const auto Pre = ExecCir3(Res.PreRAPayloadBytes, EntryPC, In, &PreMem, &PreRc, PreGpr,
                              &InXmm, &PreXmm, &PreUnchanged);
    const auto Post = ExecCir3(PostCir, EntryPC, In, &PostMem, &PostRc, PostGpr,
                               &InXmm, &PostXmm, &PostUnchanged);
    CHECK(PreRc == PostRc && Pre.status == Status && Post.status == Status);
    CHECK(Pre.next_rip == Post.next_rip && Pre.completed_insns == Post.completed_insns);
    CHECK(PreGpr == PostGpr && PreGpr == In && PreXmm == PostXmm && PreMem.Data == PostMem.Data);
    if (Status == WAFEX_CIR3_OK) {
      CHECK(PreRc == 1 && Pre.completed_insns == 2u && Pre.next_rip == EntryPC + Len + 0x20u);
      if (Store) {
        CHECK(PreXmm == InXmm && std::memcmp(PreMem.Data.data() + Offset, InXmm.data(), 16u) == 0);
        CHECK(PreMem.ProbeCalls && PreMem.WriteCalls && PostMem.ProbeCalls && PostMem.WriteCalls);
      } else {
        XmmFrame Expected = InXmm;
        std::memcpy(Expected.data(), OriginalMem.data() + Offset, 16u);
        CHECK(PreXmm == Expected && PreMem.Data == OriginalMem && PreMem.ReadCalls && PostMem.ReadCalls);
      }
    } else {
      CHECK(PreRc == 0 && PreUnchanged && PostUnchanged && PreXmm == InXmm);
      CHECK(PreMem.Data == OriginalMem && !PreMem.WriteCalls && !PostMem.WriteCalls);
      if (RequireAlign && Offset == 1u) {
        CHECK(!PreMem.ReadCalls && !PreMem.ProbeCalls && !PostMem.ReadCalls && !PostMem.ProbeCalls);
      } else if (Store) {
        CHECK(PreMem.ProbeCalls && PostMem.ProbeCalls);
      } else {
        CHECK(PreMem.ReadCalls && PostMem.ReadCalls);
      }
    }
  };
  RunAlignedMove(false, true, true, 0u, WAFEX_CIR3_OK, 0x51010000ULL);
  RunAlignedMove(true, true, true, 0u, WAFEX_CIR3_OK, 0x51011000ULL);
#if defined(ARCHITECTURE_wasm64)
  RunAlignedMove(false, true, false, 1u, WAFEX_CIR3_ERR_MEM_PROBE_FAULT, 0x51012000ULL);
  RunAlignedMove(true, true, false, 1u, WAFEX_CIR3_ERR_MEM_PROBE_FAULT, 0x51013000ULL);
#endif
  RunAlignedMove(false, true, false, 0u, WAFEX_CIR3_ERR_MEM_READ_FAULT, 0x51014000ULL);
  RunAlignedMove(true, true, false, 0u, WAFEX_CIR3_ERR_MEM_PROBE_FAULT, 0x51015000ULL);
  RunAlignedMove(false, false, true, 1u, WAFEX_CIR3_OK, 0x51016000ULL);

#if defined(ARCHITECTURE_wasm64)
  // A PC-relative constant folded by the alignment check cannot retain a
  // relocation proof for that check. Recompile at a differently aligned PC.
  {
    constexpr uint64_t PC = 0x51020000ULL;
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Aligned = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kMovapsRip, sizeof(kMovapsRip), PC, PC, 16u);
    CHECK(Aligned.Success && Aligned.ShortCircuitedBeforeRA);
    bool HasCheck = false;
    for (size_t I = Wafex::ColdIR::kCir3HeaderBytes; I < Aligned.PreRAPayloadBytes.size();
         I += Wafex::ColdIR::kCir3RecordBytes) {
      HasCheck |= Aligned.PreRAPayloadBytes[I] == static_cast<uint8_t>(Wafex::ColdIR::Cir3Op::CheckAlign);
    }
    if (!HasCheck) {
      CHECK(Aligned.Telemetry.ColdHeaderRelocations == 0u &&
            Aligned.Telemetry.ColdExpandedHeaderRelocations == 0u);
    }
    const auto Misaligned = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kMovapsRip, sizeof(kMovapsRip), PC + 1u, PC + 1u, 16u);
    CHECK(Misaligned.Success);
    if (Misaligned.ShortCircuitedBeforeRA) {
      MemState Mem {PC + 17u, std::vector<uint8_t>(32u), false};
      std::array<uint64_t, 16> In{}, Out{};
      int Rc = -1;
      bool Unchanged = false;
      const auto Fault = ExecCir3(Misaligned.PreRAPayloadBytes, PC + 1u, In, &Mem, &Rc, Out,
                                  nullptr, nullptr, &Unchanged);
      CHECK(Rc == 0 && Fault.status == WAFEX_CIR3_ERR_MEM_PROBE_FAULT && Unchanged && !Mem.ReadCalls);
    } else {
      CHECK(Misaligned.Telemetry.PostRA && !Misaligned.PreRARejectReason.empty());
    }
  }

#endif

  // RIP-relative PLT transfers read the pointer at runtime. Only the address
  // literal (and the pushed return for CALL) may move with the code.
  static constexpr std::array<int32_t, 2> Disps = {0x1234, -0x1234};
  for (unsigned Kind = 0u; Kind < 2u; ++Kind) {
    for (const int32_t Disp : Disps) {
      const bool Call = Kind != 0u;
      const uint64_t PC = 0x53020000ULL + Kind * 0x2000ULL + (Disp < 0 ? 0x1000ULL : 0ULL);
      std::array<uint8_t, sizeof(kIndJmpRip)> Code {};
      static_assert(sizeof(kIndJmpRip) == sizeof(kIndCallRip));
      std::memcpy(Code.data(), Call ? kIndCallRip : kIndJmpRip, Code.size());
      const uint32_t RawDisp = static_cast<uint32_t>(Disp);
      for (unsigned B = 0u; B < 4u; ++B) Code[2u + B] = static_cast<uint8_t>(RawDisp >> (8u * B));
      const uint64_t Cell = static_cast<uint64_t>(static_cast<int64_t>(PC + Code.size()) + Disp);
      const uint64_t Base = Cell - 16u;
      Compiler.SetPreRACir3Mode({true, false, false, false});
      const auto Res = Compiler.CompileRegion(
          FEXCore::GuestArch::X86_64, Code.data(), Code.size(), PC, PC, 16u);
      if (!Res.Success || !Res.ShortCircuitedBeforeRA) {
        std::fprintf(stderr, "RIP INDIRECT FAILED: call=%u disp=%d reason=%s/%s\n",
                     Kind, Disp, Res.PreRARejectReason.c_str(), Res.PreRARejectOpName.c_str());
        std::exit(1);
      }
      CHECK(Res.Telemetry.PreRAHookAccepted && Res.Telemetry.RARunCount == 0u);
      CHECK(Res.PreRAPayloadBytes.size() >= Wafex::ColdIR::kCir3HeaderBytes);
      CHECK(Res.PreRAPayloadBytes[32] == static_cast<uint8_t>(Wafex::ColdIR::Cir3TermKind::IndirectJmp));
      CHECK(Res.PreRAPayloadBytes[33] >= Wafex::ColdIR::kCir3TempSlotBase &&
            Res.PreRAPayloadBytes[33] <= Wafex::ColdIR::kCir3MaxTempSlot);
      CHECK(Res.Telemetry.ColdHeaderRelocations == 0u);
      CHECK(Res.Telemetry.ColdExpandedHeaderRelocations == 1u);
      CHECK(Res.Telemetry.ColdBodyRelocations.Count == (Call ? 2u : 1u));
      std::array<uint64_t, 16> In {}, Out {};
      In[4] = Base + 64u;
      constexpr uint64_t Target = 0x123456789abcULL;
      constexpr uint64_t OtherTarget = 0x23456789abcdULL;
      constexpr uint64_t BadTarget = 0x0000800000000000ULL;
      for (unsigned Case = 0u; Case < 5u; ++Case) {
        if (!Call && Case > 2u) continue;
        MemState Mem {Base, std::vector<uint8_t>(96u, 0x5au), true};
        Mem.AllowWrite = Case != 3u;
        Mem.AllowCommit = Case != 4u;
        Mem.AllowRead = Case != 2u;
        const uint64_t Value = Case == 1u ? BadTarget : Target;
        std::memcpy(Mem.Data.data() + 16u, &Value, 8u);
        const auto Before = Mem.Data;
        int Rc = -1;
        const auto Exec = ExecCir3(Res.PreRAPayloadBytes, PC, In, &Mem, &Rc, Out);
        const uint32_t Expected = Case == 1u ? WAFEX_CIR3_ERR_BAD_RET_RIP :
            Case == 2u ? WAFEX_CIR3_ERR_MEM_READ_FAULT :
            Case == 3u ? WAFEX_CIR3_ERR_MEM_PROBE_FAULT :
            Case == 4u ? WAFEX_CIR3_ERR_MEM_WRITE_FAULT : WAFEX_CIR3_OK;
        CHECK(Exec.status == Expected && !!Rc == (Expected == WAFEX_CIR3_OK));
        CHECK(Mem.ReadCalls == 1u && Mem.LastReadAddr == Cell && Mem.LastReadWidth == 8u);
        if (Expected == WAFEX_CIR3_OK) {
          auto ExpectedRegs = In;
          auto ExpectedMem = Before;
          if (Call) {
            ExpectedRegs[4] -= 8u;
            const uint64_t Return = PC + Code.size();
            std::memcpy(ExpectedMem.data() + 56u, &Return, 8u);
          }
          CHECK(Out == ExpectedRegs && Mem.Data == ExpectedMem && Exec.next_rip == Target &&
                Exec.completed_insns == 1u && Exec.committed_store == (Call ? 1u : 0u));
          CHECK(Mem.ProbeCalls == (Call ? 1u : 0u) && Mem.WriteCalls == (Call ? 1u : 0u));
        } else {
          CHECK(Out == In && Mem.Data == Before && !Exec.completed_insns && !Exec.next_rip &&
                !Exec.committed_store && !Exec.taken);
          CHECK(Mem.WriteCalls == (Case == 4u ? 1u : 0u));
          if (Case == 2u) CHECK(Mem.ProbeCalls == 0u);
        }
      }
      // Move the code and pointer cell together; the pointer's contents are
      // deliberately different from the old target and must not be rebased.
      constexpr uint64_t Delta = 0x100000ULL;
      auto Rebased = Res.PreRAPayloadBytes;
      const uint64_t NewPC = PC + Delta;
      std::memcpy(Rebased.data() + 8u, &NewPC, 8u);
      for (uint8_t I = 0u; I < Res.Telemetry.ColdBodyRelocations.Count; ++I) {
        const auto Fix = Res.Telemetry.ColdBodyRelocations.Entries[I];
        CHECK(Fix.Width == 8u && Fix.Offset >= Wafex::ColdIR::kCir3HeaderBytes + 8u &&
              static_cast<size_t>(Fix.Offset) + 8u <= Rebased.size());
        const size_t Rec = Fix.Offset - 8u;
        CHECK((Rec - Wafex::ColdIR::kCir3HeaderBytes) % Wafex::ColdIR::kCir3RecordBytes == 0u &&
              Rebased[Rec] == static_cast<uint8_t>(Wafex::ColdIR::Cir3Op::Const) &&
              Rebased[Rec + 1u] == 8u && Rebased[Rec + 5u] == Wafex::ColdIR::kCir3FlagImmMode);
        uint64_t Value = 0u;
        std::memcpy(&Value, Rebased.data() + Fix.Offset, 8u);
        CHECK(Value != Target && Value != OtherTarget);
        Value += Delta;
        std::memcpy(Rebased.data() + Fix.Offset, &Value, 8u);
      }
      MemState Moved {Base + Delta, std::vector<uint8_t>(96u, 0u), true};
      Moved.AllowWrite = true;
      std::memcpy(Moved.Data.data() + 16u, &OtherTarget, 8u);
      auto MovedIn = In;
      MovedIn[4] += Delta;
      int Rc = -1;
      const auto Exec = ExecCir3(Rebased, NewPC, MovedIn, &Moved, &Rc, Out);
      CHECK(Rc == 1 && Exec.status == WAFEX_CIR3_OK && Exec.next_rip == OtherTarget);
      CHECK(Moved.ReadCalls == 1u && Moved.LastReadAddr == Cell + Delta);
      auto ExpectedRegs = MovedIn;
      if (Call) {
        ExpectedRegs[4] -= 8u;
        uint64_t SavedReturn = 0u;
        std::memcpy(&SavedReturn, Moved.Data.data() + 56u, 8u);
        CHECK(SavedReturn == NewPC + Code.size());
      }
      CHECK(Out == ExpectedRegs);
    }
  }

  // Part 2: Real Pre-RA Declines -> Same-IR Single-RA Fallback (RARunCount == 1, FrontendDecodeCount == 1)
  auto RunDecline = [&](const char* Name, const uint8_t* Code, size_t Len, uint64_t EntryPC) {
    std::fprintf(stderr, "[STEP] decline %s\n", Name);
    std::fflush(stderr);
    Compiler.SetPreRACir3Mode({false, false, false, false});
    const auto Base = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, Code, Len, EntryPC, EntryPC, 16u);
    CHECK(Base.Success && Base.Telemetry.PostRA && Base.Telemetry.RARunCount == 1u);

    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Dec = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, Code, Len, EntryPC, EntryPC, 16u);
    CHECK(Dec.Success);
    CHECK(!Dec.ShortCircuitedBeforeRA);
    CHECK(!Dec.Telemetry.ShortCircuitedBeforeRA);
    CHECK(Dec.Telemetry.PreRAHookInvoked);
    CHECK(!Dec.Telemetry.PreRAHookAccepted);
    CHECK(Dec.Telemetry.FrontendDecodeCount == 1u);
    CHECK(Dec.Telemetry.RARunCount == 1u);
    CHECK(Dec.Telemetry.PostRA);
    CHECK(!Dec.PreRARejectReason.empty());
    CHECK(Dec.PreRAPayloadBytes.empty());
    CHECK(Dec.WasmModuleBytes == Base.WasmModuleBytes);
    return Base;
  };

  const auto RdtscBase = RunDecline("kRdtsc", kRdtsc, sizeof(kRdtsc), 0x51005000ULL);
  // An absolute SIB address is neither a register nor an entry-relative
  // address. It must not acquire a relocation proof merely by matching a PC.
  static constexpr uint8_t kIndJmpAbsolute[] = {0xff, 0x24, 0x25, 0x78, 0x56, 0x34, 0x12};
  (void)RunDecline("jmp [absolute]", kIndJmpAbsolute, sizeof(kIndJmpAbsolute), 0x53009000ULL);

  // Boundary declines: Pre-RA hook must reject BEFORE invoking ExportPreRAToCIR3.
  std::fprintf(stderr, "[STEP] boundary cross-page\n"); std::fflush(stderr);
  static constexpr uint8_t kCrossPage[] = {
      0x48u, 0x89u, 0xf8u, 0x48u, 0x01u, 0xf0u,
      0x48u, 0xb8u, 0x78u, 0x56u, 0x34u, 0x12u, 0x00u, 0x00u, 0x00u, 0x00u, 0xc3u,
  };
  static constexpr uint8_t kTruncated[] = {0x48u, 0x89u, 0xf8u, 0x48u, 0xb8u};
  Compiler.SetPreRACir3Mode({true, false, false, false});
  const auto Cross = Compiler.CompileRegion(
      FEXCore::GuestArch::X86_64, kCrossPage, sizeof(kCrossPage), 0x51008ff9ULL, 0x51008ff9ULL, 16u);
  CHECK(Cross.Success && !Cross.ShortCircuitedBeforeRA && !Cross.Telemetry.PreRAHookInvoked);
  CHECK(Cross.Telemetry.RARunCount == 1u && Cross.Telemetry.PostRA);
  std::fprintf(stderr, "[STEP] boundary truncated\n"); std::fflush(stderr);
  const auto Trunc = Compiler.CompileRegion(
      FEXCore::GuestArch::X86_64, kTruncated, sizeof(kTruncated), 0x5100a000ULL, 0x5100a000ULL, 16u);
  CHECK(!Trunc.ShortCircuitedBeforeRA && !Trunc.Telemetry.PreRAHookInvoked);

  // Part 3: Real ColdFrontendReuseCache Producer -> Consumer inside GuestIRCompiler
  std::fprintf(stderr, "[STEP] part3 producer\n"); std::fflush(stderr);
  {
    ColdFrontendReuseCache Cache(16u);
    constexpr uint64_t kSess = 101u, kEpoch = 7u, kAuth = 3u;
    constexpr uint64_t kRdtscPC = 0x51005000ULL;

    // Producer: cold-probe decline stores real deep-copied IRListView snapshot.
    Compiler.SetColdFrontendReuseCache(&Cache, kSess, kEpoch, kAuth);
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Prod = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kRdtscPC, kRdtscPC, 16u);
    CHECK(Prod.Success && !Prod.ShortCircuitedBeforeRA && Prod.Telemetry.PreRAHookInvoked);
    CHECK(Prod.Telemetry.FrontendDecodeCount == 1u && Prod.Telemetry.RARunCount == 1u);
    CHECK(Cache.Size() == 1u);

    // Negative anti-masquerade check: MultiBlock query must REJECT (leave entry intact).
    ColdFrontendReuseKey BadKey {};
    BadKey.GuestArch = static_cast<uint8_t>(FEXCore::GuestArch::X86_64);
    BadKey.EntryPC = kRdtscPC; BadKey.BasePC = kRdtscPC;
    BadKey.RegionCodeSize = sizeof(kRdtsc); BadKey.DecodedBytes = sizeof(kRdtsc);
    BadKey.GuestBytes.assign(kRdtsc, kRdtsc + sizeof(kRdtsc));
    BadKey.MaxInstructions = 16u; BadKey.EnableMultiblock = true;
    BadKey.ReadOnlyMemory = false; BadKey.TrapFlagOrSingleStep = false;
    BadKey.AddressMode = static_cast<uint8_t>(Wafex::GuestIR::WasmAddressMode::Mem64Table64);
    BadKey.RegionKind = FrontendRegionKind::MultiBlockJIT;
    BadKey.CodePageEpoch = kEpoch; BadKey.PageAuthFlags = kAuth; BadKey.SessionId = kSess;
    ColdFrontendArtifact DummyArt {};
    ReuseRejectReason Reason = ReuseRejectReason::None;
    CHECK(!Cache.Peek(BadKey, DummyArt, Reason) && Reason == ReuseRejectReason::MultiblockMismatch);
    BadKey.EnableMultiblock = false; BadKey.RegionKind = FrontendRegionKind::SingleBlockJIT;
    BadKey.GuestBytes[0] ^= 0x01u;
    CHECK(!Cache.Peek(BadKey, DummyArt, Reason) && Reason == ReuseRejectReason::BytesMismatch);
    BadKey.GuestBytes[0] ^= 0x01u; BadKey.CodePageEpoch = kEpoch + 1u;
    CHECK(!Cache.Peek(BadKey, DummyArt, Reason) && Reason == ReuseRejectReason::EpochMismatch);
    BadKey.CodePageEpoch = kEpoch; BadKey.PageAuthFlags = kAuth ^ 1u;
    CHECK(!Cache.Peek(BadKey, DummyArt, Reason) && Reason == ReuseRejectReason::PageAuthMismatch);
    BadKey.PageAuthFlags = kAuth; BadKey.SessionId = kSess + 1u;
    CHECK(!Cache.Peek(BadKey, DummyArt, Reason) && Reason == ReuseRejectReason::SessionMismatch);

    // Consumer: immediate single-block JIT fallback reuses snapshot with 0 decode, 0 RA.
    std::fprintf(stderr, "[STEP] part3 consumer\n"); std::fflush(stderr);
    Compiler.SetPreRACir3Mode({false, false, false, false});
    const auto Reused = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kRdtscPC, kRdtscPC, 16u);
    CHECK(Reused.Success);
    CHECK(Reused.Telemetry.ReusedFrontendIR);
    CHECK(Reused.Telemetry.FrontendDecodeCount == 0u);
    CHECK(Reused.Telemetry.RARunCount == 0u);
    CHECK(Reused.Telemetry.PostRA);
    CHECK(Reused.WasmModuleBytes == RdtscBase.WasmModuleBytes);
    CHECK(Cache.Stats().Hits == 1u);
    CHECK(Cache.Size() == 0u); // one-shot consumed

    // Second fallback misses and recompiles cleanly.
    std::fprintf(stderr, "[STEP] part3 miss\n"); std::fflush(stderr);
    const auto Miss = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kRdtscPC, kRdtscPC, 16u);
    CHECK(Miss.Success && !Miss.Telemetry.ReusedFrontendIR);
    CHECK(Miss.Telemetry.FrontendDecodeCount == 1u && Miss.Telemetry.RARunCount == 1u);
    CHECK(Miss.WasmModuleBytes == RdtscBase.WasmModuleBytes);
    Compiler.SetColdFrontendReuseCache(nullptr);
  }

  // Part 4: Common-Frontend Cross-Mode Reuse (closed single-block decline ->
  // multiblock+tail_chaining JIT with backend options preserved; open block rejected).
  std::fprintf(stderr, "[STEP] part4 common-frontend\n"); std::fflush(stderr);
  {
    Wafex::GuestIR::ColdProbeFallbackReuseSession Session(16u);
    constexpr uint64_t kSess = 202u, kEpoch = 11u, kAuth = 1u;
    constexpr uint64_t kClosedPC = 0x5100b000ULL;
    constexpr uint64_t kOpenPC = 0x5100c000ULL;
    // Open block: mov rax, rdi; mfence; test rax, rax; je +2; nop; nop; ret (in-region je -> MultiblockClosed=false)
    static constexpr uint8_t kOpenRdtsc[] = {
        0x48u, 0x89u, 0xf8u, 0x0fu, 0xaeu, 0xf0u,
        0x48u, 0x85u, 0xc0u, 0x74u, 0x02u, 0x90u, 0x90u, 0xc3u};

    Compiler.SetColdFrontendReuseSession(nullptr);
    Compiler.SetPreRACir3Mode({false, false, false, false});
    const auto ClosedMbBase = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kClosedPC, kClosedPC, 16u,
        false, 4, /*EnableTailChaining=*/true, {},
        Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
        /*EnableMultiblock=*/true);
    CHECK(ClosedMbBase.Success && ClosedMbBase.Telemetry.PostRA);

    // Positive: closed single-block decline -> multiblock+tail_chaining reuse (0 decode, 0 RA).
    Compiler.SetColdFrontendReuseSession(&Session, kSess, kEpoch, kAuth);
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto ProdClosed = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kClosedPC, kClosedPC, 16u);
    CHECK(ProdClosed.Success && !ProdClosed.ShortCircuitedBeforeRA && ProdClosed.Telemetry.PreRAHookInvoked);
    CHECK(Session.SessionStats().ProducerStores == 1u);

    Compiler.SetPreRACir3Mode({false, false, false, false});
    const auto ReusedMb = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kClosedPC, kClosedPC, 16u,
        false, 4, /*EnableTailChaining=*/true, {},
        Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
        /*EnableMultiblock=*/true);
    CHECK(ReusedMb.Success);
    CHECK(ReusedMb.Telemetry.ReusedFrontendIR);
    CHECK(ReusedMb.Telemetry.FrontendDecodeCount == 0u);
    CHECK(ReusedMb.Telemetry.RARunCount == 0u);
    CHECK(ReusedMb.WasmModuleBytes == ClosedMbBase.WasmModuleBytes);
    CHECK(Session.SessionStats().ConsumerHits == 1u);

    // Negative: open single-block decline (in-region je) -> MUST reject multiblock reuse.
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto ProdOpen = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kOpenRdtsc, sizeof(kOpenRdtsc), kOpenPC, kOpenPC, 16u);
    CHECK(ProdOpen.Success && !ProdOpen.ShortCircuitedBeforeRA && ProdOpen.Telemetry.PreRAHookInvoked);

    const uint64_t RejBefore = Session.SessionStats().ConsumerRejects;
    Compiler.SetPreRACir3Mode({false, false, false, false});
    const auto OpenMb = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kOpenRdtsc, sizeof(kOpenRdtsc), kOpenPC, kOpenPC, 16u,
        false, 4, /*EnableTailChaining=*/true, {},
        Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
        /*EnableMultiblock=*/true);
    CHECK(OpenMb.Success && !OpenMb.Telemetry.ReusedFrontendIR);
    CHECK(OpenMb.Telemetry.FrontendDecodeCount == 1u);
    CHECK(Session.SessionStats().ConsumerRejects > RejBefore);

    // Part 5: Narrow cold 32 -> linked 64 budget equivalence proof + negative 32-insn cutoff.
    std::fprintf(stderr, "[STEP] part5 budget-32-to-64\n"); std::fflush(stderr);
    constexpr uint64_t kBudgetPC = 0x5100d000ULL;
    constexpr uint64_t kCutoffPC = 0x5100e000ULL;
    // Negative 32-insn cutoff: mfence + 33x NOP + RET at count=32 -> count=64 MUST reject.
    // Starting with mfence guarantees Pre-RA declines so the block enters the reuse cache
    // with DecodedInstructions == 32 (cutoff), not short-circuited before RA.
    uint8_t kCutoff[37];
    kCutoff[0] = 0x0fu; kCutoff[1] = 0xaeu; kCutoff[2] = 0xf0u; // mfence
    std::memset(kCutoff + 3, 0x90, 33);
    kCutoff[36] = 0xc3;

    Compiler.SetColdFrontendReuseSession(nullptr);
    Compiler.SetPreRACir3Mode({false, false, false, false});
    const auto Budget64Base = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kBudgetPC, kBudgetPC, 64u,
        false, 4, /*EnableTailChaining=*/true, {},
        Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
        /*EnableMultiblock=*/true);
    CHECK(Budget64Base.Success && Budget64Base.Telemetry.PostRA);

    Compiler.SetColdFrontendReuseSession(&Session, kSess, kEpoch, kAuth);
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Prod32 = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kBudgetPC, kBudgetPC, 32u);
    CHECK(Prod32.Success && !Prod32.ShortCircuitedBeforeRA && Prod32.Telemetry.PreRAHookInvoked);

    const uint64_t HitsBefore32 = Session.SessionStats().ConsumerHits;
    Compiler.SetPreRACir3Mode({false, false, false, false});
    const auto Reused64 = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kRdtsc, sizeof(kRdtsc), kBudgetPC, kBudgetPC, 64u,
        false, 4, /*EnableTailChaining=*/true, {},
        Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
        /*EnableMultiblock=*/true);
    CHECK(Reused64.Success && Reused64.Telemetry.ReusedFrontendIR);
    CHECK(Reused64.Telemetry.FrontendDecodeCount == 0u && Reused64.Telemetry.RARunCount == 0u);
    CHECK(Reused64.WasmModuleBytes == Budget64Base.WasmModuleBytes);
    CHECK(Session.SessionStats().ConsumerHits == HitsBefore32 + 1u);

    // Negative 32-insn cutoff: 34x NOP + RET at count=32 -> count=64 MUST reject.
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto ProdCut = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kCutoff, sizeof(kCutoff), kCutoffPC, kCutoffPC, 32u);
    CHECK(ProdCut.Success && !ProdCut.ShortCircuitedBeforeRA);
    const uint64_t RejBeforeCut = Session.SessionStats().ConsumerRejects;
    Compiler.SetPreRACir3Mode({false, false, false, false});
    const auto AfterCut = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kCutoff, sizeof(kCutoff), kCutoffPC, kCutoffPC, 64u,
        false, 4, /*EnableTailChaining=*/true, {},
        Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
        /*EnableMultiblock=*/true);
    CHECK(AfterCut.Success && !AfterCut.Telemetry.ReusedFrontendIR);
    CHECK(AfterCut.Telemetry.FrontendDecodeCount == 1u);
    CHECK(AfterCut.DecodedInstructions == 35u);
    CHECK(Session.SessionStats().ConsumerRejects > RejBeforeCut);

    Compiler.SetColdFrontendReuseSession(nullptr);
  }

  std::puts("PASS [Z2_W487_PRERA_CIR3_E2E] hits=6 declines=4 reuse=1 common_frontend=1 budget_32_to_64=1");
  return 0;
}
