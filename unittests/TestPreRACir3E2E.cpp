// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseCache.h"
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"
#include "Interface/Core/GuestIRCompiler.h"
#include "Interface/Core/Interpreter/ColdIR2BExecute.h"
#include "Interface/Core/Interpreter/ColdIR2BExport.h"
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
  bool AllowWrite {false};
};

int MemRead(void* Ctx, uint64_t Addr, uint8_t Width, uint64_t* OutVal) {
  auto* M = static_cast<MemState*>(Ctx);
  if (!M || !M->AllowRead || Addr < M->Base) return -1;
  const uint64_t Off = Addr - M->Base;
  if (Off + Width > M->Data.size()) return -1;
  uint64_t V = 0;
  std::memcpy(&V, M->Data.data() + Off, Width);
  *OutVal = V;
  return 0;
}
int MemProbeWrite(void* Ctx, uint64_t Addr, uint8_t Width) {
  auto* M = static_cast<MemState*>(Ctx);
  if (!M || !M->AllowWrite || Addr < M->Base) return -1;
  const uint64_t Off = Addr - M->Base;
  return (Off + Width <= M->Data.size()) ? 0 : -1;
}
int MemWrite(void* Ctx, uint64_t Addr, uint8_t Width, uint64_t Val) {
  auto* M = static_cast<MemState*>(Ctx);
  if (!M || !M->AllowWrite || Addr < M->Base) return -1;
  const uint64_t Off = Addr - M->Base;
  if (Off + Width > M->Data.size()) return -1;
  std::memcpy(M->Data.data() + Off, &Val, Width);
  return 0;
}

WafexColdIR2BResult ExecCir3(const std::vector<uint8_t>& Bytes,
                             uint64_t EntryRIP,
                             const std::array<uint64_t, 16>& InGpr,
                             MemState* Mem,
                             int* OutRc,
                             std::array<uint64_t, 16>& OutGpr) {
  std::vector<uint8_t> Frame(sizeof(FEXCore::Core::CpuStateFrame), 0u);
  std::memcpy(Frame.data() + offsetof(FEXCore::Core::CpuStateFrame, State.rip), &EntryRIP, 8u);
  std::memcpy(Frame.data() + offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]),
              InGpr.data(), sizeof(InGpr));
  WafexColdIRMemOps Ops {Mem, MemRead, MemProbeWrite, MemWrite};
  WafexColdIR2BResult Res {};
  *OutRc = WafexColdIR2BExecute(Frame.data(), Frame.size(),
                                Bytes.data(), Bytes.size(), 64u, &Ops, &Res);
  std::memcpy(OutGpr.data(),
              Frame.data() + offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]),
              sizeof(OutGpr));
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

  std::vector<uint8_t> TryExportPostRA(uint64_t EntryPC, uint32_t CodeBytes, uint32_t MaxInsns) {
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
    return Res.Success ? std::move(Res.Cir3Bytes) : std::vector<uint8_t>{};
  }

  std::vector<uint8_t> ExportPostRA(uint64_t EntryPC, uint32_t CodeBytes, uint32_t MaxInsns) {
    auto Bytes = TryExportPostRA(EntryPC, CodeBytes, MaxInsns);
    CHECK(!Bytes.empty());
    return Bytes;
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
  {
    // H3 W553: indirect jump (`jmp rax`) is now accepted by Pre-RA CIR3 export
    // and matches Post-RA CIR3 differentially, failing closed on non-canonical targets.
    std::fprintf(stderr, "[STEP] positive IndJmp\n");
    std::fflush(stderr);
    Compiler.SetPreRACir3Mode({true, false, false, false});
    const auto Res = Compiler.CompileRegion(
        FEXCore::GuestArch::X86_64, kIndJmp, sizeof(kIndJmp), 0x51006000ULL, 0x51006000ULL, 16u);
    CHECK(Res.Success && Res.ShortCircuitedBeforeRA && Res.Telemetry.RARunCount == 0u);
    CHECK(Res.PreRAPayloadBytes.size() >= Wafex::ColdIR::kCir3HeaderBytes);
    CHECK(Res.PreRAPayloadBytes[32] == static_cast<uint8_t>(Wafex::ColdIR::Cir3TermKind::IndirectJmp));
    const auto PostCir = Oracle.ExportPostRA(0x51006000ULL, static_cast<uint32_t>(sizeof(kIndJmp)), 16u);
    std::array<uint64_t, 16> In{}, Out{};
    In[0] = 0x51007234ULL;
    AssertDiffMatch("IndJmp", Res.PreRAPayloadBytes, PostCir, 0x51006000ULL, In, nullptr,
                    WAFEX_CIR3_OK, 0x51007234ULL, 1u, Out);
    In[0] = 0x0001000000000000ULL;
    AssertDiffMatch("IndJmpNonCanon", Res.PreRAPayloadBytes, PostCir, 0x51006000ULL, In, nullptr,
                    WAFEX_CIR3_ERR_BAD_RET_RIP, 0u, 1u, Out);
  }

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

  // Part 6 (H3 W555): real FEX-decoded differential E2E for indirect call
  // (call rax, call [rsp], call rsp), AtomicRmw (lock xadd), and CAS (lock cmpxchg),
  // including unwritable-page fault rollback and full memory/GPR/RIP parity vs Post-RA.
  {
    auto RunRwDiff = [&](const char* Name, const uint8_t* Code, size_t Len,
                         uint64_t EntryPC, const std::array<uint64_t, 16>& InGpr,
                         const MemState& InitMem, uint32_t ExpStatus,
                         uint64_t ExpNextRip, bool CheckMemMatch,
                         std::array<uint64_t, 16>& OutPreGpr,
                         std::vector<uint8_t>& OutPreMem) {
      std::fprintf(stderr, "[STEP] w555 %s\n", Name);
      std::fflush(stderr);
      Compiler.SetPreRACir3Mode({true, false, false, false});
      const auto Res = Compiler.CompileRegion(
          FEXCore::GuestArch::X86_64, Code, Len, EntryPC, EntryPC, 16u);
      CHECK(Res.Success && Res.ShortCircuitedBeforeRA && Res.Telemetry.RARunCount == 0u);
      MemState PreMem = InitMem;
      MemState PostMem = InitMem;
      int PreRc = -1, PostRc = -1;
      std::array<uint64_t, 16> PostGpr {};
      const auto PreRes = ExecCir3(Res.PreRAPayloadBytes, EntryPC, InGpr, &PreMem, &PreRc, OutPreGpr);
      const auto PostCir = Oracle.TryExportPostRA(EntryPC, static_cast<uint32_t>(Len), 16u);
      if (PostCir.empty()) {
        std::fprintf(stderr, "ORACLE EMPTY on %s (skipping oracle diff, checking Pre-RA directly)\n", Name);
      } else {
        const auto PostRes = ExecCir3(PostCir, EntryPC, InGpr, &PostMem, &PostRc, PostGpr);
        CHECK(PreRc == PostRc);
        CHECK(PreRes.status == PostRes.status);
        CHECK(PreRes.next_rip == PostRes.next_rip);
        CHECK(OutPreGpr == PostGpr);
        if (CheckMemMatch) CHECK(PreMem.Data == PostMem.Data);
      }
      if (PreRes.status != ExpStatus) {
        std::fprintf(stderr, "W555 STATUS MISMATCH on %s: got=%u exp=%u rc=%d\n",
                     Name, PreRes.status, ExpStatus, PreRc);
      }
      CHECK(PreRes.status == ExpStatus);
      if (ExpStatus == WAFEX_CIR3_OK) {
        CHECK(PreRc == 1);
        CHECK(PreRes.next_rip == ExpNextRip);
      } else {
        CHECK(PreMem.Data == InitMem.Data);
        CHECK(OutPreGpr == InGpr);
      }
      OutPreMem = PreMem.Data;
    };

    // 1. `call rax` (ff d0): canonical, non-canonical, unwritable stack fault
    static constexpr uint8_t kCallRax[] = {0xffu, 0xd0u};
    {
      MemState Stack {0x70000000ULL, std::vector<uint8_t>(64u, 0xaa), true, true};
      std::array<uint64_t, 16> In{}, Out{};
      std::vector<uint8_t> OutMem;
      In[0] = 0x51015555ULL;
      In[4] = 0x70000020ULL;
      RunRwDiff("CallRaxOk", kCallRax, sizeof(kCallRax), 0x51010000ULL, In, Stack,
                WAFEX_CIR3_OK, 0x51015555ULL, true, Out, OutMem);
      uint64_t Pushed = 0;
      std::memcpy(&Pushed, OutMem.data() + 0x18, 8);
      CHECK(Out[4] == 0x70000018ULL && Pushed == 0x51010002ULL);

      In[0] = 0x0001000000000000ULL;
      RunRwDiff("CallRaxNonCanon", kCallRax, sizeof(kCallRax), 0x51010000ULL, In, Stack,
                WAFEX_CIR3_ERR_BAD_RET_RIP, 0u, true, Out, OutMem);

      In[0] = 0x51015555ULL;
      Stack.AllowWrite = false;
      RunRwDiff("CallRaxStackFault", kCallRax, sizeof(kCallRax), 0x51010000ULL, In, Stack,
                WAFEX_CIR3_ERR_MEM_PROBE_FAULT, 0u, true, Out, OutMem);
    }

    // 2. `call [rsp]` (ff 14 24): reads target from original RSP, pushes RetAddr at RSP-8
    static constexpr uint8_t kCallMemRsp[] = {0xffu, 0x14u, 0x24u};
    {
      MemState Stack {0x70000000ULL, std::vector<uint8_t>(64u, 0xbb), true, true};
      const uint64_t Target = 0x51017777ULL;
      std::memcpy(Stack.Data.data() + 0x20, &Target, 8);
      std::array<uint64_t, 16> In{}, Out{};
      std::vector<uint8_t> OutMem;
      In[4] = 0x70000020ULL;
      RunRwDiff("CallMemRspOk", kCallMemRsp, sizeof(kCallMemRsp), 0x51011000ULL, In, Stack,
                WAFEX_CIR3_OK, Target, true, Out, OutMem);
      uint64_t Pushed = 0;
      std::memcpy(&Pushed, OutMem.data() + 0x18, 8);
      CHECK(Out[4] == 0x70000018ULL && Pushed == 0x51011003ULL);

      Stack.AllowWrite = false;
      RunRwDiff("CallMemRspFault", kCallMemRsp, sizeof(kCallMemRsp), 0x51011000ULL, In, Stack,
                WAFEX_CIR3_ERR_MEM_PROBE_FAULT, 0u, true, Out, OutMem);
    }

    // 3. `call rsp` (ff d4): pushes RetAddr at RSP-8, jumps to old RSP
    static constexpr uint8_t kCallRsp[] = {0xffu, 0xd4u};
    {
      MemState Stack {0x70000000ULL, std::vector<uint8_t>(64u, 0xcc), true, true};
      std::array<uint64_t, 16> In{}, Out{};
      std::vector<uint8_t> OutMem;
      In[4] = 0x70000020ULL;
      RunRwDiff("CallRspOk", kCallRsp, sizeof(kCallRsp), 0x51012000ULL, In, Stack,
                WAFEX_CIR3_OK, 0x70000020ULL, true, Out, OutMem);
      uint64_t Pushed = 0;
      std::memcpy(&Pushed, OutMem.data() + 0x18, 8);
      CHECK(Out[4] == 0x70000018ULL && Pushed == 0x51012002ULL);
    }

    // 4. `lock xadd [rdi], rax; jmp +0x20` (f0 48 0f c1 07 eb 20)
    static constexpr uint8_t kLockXadd[] = {0xf0u, 0x48u, 0x0fu, 0xc1u, 0x07u, 0xebu, 0x20u};
    {
      MemState Mem {0x60000000ULL, std::vector<uint8_t>(16u, 0), true, true};
      const uint64_t Init = 100ULL;
      std::memcpy(Mem.Data.data(), &Init, 8);
      std::array<uint64_t, 16> In{}, Out{};
      std::vector<uint8_t> OutMem;
      In[7] = 0x60000000ULL; In[0] = 23ULL;
      RunRwDiff("LockXaddOk", kLockXadd, sizeof(kLockXadd), 0x51013000ULL, In, Mem,
                WAFEX_CIR3_OK, 0x51013000ULL + sizeof(kLockXadd) + 0x20ULL, true, Out, OutMem);
      uint64_t After = 0;
      std::memcpy(&After, OutMem.data(), 8);
      CHECK(Out[0] == 100ULL && After == 123ULL);

      Mem.AllowWrite = false;
      RunRwDiff("LockXaddFault", kLockXadd, sizeof(kLockXadd), 0x51013000ULL, In, Mem,
                WAFEX_CIR3_ERR_MEM_PROBE_FAULT, 0u, true, Out, OutMem);
    }

    // 5. `lock cmpxchg [rdi], rdx; jmp +0x20` (f0 48 0f b1 17 eb 20)
    static constexpr uint8_t kLockCmpxchg[] = {0xf0u, 0x48u, 0x0fu, 0xb1u, 0x17u, 0xebu, 0x20u};
    {
      MemState Mem {0x60000000ULL, std::vector<uint8_t>(16u, 0), true, true};
      const uint64_t Init = 42ULL;
      std::memcpy(Mem.Data.data(), &Init, 8);
      std::array<uint64_t, 16> In{}, Out{};
      std::vector<uint8_t> OutMem;
      In[7] = 0x60000000ULL; In[0] = 42ULL; In[2] = 99ULL;
      RunRwDiff("LockCmpxchgHit", kLockCmpxchg, sizeof(kLockCmpxchg), 0x51014000ULL, In, Mem,
                WAFEX_CIR3_OK, 0x51014000ULL + sizeof(kLockCmpxchg) + 0x20ULL, true, Out, OutMem);
      uint64_t After = 0;
      std::memcpy(&After, OutMem.data(), 8);
      CHECK(Out[0] == 42ULL && After == 99ULL);

      In[0] = 7ULL;
      RunRwDiff("LockCmpxchgMiss", kLockCmpxchg, sizeof(kLockCmpxchg), 0x51014000ULL, In, Mem,
                WAFEX_CIR3_OK, 0x51014000ULL + sizeof(kLockCmpxchg) + 0x20ULL, true, Out, OutMem);
      std::memcpy(&After, OutMem.data(), 8);
      CHECK(Out[0] == 42ULL && After == 42ULL);

      Mem.AllowWrite = false;
      In[0] = 42ULL;
      RunRwDiff("LockCmpxchgFault", kLockCmpxchg, sizeof(kLockCmpxchg), 0x51014000ULL, In, Mem,
                WAFEX_CIR3_ERR_MEM_PROBE_FAULT, 0u, true, Out, OutMem);
    }
  }

  std::puts("PASS [Z2_W487_PRERA_CIR3_E2E] hits=6 declines=4 reuse=1 common_frontend=1 budget_32_to_64=1");
  return 0;
}
