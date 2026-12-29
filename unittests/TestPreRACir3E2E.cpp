// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseCache.h"
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"
#include "Interface/Core/GuestIRCompiler.h"
#include "Interface/Core/JIT/CompilePhaseProfile.h"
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
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <execinfo.h>
#include <fcntl.h>
#include <optional>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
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
int MemProbeWrite(void*, uint64_t, uint8_t) { return -1; }
int MemWrite(void*, uint64_t, uint8_t, uint64_t) { return -1; }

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
  // H3 W500 unlocked addsd/subsd and H3 W506 unlocked sqrtsd; use rsqrtss/rcpss
  // (OP_VFRSQRTSCALARINSERT / OP_VFRECIPSCALARINSERT) which need no host imports (zero SIGILL)
  // and decline cleanly in Pre-RA (even after H3 W507 minsd/maxsd).
  static constexpr uint8_t kRdtsc[]       = {
      0x48u, 0x89u, 0xf8u, 0xf3u, 0x0fu, 0x52u, 0xc0u, 0xc3u};
  static constexpr uint8_t kAesDec[]      = {
      0xf3u, 0x0fu, 0x53u, 0xc0u, 0xc3u};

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
  (void)RunDecline("kAesDec", kAesDec, sizeof(kAesDec), 0x51006000ULL);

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
    // Open block: mov rax, rdi; rsqrtss xmm0, xmm0; test rax, rax; je +2; nop; nop; ret (in-region je -> MultiblockClosed=false)
    static constexpr uint8_t kOpenRdtsc[] = {
        0x48u, 0x89u, 0xf8u, 0xf3u, 0x0fu, 0x52u, 0xc0u,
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
    // Negative 32-insn cutoff: rsqrtss + 33x NOP + RET at count=32 -> count=64 MUST reject.
    // Starting with rsqrtss (OP_VFRSQRTSCALARINSERT, unbacked by CIR3) guarantees Pre-RA declines so the block
    // enters the reuse cache with DecodedInstructions == 32 (cutoff), not short-circuited before RA.
    uint8_t kCutoff[38];
    kCutoff[0] = 0xf3u; kCutoff[1] = 0x0fu; kCutoff[2] = 0x52u; kCutoff[3] = 0xc0u; // rsqrtss xmm0, xmm0
    std::memset(kCutoff + 4, 0x90, 33);
    kCutoff[37] = 0xc3;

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

  // Z2 W507: 8-phase ordinary linked-JIT first-compile wall-clock profile
  // across 6 realistic multi-block x86-64 functions (count=64, multiblock=true,
  // tailChaining=true, 200 warm iterations each, no reuse cache).
  {
    static const uint8_t kLoopMemSum[] = {
      0x48, 0x31, 0xc0, 0x48, 0x85, 0xc9, 0x74, 0x0c, 0x48, 0x03, 0x06,
      0x48, 0x83, 0xc6, 0x08, 0x48, 0xff, 0xc9, 0x75, 0xf4, 0xc3};
    static const uint8_t kDiamondAluFlags[] = {
      0x48, 0x8b, 0x07, 0x48, 0x8b, 0x57, 0x08, 0x48, 0x39, 0xd0, 0x76, 0x0e,
      0x48, 0x29, 0xd0, 0x48, 0x35, 0x55, 0xaa, 0x00, 0x00, 0x48, 0x89, 0x06,
      0xeb, 0x0b, 0x48, 0x01, 0xd0, 0x48, 0xc1, 0xe0, 0x03, 0x48, 0x89, 0x46,
      0x08, 0x48, 0x0f, 0x44, 0xc2, 0xc3};
    static const uint8_t kNested2Stream[] = {
      0x48, 0x31, 0xc0, 0x48, 0x89, 0xd1, 0x48, 0x85, 0xc9, 0x74, 0x16, 0x8b,
      0x1e, 0x44, 0x8b, 0x07, 0x44, 0x39, 0xc3, 0x7e, 0x03, 0x48, 0x01, 0xd8,
      0x48, 0x83, 0xc6, 0x04, 0x48, 0xff, 0xc9, 0x75, 0xea, 0x48, 0x83, 0xc7,
      0x04, 0x49, 0xff, 0xc9, 0x75, 0xd9, 0x48, 0x89, 0x07, 0xc3};
    static const uint8_t kSse2Accum[] = {
      0x66, 0x0f, 0xef, 0xc0, 0x48, 0x85, 0xc9, 0x74, 0x26, 0xf3, 0x0f, 0x6f,
      0x0e, 0x66, 0x0f, 0xfe, 0xc1, 0xf3, 0x0f, 0x6f, 0x16, 0x66, 0x0f, 0x73,
      0xf2, 0x03, 0x66, 0x0f, 0xef, 0xc2, 0xf3, 0x0f, 0x7f, 0x07, 0x48, 0x83,
      0xc6, 0x10, 0x48, 0x83, 0xc7, 0x10, 0x48, 0xff, 0xc9, 0x75, 0xda, 0xc3};
    static const uint8_t kCallFrame[] = {
      0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xec, 0x20, 0x48, 0x89, 0x7d, 0xf8,
      0x48, 0x89, 0x75, 0xf0, 0x48, 0x8b, 0x07, 0x48, 0x8b, 0x0e, 0x48, 0x01,
      0xc8, 0x48, 0x85, 0xc0, 0x74, 0x0d, 0x48, 0x89, 0x45, 0xe8, 0x48, 0x8b,
      0x4d, 0xf8, 0x48, 0x89, 0x01, 0xeb, 0x0c, 0x48, 0xc7, 0x45, 0xe8, 0x01,
      0x00, 0x00, 0x00, 0x48, 0x8b, 0x45, 0xe8, 0xc9, 0xc3};
    static const uint8_t kMultiBranchSwitch[] = {
      0x8b, 0x07, 0x83, 0xf8, 0x00, 0x74, 0x0f, 0x83, 0xf8, 0x01, 0x74, 0x13,
      0x83, 0xf8, 0x02, 0x74, 0x1a, 0x83, 0xc8, 0xff, 0xeb, 0x1f, 0x8b, 0x47,
      0x04, 0x01, 0xc0, 0x89, 0x06, 0xeb, 0x16, 0x8b, 0x47, 0x08, 0xc1, 0xe0,
      0x02, 0x29, 0xd0, 0x89, 0x06, 0xeb, 0x0a, 0x8b, 0x47, 0x0c, 0x33, 0x47,
      0x10, 0xd1, 0xe8, 0x89, 0x06, 0x48, 0x98, 0xc3};
    struct ProfCase { const char* Name; const uint8_t* Code; size_t Size; uint64_t BasePC; };
    const ProfCase kCases[] = {
      {"loop_mem_sum", kLoopMemSum, sizeof(kLoopMemSum), 0x6200000ULL},
      {"diamond_alu_flags", kDiamondAluFlags, sizeof(kDiamondAluFlags), 0x6210000ULL},
      {"nested_2stream", kNested2Stream, sizeof(kNested2Stream), 0x6220000ULL},
      {"sse2_accum", kSse2Accum, sizeof(kSse2Accum), 0x6230000ULL},
      {"call_frame", kCallFrame, sizeof(kCallFrame), 0x6240000ULL},
      {"multi_branch_switch", kMultiBranchSwitch, sizeof(kMultiBranchSwitch), 0x6250000ULL},
    };
    Compiler.SetColdFrontendReuseSession(nullptr);
    Compiler.SetColdFrontendReuseCache(nullptr);
    Compiler.SetPreRACir3Mode({false, false, false, false});
    constexpr int kIters = 100;
    FEXCore::CPU::CompilePhaseProfile Total {};
    for (const auto& C : kCases) {
      FEXCore::CPU::CompilePhaseProfile CaseP {};
      // 1 warmup compile
      {
        const auto W = Compiler.CompileRegion(
            FEXCore::GuestArch::X86_64, C.Code, C.Size, C.BasePC, C.BasePC, 64u,
            false, 4, /*EnableTailChaining=*/true, {},
            Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
            /*EnableMultiblock=*/true);
        CHECK(W.Success && W.DecodedInstructions > 0u);
      }
      FEXCore::CPU::SetCompilePhaseProfile(&CaseP);
      const uint64_t W0 = FEXCore::CPU::PhaseProfileNowNs();
      uint32_t LastInsns = 0;
      size_t LastBytes = 0;
      for (int I = 0; I < kIters; ++I) {
        const auto R = Compiler.CompileRegion(
            FEXCore::GuestArch::X86_64, C.Code, C.Size, C.BasePC, C.BasePC, 64u,
            false, 4, /*EnableTailChaining=*/true, {},
            Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
            /*EnableMultiblock=*/true);
        CHECK(R.Success);
        LastInsns = R.DecodedInstructions;
        LastBytes = R.WasmModuleBytes.size();
      }
      CaseP.TotalNs = FEXCore::CPU::PhaseProfileNowNs() - W0;
      FEXCore::CPU::SetCompilePhaseProfile(nullptr);
      const uint64_t IrTotal = CaseP.IrEmitLoopNs;
      const uint64_t IrPre = CaseP.IrSetupAndScanNs + CaseP.IrBlockPrePassNs;
      const uint64_t IrEmitOnly = IrTotal > IrPre ? (IrTotal - IrPre) : 0;
      const uint64_t WasmPasses = CaseP.PassX87Ns + CaseP.PassVecNs + CaseP.PassMemEffNs +
                                  CaseP.PassSMCNs + CaseP.PassLocalCtxNs + CaseP.PassDeadFlagALUNs +
                                  CaseP.PassAlgNs + CaseP.PassFlagSelNs + CaseP.PassCtxAccNs;
      const double TotMs = double(CaseP.TotalNs) / 1e6;
      std::printf(
          "PHASE_PROFILE case=%s insns=%u wasm_b=%zu calls=%llu total_ms=%.2f "
          "setup=%.2f(%.1f%%) pre_ra=%.2f(%.1f%%) wasm_passes=%.2f(%.1f%%) ra_post=%.2f(%.1f%%) "
          "post_chk=%.2f(%.1f%%) ir_setup=%.2f(%.1f%%) ir_blkpre=%.2f(%.1f%%) ir_emit=%.2f(%.1f%%) "
          "finalize=%.2f(%.1f%%)\n",
          C.Name, LastInsns, LastBytes, (unsigned long long)CaseP.Calls, TotMs,
          CaseP.SetupNs / 1e6, 100.0 * CaseP.SetupNs / CaseP.TotalNs,
          CaseP.BeforePreRAHookNs / 1e6, 100.0 * CaseP.BeforePreRAHookNs / CaseP.TotalNs,
          WasmPasses / 1e6, 100.0 * WasmPasses / CaseP.TotalNs,
          CaseP.AfterPreRAHookNs / 1e6, 100.0 * CaseP.AfterPreRAHookNs / CaseP.TotalNs,
          CaseP.PostIRChecksNs / 1e6, 100.0 * CaseP.PostIRChecksNs / CaseP.TotalNs,
          CaseP.IrSetupAndScanNs / 1e6, 100.0 * CaseP.IrSetupAndScanNs / CaseP.TotalNs,
          CaseP.IrBlockPrePassNs / 1e6, 100.0 * CaseP.IrBlockPrePassNs / CaseP.TotalNs,
          IrEmitOnly / 1e6, 100.0 * IrEmitOnly / CaseP.TotalNs,
          CaseP.FinalizeNs / 1e6, 100.0 * CaseP.FinalizeNs / CaseP.TotalNs);
      Total.Calls += CaseP.Calls;
      Total.TotalNs += CaseP.TotalNs;
      Total.SetupNs += CaseP.SetupNs;
      Total.BeforePreRAHookNs += CaseP.BeforePreRAHookNs;
      Total.AfterPreRAHookNs += CaseP.AfterPreRAHookNs;
      Total.PostIRChecksNs += CaseP.PostIRChecksNs;
      Total.IrSetupAndScanNs += CaseP.IrSetupAndScanNs;
      Total.IrBlockPrePassNs += CaseP.IrBlockPrePassNs;
      Total.IrEmitLoopNs += IrEmitOnly;
      Total.FinalizeNs += CaseP.FinalizeNs;
      Total.PassX87Ns += CaseP.PassX87Ns;
      Total.PassVecNs += CaseP.PassVecNs;
      Total.PassMemEffNs += CaseP.PassMemEffNs;
      Total.PassSMCNs += CaseP.PassSMCNs;
      Total.PassLocalCtxNs += CaseP.PassLocalCtxNs;
      Total.PassDeadFlagALUNs += CaseP.PassDeadFlagALUNs;
      Total.PassAlgNs += CaseP.PassAlgNs;
      Total.PassFlagSelNs += CaseP.PassFlagSelNs;
      Total.PassCtxAccNs += CaseP.PassCtxAccNs;
      Total.IrBlocksReorderNs += CaseP.IrBlocksReorderNs;
      Total.IrAllOpsScanNs += CaseP.IrAllOpsScanNs;
      Total.IrCfgSccLocalsNs += CaseP.IrCfgSccLocalsNs;
      Total.IrMruPlansNs += CaseP.IrMruPlansNs;
      Total.IrFnCtorPrologueNs += CaseP.IrFnCtorPrologueNs;
      Total.IrFnCtorOnlyNs += CaseP.IrFnCtorOnlyNs;
      Total.IrDefUseNs += CaseP.IrDefUseNs;
      Total.IrBudgetEmitNs += CaseP.IrBudgetEmitNs;
      Total.IrRestoreRestNs += CaseP.IrRestoreRestNs;
      Total.IrFlagsLiveNs += CaseP.IrFlagsLiveNs;
      Total.IrDefCondTablesNs += CaseP.IrDefCondTablesNs;
      Total.IrTempGprLiveNs += CaseP.IrTempGprLiveNs;
      Total.IrDeadFlagRmwNs += CaseP.IrDeadFlagRmwNs;
      Total.IrLiveAfterExtNs += CaseP.IrLiveAfterExtNs;
      Total.IrEmitOpLoopNs += CaseP.IrEmitOpLoopNs;
      Total.IrEmitEpilogueNs += CaseP.IrEmitEpilogueNs;
      Total.IrEmitHelpersNs += CaseP.IrEmitHelpersNs;
      Total.IrEmitFinishNs += CaseP.IrEmitFinishNs;
    }
    const double T = double(Total.TotalNs);
    const uint64_t TWp = Total.PassX87Ns + Total.PassVecNs + Total.PassMemEffNs +
                         Total.PassSMCNs + Total.PassLocalCtxNs + Total.PassDeadFlagALUNs +
                         Total.PassAlgNs + Total.PassFlagSelNs + Total.PassCtxAccNs;
    std::printf(
        "PHASE_PROFILE_TOTAL calls=%llu total_ms=%.2f avg_ms=%.3f "
        "setup=%.2f(%.1f%%) pre_ra=%.2f(%.1f%%) ra_post=%.2f(%.1f%%) post_chk=%.2f(%.1f%%) "
        "ir_setup=%.2f(%.1f%%) ir_blkpre=%.2f(%.1f%%) ir_emit=%.2f(%.1f%%) finalize=%.2f(%.1f%%)\n",
        (unsigned long long)Total.Calls, T / 1e6, (T / 1e6) / Total.Calls,
        Total.SetupNs / 1e6, 100.0 * Total.SetupNs / T,
        Total.BeforePreRAHookNs / 1e6, 100.0 * Total.BeforePreRAHookNs / T,
        Total.AfterPreRAHookNs / 1e6, 100.0 * Total.AfterPreRAHookNs / T,
        Total.PostIRChecksNs / 1e6, 100.0 * Total.PostIRChecksNs / T,
        Total.IrSetupAndScanNs / 1e6, 100.0 * Total.IrSetupAndScanNs / T,
        Total.IrBlockPrePassNs / 1e6, 100.0 * Total.IrBlockPrePassNs / T,
        Total.IrEmitLoopNs / 1e6, 100.0 * Total.IrEmitLoopNs / T,
        Total.FinalizeNs / 1e6, 100.0 * Total.FinalizeNs / T);
    std::printf(
        "PHASE_PROFILE_WASM_PASSES total=%.2f(%.1f%%) x87=%.2f vec=%.2f memeff=%.2f smc=%.2f "
        "localctx=%.2f deadflagalu=%.2f alg=%.2f flagsel=%.2f ctxacc=%.2f\n",
        TWp / 1e6, 100.0 * TWp / T,
        Total.PassX87Ns / 1e6, Total.PassVecNs / 1e6, Total.PassMemEffNs / 1e6,
        Total.PassSMCNs / 1e6, Total.PassLocalCtxNs / 1e6, Total.PassDeadFlagALUNs / 1e6,
        Total.PassAlgNs / 1e6, Total.PassFlagSelNs / 1e6, Total.PassCtxAccNs / 1e6);
    std::printf(
        "PHASE_PROFILE_IR_PRE blocks_reorder=%.2f allops_scan=%.2f cfg_scc_locals=%.2f "
        "mru_plans=%.2f(fn_pro=%.2f[ctor=%.2f defuse=%.2f budget=%.2f rest=%.2f] flagslive=%.2f defcond=%.2f tempgpr=%.2f) "
        "deadflag_rmw=%.2f liveafter_ext=%.2f\n",
        Total.IrBlocksReorderNs / 1e6, Total.IrAllOpsScanNs / 1e6, Total.IrCfgSccLocalsNs / 1e6,
        Total.IrMruPlansNs / 1e6, Total.IrFnCtorPrologueNs / 1e6,
        Total.IrFnCtorOnlyNs / 1e6, Total.IrDefUseNs / 1e6, Total.IrBudgetEmitNs / 1e6, Total.IrRestoreRestNs / 1e6,
        Total.IrFlagsLiveNs / 1e6, Total.IrDefCondTablesNs / 1e6, Total.IrTempGprLiveNs / 1e6,
        Total.IrDeadFlagRmwNs / 1e6, Total.IrLiveAfterExtNs / 1e6);
    const uint64_t EmitPartsSum = Total.IrEmitOpLoopNs + Total.IrEmitEpilogueNs +
                                  Total.IrEmitHelpersNs + Total.IrEmitFinishNs;
    const uint64_t EmitBlkHdr = Total.IrEmitLoopNs > EmitPartsSum ? (Total.IrEmitLoopNs - EmitPartsSum) : 0;
    std::printf(
        "PHASE_PROFILE_IR_EMIT blk_hdr=%.2f op_loop=%.2f epilogue=%.2f helpers=%.2f finish=%.2f\n",
        EmitBlkHdr / 1e6, Total.IrEmitOpLoopNs / 1e6, Total.IrEmitEpilogueNs / 1e6,
        Total.IrEmitHelpersNs / 1e6, Total.IrEmitFinishNs / 1e6);
    std::fflush(stdout);

    // Z2 W508: True multi-block (Blocks.size() >= 3) host profile coverage.
    // Run in an isolated child process so GuestIRCompiler::~Impl()'s global
    // FEXCore::Config::Shutdown() cannot disturb the parent's Compiler/Oracle.
    std::fflush(stdout);
    std::fflush(stderr);
    const pid_t MbPid = ::fork();
    if (MbPid == 0) {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
      Wafex::GuestIR::GuestIRCompiler MBCompiler;
      FEXCore::CPU::CompilePhaseProfile MBTotal {};
      for (const auto& C : kCases) {
        const uint64_t MBPC = C.BasePC + 0x100000ULL;
        FEXCore::CPU::CompilePhaseProfile CaseP {};
        const auto W = MBCompiler.CompileRegion(
            FEXCore::GuestArch::X86_64, C.Code, C.Size, MBPC, MBPC, 64u,
            false, 4, /*EnableTailChaining=*/true, {},
            Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
            /*EnableMultiblock=*/true);
        CHECK(W.Success && W.DecodedInstructions > 0u);
        FEXCore::CPU::SetCompilePhaseProfile(&CaseP);
        const uint64_t W0 = FEXCore::CPU::PhaseProfileNowNs();
        uint32_t LastInsns = 0, LastBlocks = 0;
        size_t LastBytes = 0;
        for (int I = 0; I < kIters; ++I) {
          const auto R = MBCompiler.CompileRegion(
              FEXCore::GuestArch::X86_64, C.Code, C.Size, MBPC, MBPC, 64u,
              false, 4, /*EnableTailChaining=*/true, {},
              Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false,
              /*EnableMultiblock=*/true);
          CHECK(R.Success);
          LastInsns = R.DecodedInstructions;
          LastBlocks = R.Telemetry.PostBlockCount;
          LastBytes = R.WasmModuleBytes.size();
        }
        CaseP.TotalNs = FEXCore::CPU::PhaseProfileNowNs() - W0;
        FEXCore::CPU::SetCompilePhaseProfile(nullptr);
        const uint64_t IrPre = CaseP.IrSetupAndScanNs + CaseP.IrBlockPrePassNs;
        const uint64_t IrEmitOnly = CaseP.IrEmitLoopNs > IrPre ? (CaseP.IrEmitLoopNs - IrPre) : 0;
        const uint64_t WP = CaseP.PassX87Ns + CaseP.PassVecNs + CaseP.PassMemEffNs +
                            CaseP.PassSMCNs + CaseP.PassLocalCtxNs + CaseP.PassDeadFlagALUNs +
                            CaseP.PassAlgNs + CaseP.PassFlagSelNs + CaseP.PassCtxAccNs;
        std::printf(
            "PHASE_PROFILE_MB case=%s blocks=%u insns=%u wasm_b=%zu calls=%llu total_ms=%.2f "
            "setup=%.2f pre_ra=%.2f wasm_passes=%.2f ra_post=%.2f post_chk=%.2f "
            "ir_setup=%.2f(fn_pro=%.2f) ir_blkpre=%.2f ir_emit=%.2f finalize=%.2f\n",
            C.Name, LastBlocks, LastInsns, LastBytes, (unsigned long long)CaseP.Calls,
            CaseP.TotalNs / 1e6, CaseP.SetupNs / 1e6, CaseP.BeforePreRAHookNs / 1e6,
            WP / 1e6, CaseP.AfterPreRAHookNs / 1e6, CaseP.PostIRChecksNs / 1e6,
            CaseP.IrSetupAndScanNs / 1e6, CaseP.IrFnCtorPrologueNs / 1e6,
            CaseP.IrBlockPrePassNs / 1e6, IrEmitOnly / 1e6, CaseP.FinalizeNs / 1e6);
        MBTotal.Calls += CaseP.Calls;
        MBTotal.TotalNs += CaseP.TotalNs;
        MBTotal.SetupNs += CaseP.SetupNs;
        MBTotal.BeforePreRAHookNs += CaseP.BeforePreRAHookNs;
        MBTotal.AfterPreRAHookNs += CaseP.AfterPreRAHookNs;
        MBTotal.PostIRChecksNs += CaseP.PostIRChecksNs;
        MBTotal.IrSetupAndScanNs += CaseP.IrSetupAndScanNs;
        MBTotal.IrBlockPrePassNs += CaseP.IrBlockPrePassNs;
        MBTotal.IrEmitLoopNs += IrEmitOnly;
        MBTotal.FinalizeNs += CaseP.FinalizeNs;
        MBTotal.PassX87Ns += CaseP.PassX87Ns;
        MBTotal.PassVecNs += CaseP.PassVecNs;
        MBTotal.PassMemEffNs += CaseP.PassMemEffNs;
        MBTotal.PassSMCNs += CaseP.PassSMCNs;
        MBTotal.PassLocalCtxNs += CaseP.PassLocalCtxNs;
        MBTotal.PassDeadFlagALUNs += CaseP.PassDeadFlagALUNs;
        MBTotal.PassAlgNs += CaseP.PassAlgNs;
        MBTotal.PassFlagSelNs += CaseP.PassFlagSelNs;
        MBTotal.PassCtxAccNs += CaseP.PassCtxAccNs;
        MBTotal.IrBlocksReorderNs += CaseP.IrBlocksReorderNs;
        MBTotal.IrAllOpsScanNs += CaseP.IrAllOpsScanNs;
        MBTotal.IrCfgSccLocalsNs += CaseP.IrCfgSccLocalsNs;
        MBTotal.IrMruPlansNs += CaseP.IrMruPlansNs;
        MBTotal.IrFnCtorPrologueNs += CaseP.IrFnCtorPrologueNs;
        MBTotal.IrFlagsLiveNs += CaseP.IrFlagsLiveNs;
        MBTotal.IrDefCondTablesNs += CaseP.IrDefCondTablesNs;
        MBTotal.IrTempGprLiveNs += CaseP.IrTempGprLiveNs;
        MBTotal.IrDeadFlagRmwNs += CaseP.IrDeadFlagRmwNs;
        MBTotal.IrLiveAfterExtNs += CaseP.IrLiveAfterExtNs;
        MBTotal.IrEmitOpLoopNs += CaseP.IrEmitOpLoopNs;
        MBTotal.IrEmitEpilogueNs += CaseP.IrEmitEpilogueNs;
        MBTotal.IrEmitHelpersNs += CaseP.IrEmitHelpersNs;
        MBTotal.IrEmitFinishNs += CaseP.IrEmitFinishNs;
      }
      const double MT = double(MBTotal.TotalNs);
      const uint64_t MWP = MBTotal.PassX87Ns + MBTotal.PassVecNs + MBTotal.PassMemEffNs +
                           MBTotal.PassSMCNs + MBTotal.PassLocalCtxNs + MBTotal.PassDeadFlagALUNs +
                           MBTotal.PassAlgNs + MBTotal.PassFlagSelNs + MBTotal.PassCtxAccNs;
      std::printf(
          "PHASE_PROFILE_MB_TOTAL calls=%llu total_ms=%.2f avg_ms=%.3f "
          "setup=%.2f(%.1f%%) pre_ra=%.2f(%.1f%%) wasm_passes=%.2f(%.1f%%) ra_post=%.2f(%.1f%%) "
          "post_chk=%.2f(%.1f%%) ir_setup=%.2f(%.1f%%) ir_blkpre=%.2f(%.1f%%) ir_emit=%.2f(%.1f%%) "
          "finalize=%.2f(%.1f%%)\n",
          (unsigned long long)MBTotal.Calls, MT / 1e6, (MT / 1e6) / MBTotal.Calls,
          MBTotal.SetupNs / 1e6, 100.0 * MBTotal.SetupNs / MT,
          MBTotal.BeforePreRAHookNs / 1e6, 100.0 * MBTotal.BeforePreRAHookNs / MT,
          MWP / 1e6, 100.0 * MWP / MT,
          MBTotal.AfterPreRAHookNs / 1e6, 100.0 * MBTotal.AfterPreRAHookNs / MT,
          MBTotal.PostIRChecksNs / 1e6, 100.0 * MBTotal.PostIRChecksNs / MT,
          MBTotal.IrSetupAndScanNs / 1e6, 100.0 * MBTotal.IrSetupAndScanNs / MT,
          MBTotal.IrBlockPrePassNs / 1e6, 100.0 * MBTotal.IrBlockPrePassNs / MT,
          MBTotal.IrEmitLoopNs / 1e6, 100.0 * MBTotal.IrEmitLoopNs / MT,
          MBTotal.FinalizeNs / 1e6, 100.0 * MBTotal.FinalizeNs / MT);
      std::printf(
          "PHASE_PROFILE_MB_IR_PRE blocks_reorder=%.2f allops_scan=%.2f cfg_scc_locals=%.2f "
          "mru_plans=%.2f(fn_pro=%.2f flagslive=%.2f defcond=%.2f tempgpr=%.2f) "
          "deadflag_rmw=%.2f liveafter_ext=%.2f\n",
          MBTotal.IrBlocksReorderNs / 1e6, MBTotal.IrAllOpsScanNs / 1e6, MBTotal.IrCfgSccLocalsNs / 1e6,
          MBTotal.IrMruPlansNs / 1e6, MBTotal.IrFnCtorPrologueNs / 1e6, MBTotal.IrFlagsLiveNs / 1e6,
          MBTotal.IrDefCondTablesNs / 1e6, MBTotal.IrTempGprLiveNs / 1e6,
          MBTotal.IrDeadFlagRmwNs / 1e6, MBTotal.IrLiveAfterExtNs / 1e6);
      const uint64_t MBEmitPartsSum = MBTotal.IrEmitOpLoopNs + MBTotal.IrEmitEpilogueNs +
                                      MBTotal.IrEmitHelpersNs + MBTotal.IrEmitFinishNs;
      const uint64_t MBEmitBlkHdr = MBTotal.IrEmitLoopNs > MBEmitPartsSum ? (MBTotal.IrEmitLoopNs - MBEmitPartsSum) : 0;
      std::printf(
          "PHASE_PROFILE_MB_IR_EMIT blk_hdr=%.2f op_loop=%.2f epilogue=%.2f helpers=%.2f finish=%.2f\n",
          MBEmitBlkHdr / 1e6, MBTotal.IrEmitOpLoopNs / 1e6, MBTotal.IrEmitEpilogueNs / 1e6,
          MBTotal.IrEmitHelpersNs / 1e6, MBTotal.IrEmitFinishNs / 1e6);
      std::printf(
          "PHASE_PROFILE_MB_WASM_PASSES total=%.2f(%.1f%%) x87=%.2f vec=%.2f memeff=%.2f smc=%.2f "
          "localctx=%.2f deadflagalu=%.2f alg=%.2f flagsel=%.2f ctxacc=%.2f\n",
          MWP / 1e6, 100.0 * MWP / MT,
          MBTotal.PassX87Ns / 1e6, MBTotal.PassVecNs / 1e6, MBTotal.PassMemEffNs / 1e6,
          MBTotal.PassSMCNs / 1e6, MBTotal.PassLocalCtxNs / 1e6, MBTotal.PassDeadFlagALUNs / 1e6,
          MBTotal.PassAlgNs / 1e6, MBTotal.PassFlagSelNs / 1e6, MBTotal.PassCtxAccNs / 1e6);
      std::fflush(stdout);
      ::_exit(0);
    }
    CHECK(MbPid > 0);
    int MbStatus = 0;
    CHECK(::waitpid(MbPid, &MbStatus, 0) == MbPid);
    CHECK(WIFEXITED(MbStatus) && WEXITSTATUS(MbStatus) == 0);
  }

  // Z2 W527: Real-ELF64 (>= 200 untouched GCC functions) 10-phase linked-JIT profile (default mode=0).
  {
    const pid_t ElfPid = ::fork();
    if (ElfPid == 0) {
      std::setvbuf(stdout, nullptr, _IONBF, 0);
      struct ElfFunc {
        std::vector<uint8_t> Bytes;
        uint64_t BasePC {0};
        uint64_t OrigVa {0};
        const char* Lib {""};
      };
      static volatile sig_atomic_t gCurIdx = -1;
      static volatile uint64_t gCurVa = 0;
      auto CrashSigHandler = [](int Sig) {
        char Buf[128];
        int N = std::snprintf(Buf, sizeof(Buf), "REAL_ELF_CRASH sig=%d idx=%d va=0x%llx\n",
                              Sig, (int)gCurIdx, (unsigned long long)gCurVa);
        if (N > 0) (void)::write(2, Buf, static_cast<size_t>(N));
        void* Frames[16];
        const int Nf = ::backtrace(Frames, 16);
        if (Nf > 0) ::backtrace_symbols_fd(Frames, Nf, 2);
        ::_exit(128 + Sig);
      };
      ::signal(SIGSEGV, CrashSigHandler);
      ::signal(SIGABRT, CrashSigHandler);
      ::signal(SIGILL, CrashSigHandler);
      ::signal(SIGFPE, CrashSigHandler);
      ::signal(SIGBUS, CrashSigHandler);

      auto LoadLib = [&](const char* LibName, const char* Path, size_t MaxFuncs, uint64_t LoadBase,
                         std::vector<ElfFunc>& Out) {
        const int Fd = ::open(Path, O_RDONLY);
        if (Fd < 0) {
          std::printf("REAL_ELF_SKIP lib=%s path=%s\n", LibName, Path);
          return;
        }
        struct stat St {};
        if (::fstat(Fd, &St) != 0 || St.st_size <= static_cast<off_t>(sizeof(Elf64_Ehdr))) {
          ::close(Fd);
          return;
        }
        const size_t FileSz = static_cast<size_t>(St.st_size);
        std::vector<uint8_t> FileBuf(FileSz);
        size_t Got = 0U;
        while (Got < FileSz) {
          const ssize_t N = ::read(Fd, FileBuf.data() + Got, FileSz - Got);
          if (N <= 0) break;
          Got += static_cast<size_t>(N);
        }
        ::close(Fd);
        if (Got != FileSz) return;

        const auto* Eh = reinterpret_cast<const Elf64_Ehdr*>(FileBuf.data());
        if (std::memcmp(Eh->e_ident, ELFMAG, SELFMAG) != 0 ||
            Eh->e_ident[EI_CLASS] != ELFCLASS64 ||
            Eh->e_type != ET_DYN || Eh->e_machine != EM_X86_64) {
          return;
        }
        uint64_t RxFileOff = 0, RxFileSz = 0, RxVAddr = 0;
        for (uint16_t I = 0; I < Eh->e_phnum; ++I) {
          const auto* Ph = reinterpret_cast<const Elf64_Phdr*>(
              FileBuf.data() + Eh->e_phoff + static_cast<size_t>(I) * Eh->e_phentsize);
          if (Ph->p_type == PT_LOAD && (Ph->p_flags & PF_X) != 0 && Ph->p_filesz > RxFileSz) {
            RxFileOff = Ph->p_offset;
            RxFileSz = Ph->p_filesz;
            RxVAddr = Ph->p_vaddr;
          }
        }
        if (RxFileSz == 0 || RxFileOff + RxFileSz > FileSz) return;

        std::vector<std::pair<uint64_t, uint64_t>> Syms;
        for (uint16_t S = 0; S < Eh->e_shnum; ++S) {
          const auto* Sh = reinterpret_cast<const Elf64_Shdr*>(
              FileBuf.data() + Eh->e_shoff + static_cast<size_t>(S) * Eh->e_shentsize);
          if ((Sh->sh_type != SHT_SYMTAB && Sh->sh_type != SHT_DYNSYM) ||
              Sh->sh_entsize < sizeof(Elf64_Sym) || Sh->sh_offset + Sh->sh_size > FileSz) {
            continue;
          }
          const size_t Cnt = static_cast<size_t>(Sh->sh_size / Sh->sh_entsize);
          for (size_t K = 0; K < Cnt; ++K) {
            const auto* Sym = reinterpret_cast<const Elf64_Sym*>(
                FileBuf.data() + Sh->sh_offset + K * Sh->sh_entsize);
            if (ELF64_ST_TYPE(Sym->st_info) != STT_FUNC || Sym->st_shndx == SHN_UNDEF ||
                Sym->st_size < 16ULL) {
              continue;
            }
            if (Sym->st_value >= RxVAddr && (Sym->st_value - RxVAddr) < RxFileSz) {
              Syms.emplace_back(Sym->st_value, Sym->st_size);
            }
          }
        }
        for (size_t I = 0; I < Syms.size(); ++I) {
          for (size_t J = I + 1; J < Syms.size(); ++J) {
            if (Syms[J].first < Syms[I].first) std::swap(Syms[I], Syms[J]);
          }
        }
        uint64_t Prev = ~0ULL;
        size_t Added = 0;
        for (const auto& [Va, Sz] : Syms) {
          if (Va == Prev) continue;
          Prev = Va;
          const uint64_t Off = RxFileOff + (Va - RxVAddr);
          const uint64_t Rem = RxFileSz - (Va - RxVAddr);
          const size_t CopyLen = static_cast<size_t>(std::min<uint64_t>(Rem, 4096ULL));
          if (CopyLen < 16U || Off + CopyLen > FileSz) continue;
          ElfFunc F;
          F.Bytes.assign(FileBuf.data() + Off, FileBuf.data() + Off + CopyLen);
          // Unique non-overlapping 64 KiB-aligned page per function avoids
          // MAP_FIXED_NOREPLACE collisions and avoids 1.6 MiB per-compile memmove.
          F.BasePC = LoadBase + static_cast<uint64_t>(Added) * 0x10000ULL;
          F.OrigVa = Va;
          F.Lib = LibName;
          Out.push_back(std::move(F));
          if (++Added >= MaxFuncs) break;
        }
        std::printf("REAL_ELF_LOADED lib=%s count=%zu\n", LibName, Added);
      };

      std::vector<ElfFunc> Funcs;
      LoadLib("libz", "/lib/x86_64-linux-gnu/libz.so.1", 80U, 0x71000000ULL, Funcs);
      LoadLib("libzstd", "/lib/x86_64-linux-gnu/libzstd.so.1", 100U, 0x72000000ULL, Funcs);
      LoadLib("libc", "/lib/x86_64-linux-gnu/libc.so.6", 100U, 0x73000000ULL, Funcs);
      CHECK(Funcs.size() >= 200U);

      Compiler.SetColdFrontendReuseSession(nullptr);
      Compiler.SetColdFrontendReuseCache(nullptr);
      Compiler.SetPreRACir3Mode({false, false, false, false});

      auto FnvMix = [](uint64_t H, const std::vector<uint8_t>& Bytes) -> uint64_t {
        for (uint8_t B : Bytes) {
          H ^= B;
          H *= 1099511628211ULL;
        }
        H ^= static_cast<uint64_t>(Bytes.size());
        H *= 1099511628211ULL;
        return H;
      };

      struct ProfileResult {
        size_t Funcs {0};
        size_t Exact {0};
        double TotalMs {0.0};
        double IrSetupMs {0.0};
        double AllOpsMs {0.0};
        double MruPlansMs {0.0};
        double OpLoopMs {0.0};
        double RefUntouchedMs {0.0}; // deadflagalu + ra_post (runner-speed anchor)
        double PreRaMs {0.0};
        double WasmPassesMs {0.0};
        double RaPostPlusBlkPreMs {0.0}; // untouched W531 runner-speed anchor
        double SetupPlusBlkPreMs {0.0};
        double RaPostPlusFinalizeMs {0.0}; // untouched W532 runner-speed anchor
        double RaEpiFinMs {0.0};
        double SetupPlusBlkPreAnchorMs {0.0}; // untouched W533 runner-speed anchor
        double AllOpsAnchorMs {0.0}; // untouched W534 runner-speed anchor (mru_plans + ir_blkpre)
        double MruAnchorMs {0.0}; // untouched W535 runner-speed anchor (ir_blkpre + op_loop)
        double DeadFlagRmwMs {0.0};
        double DeadFlagAnchorMs {0.0}; // untouched W537 runner-speed anchor (allops_scan + op_loop)
        double PassAlgMs {0.0};
        double AlgAnchorMs {0.0}; // untouched W538 runner-speed anchor (allops_scan + op_loop)
        double PassDeadFlagAluMs {0.0};
        double DeadFlagAluAnchorMs {0.0}; // untouched W539 runner-speed anchor (allops_scan + op_loop)
        double PassLocalCtxMs {0.0};
        double LocalCtxAnchorMs {0.0}; // untouched W540 runner-speed anchor (allops_scan + op_loop)
        double PassFlagSelMs {0.0};
        double FlagSelAnchorMs {0.0}; // untouched W541 runner-speed anchor (allops_scan + op_loop)
        // W542 audit fields (wafex-owned sub-phases + External/FEX decode/ra_post):
        double SetupMs {0.0};
        double DecodeExtMs {0.0};
        double RaPostExtMs {0.0};
        double CfgSccMs {0.0};
        double BlocksReorderMs {0.0};
        double EpilogueMs {0.0};
        double LiveAfterExtMs {0.0};
        double FinishMs {0.0};
        double PassMemEffMs {0.0};
        double FnProMs {0.0};
        double FlagsLiveMs {0.0};
        double TempGprMs {0.0};
        double BudgetEmitMs {0.0};
        double DefUseMs {0.0};
        double RestoreMs {0.0};
        double DefCondMs {0.0};
        double PostChkMs {0.0};
        double IrBlkPreMs {0.0};
        double IrEmitMs {0.0};
        double HelpersMs {0.0};
        double BlkHdrMs {0.0};
        double FinalizeMs {0.0};
        uint64_t Digest {0};
      };
      auto RunProfile = [&](const char* Tag, uint32_t MaxInsns, bool EnableMB, int Iters) -> ProfileResult {
        // Probe warmup in disposable child(ren) so any isolated compiler trap (e.g. SIGILL)
        // is logged with bytes + backtrace instead of aborting the whole 276-function profile.
        struct ProbeState {
          uint8_t Status[512]; // 0=untested, 1=ok, 2=fail, 3=crash
          uint64_t Hash[512];
          int32_t LastIdx;
          int32_t Crashes;
        };
        auto* Sh = static_cast<ProbeState*>(
            ::mmap(nullptr, sizeof(ProbeState), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0));
        CHECK(Sh != MAP_FAILED && Funcs.size() <= 512U);
        std::memset(Sh, 0, sizeof(ProbeState));
        size_t Start = 0;
        for (int Attempt = 0; Attempt < 12 && Start < Funcs.size(); ++Attempt) {
          Sh->LastIdx = -1;
          const pid_t P = ::fork();
          if (P == 0) {
            for (size_t I = Start; I < Funcs.size(); ++I) {
              if (Sh->Status[I] != 0) continue;
              Sh->LastIdx = static_cast<int32_t>(I);
              const auto& F = Funcs[I];
              gCurIdx = static_cast<sig_atomic_t>(I);
              gCurVa = F.OrigVa;
              const auto R = Compiler.CompileRegion(
                  FEXCore::GuestArch::X86_64, F.Bytes.data(), F.Bytes.size(), F.BasePC, F.BasePC,
                  MaxInsns, false, 4, /*EnableTailChaining=*/true, {},
                  Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false, EnableMB);
              if (R.Success && R.DecodedInstructions > 0u && !R.WasmModuleBytes.empty()) {
                Sh->Status[I] = 1;
                Sh->Hash[I] = FnvMix(1469598103934665603ULL, R.WasmModuleBytes);
              } else {
                Sh->Status[I] = 2;
              }
            }
            ::_exit(0);
          }
          int St = 0;
          ::waitpid(P, &St, 0);
          if (WIFEXITED(St) && WEXITSTATUS(St) == 0) break;
          const int32_t Bad = Sh->LastIdx;
          if (Bad >= 0 && static_cast<size_t>(Bad) < Funcs.size()) {
            Sh->Status[Bad] = 3;
            Sh->Crashes++;
            const auto& F = Funcs[Bad];
            std::printf("REAL_ELF_SKIP_CRASH tag=%s idx=%d lib=%s va=0x%llx exit=%d bytes=",
                        Tag, Bad, F.Lib, (unsigned long long)F.OrigVa,
                        WIFEXITED(St) ? WEXITSTATUS(St) : -WTERMSIG(St));
            const size_t N = std::min<size_t>(F.Bytes.size(), 24U);
            for (size_t B = 0; B < N; ++B) std::printf("%02x", F.Bytes[B]);
            std::printf("\n");
            Start = static_cast<size_t>(Bad) + 1U;
          } else {
            break;
          }
        }
        std::vector<size_t> OkIdx;
        std::vector<uint64_t> WarmHashes;
        size_t Fails = 0;
        size_t Crashes = static_cast<size_t>(Sh->Crashes);
        for (size_t I = 0; I < Funcs.size(); ++I) {
          if (Sh->Status[I] == 1) {
            OkIdx.push_back(I);
            WarmHashes.push_back(Sh->Hash[I]);
          } else if (Sh->Status[I] == 2) {
            ++Fails;
          }
        }
        ::munmap(Sh, sizeof(ProbeState));
        gCurIdx = -1;
        std::printf("REAL_ELF_WARM tag=%s ok=%zu fail=%zu crash=%zu total=%zu\n",
                    Tag, OkIdx.size(), Fails, Crashes, Funcs.size());
        CHECK(OkIdx.size() >= 200U);

        FEXCore::CPU::CompilePhaseProfile P {};
        FEXCore::CPU::SetCompilePhaseProfile(&P);
        uint64_t Digest = 1469598103934665603ULL;
        size_t Exact = 0;
        size_t TotalWasmBytes = 0;
        uint64_t TotalInsns = 0;
        uint64_t FnvMixNs = 0;
        const uint64_t W0 = FEXCore::CPU::PhaseProfileNowNs();
        for (int Iter = 0; Iter < Iters; ++Iter) {
          for (size_t K = 0; K < OkIdx.size(); ++K) {
            const auto& F = Funcs[OkIdx[K]];
            const auto R = Compiler.CompileRegion(
                FEXCore::GuestArch::X86_64, F.Bytes.data(), F.Bytes.size(), F.BasePC, F.BasePC,
                MaxInsns, false, 4, /*EnableTailChaining=*/true, {},
                Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false, EnableMB);
            if (R.Success && !R.WasmModuleBytes.empty()) {
              const uint64_t FH0 = FEXCore::CPU::PhaseProfileNowNs();
              const uint64_t H = FnvMix(1469598103934665603ULL, R.WasmModuleBytes);
              FnvMixNs += FEXCore::CPU::PhaseProfileNowNs() - FH0;
              if (Iter == 0) {
                if (H == WarmHashes[K]) ++Exact;
                Digest ^= H + 0x9e3779b97f4a7c15ULL + (Digest << 6) + (Digest >> 2);
                TotalWasmBytes += R.WasmModuleBytes.size();
                TotalInsns += R.DecodedInstructions;
              }
            }
          }
        }
        P.TotalNs = FEXCore::CPU::PhaseProfileNowNs() - W0;
        FEXCore::CPU::SetCompilePhaseProfile(nullptr);
        const uint64_t TimedInnerNs =
            P.SetupNs + P.BeforePreRAHookNs + P.AfterPreRAHookNs + P.PostIRChecksNs +
            P.IrSetupAndScanNs + P.IrBlockPrePassNs + P.IrEmitLoopNs + P.FinalizeNs;
        const double RegionGlueMs =
            P.CompileRegionNs > TimedInnerNs ? (P.CompileRegionNs - TimedInnerNs) / 1e6 : 0.0;
        const double FnvMixMs = FnvMixNs / 1e6;
        const double CompileOnlyMs = P.CompileRegionNs / 1e6;
        const double OuterResidMs = std::max(0.0, (P.TotalNs / 1e6) - CompileOnlyMs - FnvMixMs);
        const double Accounted97Ms = (TimedInnerNs / 1e6) + RegionGlueMs + FnvMixMs;
        std::printf(
            "[AUDIT-W559-UNACCOUNTED] tag=%s total_ms=%.2f compile_only_ms=%.2f avg_compile_us=%.2f "
            "accounted_ms=%.2f(%.1f%%) inner_ms=%.2f glue_build_ms=%.2f fnv_mix_ms=%.2f outer_resid_ms=%.2f\n",
            Tag, P.TotalNs / 1e6, CompileOnlyMs, (CompileOnlyMs * 1e3) / std::max<size_t>(1, OkIdx.size() * Iters),
            Accounted97Ms, 100.0 * Accounted97Ms / std::max(P.TotalNs / 1e6, 0.01),
            TimedInnerNs / 1e6, RegionGlueMs, FnvMixMs, OuterResidMs);

        const double T = static_cast<double>(P.TotalNs);
        const uint64_t WP = P.PassX87Ns + P.PassVecNs + P.PassMemEffNs + P.PassSMCNs +
                            P.PassLocalCtxNs + P.PassDeadFlagALUNs + P.PassAlgNs +
                            P.PassFlagSelNs + P.PassCtxAccNs;
        const uint64_t EmitParts = P.IrEmitOpLoopNs + P.IrEmitEpilogueNs +
                                   P.IrEmitHelpersNs + P.IrEmitFinishNs;
        const uint64_t BlkHdr = P.IrEmitLoopNs > EmitParts ? (P.IrEmitLoopNs - EmitParts) : 0;
        const uint64_t NCalls = static_cast<uint64_t>(OkIdx.size()) * static_cast<uint64_t>(Iters);
        std::printf(
            "REAL_ELF_PROFILE tag=%s funcs=%zu exact=%zu/%zu iters=%d calls=%llu insns=%llu wasm_b=%zu "
            "total_ms=%.2f avg_us=%.2f digest=%016llx\n",
            Tag, OkIdx.size(), Exact, OkIdx.size(), Iters, (unsigned long long)NCalls,
            (unsigned long long)TotalInsns, TotalWasmBytes, T / 1e6, (T / 1e3) / NCalls,
            (unsigned long long)Digest);
        std::printf(
            "REAL_ELF_PHASES tag=%s setup=%.2f(%.1f%%) pre_ra=%.2f(%.1f%%) wasm_passes=%.2f(%.1f%%) "
            "ra_post=%.2f(%.1f%%) post_chk=%.2f(%.1f%%) ir_setup=%.2f(%.1f%%) ir_blkpre=%.2f(%.1f%%) "
            "ir_emit=%.2f(%.1f%%) finalize=%.2f(%.1f%%)\n",
            Tag,
            P.SetupNs / 1e6, 100.0 * P.SetupNs / T,
            P.BeforePreRAHookNs / 1e6, 100.0 * P.BeforePreRAHookNs / T,
            WP / 1e6, 100.0 * WP / T,
            P.AfterPreRAHookNs / 1e6, 100.0 * P.AfterPreRAHookNs / T,
            P.PostIRChecksNs / 1e6, 100.0 * P.PostIRChecksNs / T,
            P.IrSetupAndScanNs / 1e6, 100.0 * P.IrSetupAndScanNs / T,
            P.IrBlockPrePassNs / 1e6, 100.0 * P.IrBlockPrePassNs / T,
            P.IrEmitLoopNs / 1e6, 100.0 * P.IrEmitLoopNs / T,
            P.FinalizeNs / 1e6, 100.0 * P.FinalizeNs / T);
        std::printf(
            "REAL_ELF_IR_PRE tag=%s blocks_reorder=%.2f allops_scan=%.2f cfg_scc_locals=%.2f "
            "mru_plans=%.2f(fn_pro=%.2f fn_ctor=%.2f defuse=%.2f budget=%.2f restore=%.2f "
            "flagslive=%.2f defcond=%.2f tempgpr=%.2f) deadflag_rmw=%.2f liveafter_ext=%.2f\n",
            Tag,
            P.IrBlocksReorderNs / 1e6, P.IrAllOpsScanNs / 1e6, P.IrCfgSccLocalsNs / 1e6,
            P.IrMruPlansNs / 1e6, P.IrFnCtorPrologueNs / 1e6, P.IrFnCtorOnlyNs / 1e6,
            P.IrDefUseNs / 1e6, P.IrBudgetEmitNs / 1e6, P.IrRestoreRestNs / 1e6,
            P.IrFlagsLiveNs / 1e6, P.IrDefCondTablesNs / 1e6, P.IrTempGprLiveNs / 1e6,
            P.IrDeadFlagRmwNs / 1e6, P.IrLiveAfterExtNs / 1e6);
        std::printf(
            "REAL_ELF_IR_EMIT tag=%s blk_hdr=%.2f op_loop=%.2f epilogue=%.2f helpers=%.2f finish=%.2f\n",
            Tag, BlkHdr / 1e6, P.IrEmitOpLoopNs / 1e6, P.IrEmitEpilogueNs / 1e6,
            P.IrEmitHelpersNs / 1e6, P.IrEmitFinishNs / 1e6);
        std::printf(
            "REAL_ELF_PASSES tag=%s x87=%.2f vec=%.2f memeff=%.2f smc=%.2f localctx=%.2f "
            "deadflagalu=%.2f alg=%.2f flagsel=%.2f ctxacc=%.2f\n",
            Tag,
            P.PassX87Ns / 1e6, P.PassVecNs / 1e6, P.PassMemEffNs / 1e6, P.PassSMCNs / 1e6,
            P.PassLocalCtxNs / 1e6, P.PassDeadFlagALUNs / 1e6, P.PassAlgNs / 1e6,
            P.PassFlagSelNs / 1e6, P.PassCtxAccNs / 1e6);
        CHECK(Exact == OkIdx.size());
        const double WasmPassesSumMs =
            (P.PassX87Ns + P.PassVecNs + P.PassMemEffNs + P.PassSMCNs +
             P.PassLocalCtxNs + P.PassDeadFlagALUNs + P.PassAlgNs +
             P.PassFlagSelNs + P.PassCtxAccNs) / 1e6;
        const double PreRaTotalMs = P.BeforePreRAHookNs / 1e6;
        const double FexFrontMs = PreRaTotalMs - WasmPassesSumMs;
        std::printf(
            "[AUDIT-W531-PRERA-SPLIT] tag=%s total_ms=%.2f decode_ms=%.2f fex_passes_ms=%.2f "
            "wasm_passes_ms=%.2f top_subpasses=alg:%.2f,deadflagalu:%.2f,localctx:%.2f,flagsel:%.2f,memeff:%.2f,vec:%.2f,smc:%.2f,ctxacc:%.2f,x87:%.2f\n",
            Tag, PreRaTotalMs, FexFrontMs, 0.0, WasmPassesSumMs,
            P.PassAlgNs / 1e6, P.PassDeadFlagALUNs / 1e6, P.PassLocalCtxNs / 1e6,
            P.PassFlagSelNs / 1e6, P.PassMemEffNs / 1e6, P.PassVecNs / 1e6,
            P.PassSMCNs / 1e6, P.PassCtxAccNs / 1e6, P.PassX87Ns / 1e6);
        return ProfileResult {
            OkIdx.size(), Exact, T / 1e6,
            P.IrSetupAndScanNs / 1e6, P.IrAllOpsScanNs / 1e6, P.IrMruPlansNs / 1e6,
            P.IrEmitOpLoopNs / 1e6,
            (P.PassDeadFlagALUNs + P.AfterPreRAHookNs) / 1e6,
            PreRaTotalMs, WasmPassesSumMs,
            (P.AfterPreRAHookNs + P.IrBlockPrePassNs) / 1e6,
            (P.SetupNs + P.IrBlockPrePassNs) / 1e6,
            (P.AfterPreRAHookNs + P.FinalizeNs) / 1e6,
            (P.AfterPreRAHookNs + P.IrEmitEpilogueNs + P.FinalizeNs) / 1e6,
            (P.IrSetupAndScanNs + P.IrBlockPrePassNs) / 1e6,
            (P.IrMruPlansNs + P.IrBlockPrePassNs) / 1e6,
            (P.IrBlockPrePassNs + P.IrEmitOpLoopNs) / 1e6,
            P.IrDeadFlagRmwNs / 1e6,
            (P.IrAllOpsScanNs + P.IrEmitOpLoopNs) / 1e6,
            P.PassAlgNs / 1e6,
            (P.IrAllOpsScanNs + P.IrEmitOpLoopNs) / 1e6,
            P.PassDeadFlagALUNs / 1e6,
            (P.IrAllOpsScanNs + P.IrEmitOpLoopNs) / 1e6,
            P.PassLocalCtxNs / 1e6,
            (P.IrAllOpsScanNs + P.IrEmitOpLoopNs) / 1e6,
            P.PassFlagSelNs / 1e6,
            (P.IrAllOpsScanNs + P.IrEmitOpLoopNs) / 1e6,
            P.SetupNs / 1e6,
            FexFrontMs,
            P.AfterPreRAHookNs / 1e6,
            P.IrCfgSccLocalsNs / 1e6,
            P.IrBlocksReorderNs / 1e6,
            P.IrEmitEpilogueNs / 1e6,
            P.IrLiveAfterExtNs / 1e6,
            P.IrEmitFinishNs / 1e6,
            P.PassMemEffNs / 1e6,
            P.IrFnCtorPrologueNs / 1e6,
            P.IrFlagsLiveNs / 1e6,
            P.IrTempGprLiveNs / 1e6,
            P.IrBudgetEmitNs / 1e6,
            P.IrDefUseNs / 1e6,
            P.IrRestoreRestNs / 1e6,
            P.IrDefCondTablesNs / 1e6,
            P.PostIRChecksNs / 1e6,
            P.IrBlockPrePassNs / 1e6,
            P.IrEmitLoopNs / 1e6,
            P.IrEmitHelpersNs / 1e6,
            BlkHdr / 1e6,
            P.FinalizeNs / 1e6,
            Digest};
      };

      const ProfileResult Sb = RunProfile("SB32", 32u, false, 5);
      const ProfileResult Mb = RunProfile("MB64", 64u, true, 5);
      // Verify 276/276 real GCC functions compile cleanly & deterministically with stub CPUID/SoftFloatCompare imports.
      Compiler.SetHostStubSysImportsForTest(true);
      size_t Ok276 = 0;
      size_t Exact276 = 0;
      std::vector<uint64_t> StubHashes(Funcs.size(), 0);
      for (size_t I = 0; I < Funcs.size(); ++I) {
        const auto& F = Funcs[I];
        const auto R = Compiler.CompileRegion(
            FEXCore::GuestArch::X86_64, F.Bytes.data(), F.Bytes.size(), F.BasePC, F.BasePC,
            32u, false, 4, /*EnableTailChaining=*/true, {},
            Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false, false);
        if (R.Success && R.DecodedInstructions > 0u && !R.WasmModuleBytes.empty()) {
          ++Ok276;
          StubHashes[I] = FnvMix(1469598103934665603ULL, R.WasmModuleBytes);
        }
      }
      for (size_t I = 0; I < Funcs.size(); ++I) {
        const auto& F = Funcs[I];
        const auto R = Compiler.CompileRegion(
            FEXCore::GuestArch::X86_64, F.Bytes.data(), F.Bytes.size(), F.BasePC, F.BasePC,
            32u, false, 4, /*EnableTailChaining=*/true, {},
            Wafex::GuestIR::WasmAddressMode::Mem64Table64, false, false, false);
        if (R.Success && !R.WasmModuleBytes.empty() &&
            FnvMix(1469598103934665603ULL, R.WasmModuleBytes) == StubHashes[I]) {
          ++Exact276;
        }
      }
      Compiler.SetHostStubSysImportsForTest(false);
      std::printf("REAL_ELF_ALL276 ok=%zu/%zu exact=%zu/%zu\n", Ok276, Funcs.size(), Exact276, Funcs.size());
      CHECK(Ok276 == Funcs.size() && Exact276 == Funcs.size());
      constexpr uint64_t RefSbDigest = 0xb6e2213b1b86e144ULL;
      constexpr uint64_t RefMbDigest = 0xbedf241bcde50bfdULL;
      constexpr double RefSbMs = 37.75;
      constexpr double RefMbMs = 29.73;
      const bool SbMatch = (Sb.Digest == RefSbDigest);
      const bool MbMatch = (Mb.Digest == RefMbDigest);
      std::printf(
          "REAL_ELF_BYTE_EXACT sb_match=%d(got=%016llx ref=%016llx) mb_match=%d(got=%016llx ref=%016llx)\n",
          SbMatch ? 1 : 0, (unsigned long long)Sb.Digest, (unsigned long long)RefSbDigest,
          MbMatch ? 1 : 0, (unsigned long long)Mb.Digest, (unsigned long long)RefMbDigest);
      CHECK(SbMatch && MbMatch);
      // W527 baselines (cd85e997c, CI 52328457160):
      // SB32: ir_setup=3.03, allops_scan=0.96, mru_plans=1.45, deadflagalu+ra_post=0.43+1.09=1.52
      // MB64: ir_setup=2.96, allops_scan=0.94, mru_plans=1.43, deadflagalu+ra_post=0.42+1.06=1.48
      const double SbPairRatio = (Sb.AllOpsMs + Sb.MruPlansMs) / std::max(Sb.RefUntouchedMs, 0.01);
      const double MbPairRatio = (Mb.AllOpsMs + Mb.MruPlansMs) / std::max(Mb.RefUntouchedMs, 0.01);
      const double SbRefPairRatio = (0.96 + 1.45) / 1.52;
      const double MbRefPairRatio = (0.94 + 1.43) / 1.48;
      const double SbNormDeltaPct = 100.0 * (SbPairRatio - SbRefPairRatio) / SbRefPairRatio;
      const double MbNormDeltaPct = 100.0 * (MbPairRatio - MbRefPairRatio) / MbRefPairRatio;
      // W528 baseline (5a6ba0dd0, CI 52333121211):
      // SB32: op_loop=6.38ms, total=35.55ms, deadflagalu+ra_post=0.76+2.11=2.87ms
      // MB64: op_loop=6.33ms, total=32.97ms, deadflagalu+ra_post=0.74+2.09=2.83ms
      const double SbOpRatio = Sb.OpLoopMs / std::max(Sb.RefUntouchedMs, 0.01);
      const double SbRefOpRatio = 6.38 / 2.87;
      const double SbOpNormPct = 100.0 * (SbOpRatio - SbRefOpRatio) / SbRefOpRatio;
      const double SbTotRatio = Sb.TotalMs / std::max(Sb.RefUntouchedMs, 0.01);
      const double SbRefTotRatio = 35.55 / 2.87;
      const double SbTotNormPct = 100.0 * (SbTotRatio - SbRefTotRatio) / SbRefTotRatio;
      const double MbOpRatio = Mb.OpLoopMs / std::max(Mb.RefUntouchedMs, 0.01);
      const double MbRefOpRatio = 6.33 / 2.83;
      const double MbOpNormPct = 100.0 * (MbOpRatio - MbRefOpRatio) / MbRefOpRatio;
      // W529 baseline (fb21425a1, CI 52351031215):
      // SB32: op_loop=5.04ms, total=29.76ms, deadflagalu+ra_post=0.64+1.92=2.56ms
      // MB64: op_loop=4.91ms, total=28.09ms, deadflagalu+ra_post=0.66+1.85=2.51ms
      const double W530OpRatio = Sb.OpLoopMs / std::max(Sb.RefUntouchedMs, 0.01);
      const double W530RefOpRatio = 5.04 / 2.56;
      const double W530OpNormPct = 100.0 * (W530OpRatio - W530RefOpRatio) / W530RefOpRatio;
      const double W530TotRatio = Sb.TotalMs / std::max(Sb.RefUntouchedMs, 0.01);
      const double W530RefTotRatio = 29.76 / 2.56;
      const double W530TotNormPct = 100.0 * (W530TotRatio - W530RefTotRatio) / W530RefTotRatio;
      const double W530MbOpRatio = Mb.OpLoopMs / std::max(Mb.RefUntouchedMs, 0.01);
      const double W530MbRefOpRatio = 4.91 / 2.51;
      const double W530MbOpNormPct = 100.0 * (W530MbOpRatio - W530MbRefOpRatio) / W530MbRefOpRatio;
      // W530 baseline (4e5ea6f08, CI 52356078887):
      // SB32: pre_ra=4.88ms, wasm_passes=2.10ms, total=17.90ms, ra_post+ir_blkpre=1.03+1.16=2.19ms
      // MB64: pre_ra=4.88ms, wasm_passes=2.14ms, total=16.89ms, ra_post+ir_blkpre=1.02+1.20=2.22ms
      const double W531PreRatio = Sb.PreRaMs / std::max(Sb.RaPostPlusBlkPreMs, 0.01);
      const double W531RefPreRatio = 4.88 / 2.19;
      const double W531PreNormPct = 100.0 * (W531PreRatio - W531RefPreRatio) / W531RefPreRatio;
      const double W531TotRatio = Sb.TotalMs / std::max(Sb.RaPostPlusBlkPreMs, 0.01);
      const double W531RefTotRatio = 17.90 / 2.19;
      const double W531TotNormPct = 100.0 * (W531TotRatio - W531RefTotRatio) / W531RefTotRatio;
      const double W531WasmRatio = Sb.WasmPassesMs / std::max(Sb.RaPostPlusBlkPreMs, 0.01);
      const double W531RefWasmRatio = 2.10 / 2.19;
      const double W531WasmNormPct = 100.0 * (W531WasmRatio - W531RefWasmRatio) / W531RefWasmRatio;
      // W531 baseline (47875942b, CI 52359889505):
      // SB32: setup+ir_blkpre=2.21+1.53=3.74ms, ra_post+finalize=1.41+0.50=1.91ms
      // MB64: setup+ir_blkpre=1.17+1.53=2.70ms, ra_post+finalize=1.44+0.49=1.93ms
      const double W532SbRatio = Sb.SetupPlusBlkPreMs / std::max(Sb.RaPostPlusFinalizeMs, 0.01);
      const double W532RefSbRatio = 3.74 / 1.91;
      const double W532SbNormPct = 100.0 * (W532SbRatio - W532RefSbRatio) / W532RefSbRatio;
      const double W532MbRatio = Mb.SetupPlusBlkPreMs / std::max(Mb.RaPostPlusFinalizeMs, 0.01);
      const double W532RefMbRatio = 2.70 / 1.93;
      const double W532MbNormPct = 100.0 * (W532MbRatio - W532RefMbRatio) / W532RefMbRatio;
      // W532 baseline (9e32f4cd2, CI 52361718897):
      // SB32: ra_post+epilogue+finalize=1.92+1.22+0.59=3.73ms, ir_setup+ir_blkpre=5.03+1.69=6.72ms
      const double W533Ratio = Sb.RaEpiFinMs / std::max(Sb.SetupPlusBlkPreAnchorMs, 0.01);
      const double W533RefRatio = 3.73 / 6.72;
      const double W533NormPct = 100.0 * (W533Ratio - W533RefRatio) / W533RefRatio;
      // W533 baseline (1536557e3, CI 52363595451):
      // SB32: allops_scan=1.30ms, untouched mru_plans+ir_blkpre=1.87+1.31=3.18ms
      const double W534Ratio = Sb.AllOpsMs / std::max(Sb.AllOpsAnchorMs, 0.01);
      const double W534RefRatio = 1.30 / 3.18;
      const double W534NormPct = 100.0 * (W534Ratio - W534RefRatio) / W534RefRatio;
      // W534 baseline (4b8f3e9f8, CI 52366527761):
      // SB32: mru_plans=1.32ms, untouched ir_blkpre+op_loop=1.00+2.68=3.68ms
      // MB64: mru_plans=1.37ms, untouched ir_blkpre+op_loop=1.00+2.74=3.74ms
      const double W535SbRatio = Sb.MruPlansMs / std::max(Sb.MruAnchorMs, 0.01);
      const double W535RefSbRatio = 1.32 / 3.68;
      const double W535SbNormPct = 100.0 * (W535SbRatio - W535RefSbRatio) / W535RefSbRatio;
      const double W535MbRatio = Mb.MruPlansMs / std::max(Mb.MruAnchorMs, 0.01);
      const double W535RefMbRatio = 1.37 / 3.74;
      const double W535MbNormPct = 100.0 * (W535MbRatio - W535RefMbRatio) / W535RefMbRatio;
      // W535 baseline (e99bc0e55, CI 52370169380):
      // SB32: deadflag_rmw=0.91ms, untouched allops_scan+op_loop=1.19+4.73=5.92ms
      const double W537Ratio = Sb.DeadFlagRmwMs / std::max(Sb.DeadFlagAnchorMs, 0.01);
      const double W537RefRatio = 0.91 / 5.92;
      const double W537NormPct = 100.0 * (W537Ratio - W537RefRatio) / W537RefRatio;
      // W537 baseline (c0b7ffbdc, CI 52375499068):
      // SB32: alg=1.09ms, untouched allops_scan+op_loop=1.20+4.75=5.95ms
      const double W538Ratio = Sb.PassAlgMs / std::max(Sb.AlgAnchorMs, 0.01);
      const double W538RefRatio = 1.09 / 5.95;
      const double W538NormPct = 100.0 * (W538Ratio - W538RefRatio) / W538RefRatio;
      // W537 baseline (c0b7ffbdc, CI 52375499068):
      // SB32: deadflagalu=0.70ms, untouched allops_scan+op_loop=1.20+4.75=5.95ms
      const double W539Ratio = Sb.PassDeadFlagAluMs / std::max(Sb.DeadFlagAluAnchorMs, 0.01);
      const double W539RefRatio = 0.70 / 5.95;
      const double W539NormPct = 100.0 * (W539Ratio - W539RefRatio) / W539RefRatio;
      // W537 baseline (c0b7ffbdc, CI 52375499068):
      // SB32: localctx=0.46ms, untouched allops_scan+op_loop=1.20+4.75=5.95ms
      const double W540Ratio = Sb.PassLocalCtxMs / std::max(Sb.LocalCtxAnchorMs, 0.01);
      const double W540RefRatio = 0.46 / 5.95;
      const double W540NormPct = 100.0 * (W540Ratio - W540RefRatio) / W540RefRatio;
      // W537 baseline (c0b7ffbdc, CI 52375499068):
      // SB32: flagsel=0.35ms, untouched allops_scan+op_loop=1.20+4.75=5.95ms
      const double W541Ratio = Sb.PassFlagSelMs / std::max(Sb.FlagSelAnchorMs, 0.01);
      const double W541RefRatio = 0.35 / 5.95;
      const double W541NormPct = 100.0 * (W541Ratio - W541RefRatio) / W541RefRatio;
      // W542 full wafex-owned sub-phase ranking across SB32 + MB64 (External/FEX decode & ra_post reported separately).
      struct RankedSubPhase {
        const char* Name;
        double SbMs;
        double MbMs;
      };
      std::vector<RankedSubPhase> W542Phases = {
          {"op_loop", Sb.OpLoopMs, Mb.OpLoopMs},
          {"mru_plans", Sb.MruPlansMs, Mb.MruPlansMs},
          {"allops_scan", Sb.AllOpsMs, Mb.AllOpsMs},
          {"epilogue", Sb.EpilogueMs, Mb.EpilogueMs},
          {"deadflag_rmw", Sb.DeadFlagRmwMs, Mb.DeadFlagRmwMs},
          {"alg", Sb.PassAlgMs, Mb.PassAlgMs},
          {"liveafter_ext", Sb.LiveAfterExtMs, Mb.LiveAfterExtMs},
          {"cfg_scc_locals", Sb.CfgSccMs, Mb.CfgSccMs},
          {"deadflagalu", Sb.PassDeadFlagAluMs, Mb.PassDeadFlagAluMs},
          {"localctx", Sb.PassLocalCtxMs, Mb.PassLocalCtxMs},
          {"flagsel", Sb.PassFlagSelMs, Mb.PassFlagSelMs},
          {"blocks_reorder", Sb.BlocksReorderMs, Mb.BlocksReorderMs},
          {"finish", Sb.FinishMs, Mb.FinishMs},
          {"memeff", Sb.PassMemEffMs, Mb.PassMemEffMs},
      };
      std::sort(W542Phases.begin(), W542Phases.end(),
                [](const RankedSubPhase& A, const RankedSubPhase& B) { return A.SbMs > B.SbMs; });
      std::string Top10;
      for (size_t I = 0; I < std::min<size_t>(10, W542Phases.size()); ++I) {
        char Buf[96];
        std::snprintf(Buf, sizeof(Buf), "%s%s:%.2f(%.1f%%)/%.2f(%.1f%%)",
                      I == 0 ? "" : ",",
                      W542Phases[I].Name,
                      W542Phases[I].SbMs, 100.0 * W542Phases[I].SbMs / std::max(Sb.TotalMs, 0.01),
                      W542Phases[I].MbMs, 100.0 * W542Phases[I].MbMs / std::max(Mb.TotalMs, 0.01));
        Top10 += Buf;
      }
      std::printf(
          "[AUDIT-W542-TOP10-PHASES] sb_total_ms=%.2f mb_total_ms=%.2f "
          "ext_fex_decode=%.2f/%.2f ext_fex_ra_post=%.2f/%.2f "
          "mru_sub=fn_pro:%.2f(defuse:%.2f+budget:%.2f+rest:%.2f)+flagslive:%.2f+tempgpr:%.2f+defcond:%.2f "
          "top=%s\n",
          Sb.TotalMs, Mb.TotalMs,
          Sb.DecodeExtMs, Mb.DecodeExtMs,
          Sb.RaPostExtMs, Mb.RaPostExtMs,
          Sb.FnProMs, Sb.DefUseMs, Sb.BudgetEmitMs, Sb.RestoreMs,
          Sb.FlagsLiveMs, Sb.TempGprMs, Sb.DefCondMs,
          Top10.c_str());
      // W542 baseline (56a287c1f, CI 52388895352):
      // SB32: op_loop=3.63ms, untouched mru_plans+allops_scan=1.72+0.88=2.60ms
      const double W543Ratio = Sb.OpLoopMs / std::max(Sb.MruPlansMs + Sb.AllOpsMs, 0.01);
      const double W543RefRatio = 3.63 / 2.60;
      const double W543NormPct = 100.0 * (W543Ratio - W543RefRatio) / W543RefRatio;
      // W543 baseline (7c9d04b24, CI 52390177715):
      // SB32: fn_pro=0.91ms, untouched allops_scan+op_loop=0.87+3.62=4.49ms
      const double W544Ratio = Sb.FnProMs / std::max(Sb.AllOpsMs + Sb.OpLoopMs, 0.01);
      const double W544RefRatio = 0.91 / 4.49;
      const double W544NormPct = 100.0 * (W544Ratio - W544RefRatio) / W544RefRatio;
      // W544 baseline (78c256ffc, CI 52391567760):
      // SB32: cfg_scc_locals=0.51ms, untouched allops_scan+op_loop=0.92+3.77=4.69ms
      const double W545Ratio = Sb.CfgSccMs / std::max(Sb.AllOpsMs + Sb.OpLoopMs, 0.01);
      const double W545RefRatio = 0.51 / 4.69;
      const double W545NormPct = 100.0 * (W545Ratio - W545RefRatio) / W545RefRatio;
      // W545 baseline (88d176617, CI 52392799550):
      // SB32: liveafter_ext=0.72ms, untouched allops_scan+op_loop=1.42+5.70=7.12ms
      const double W546Ratio = Sb.LiveAfterExtMs / std::max(Sb.AllOpsMs + Sb.OpLoopMs, 0.01);
      const double W546RefRatio = 0.72 / 7.12;
      const double W546NormPct = 100.0 * (W546Ratio - W546RefRatio) / W546RefRatio;
      // W546 baseline (e71da8722, CI 52394020471):
      // SB32: allops_scan=1.02ms, untouched mru_plans+op_loop=1.70+3.77=5.47ms
      const double W547Ratio = Sb.AllOpsMs / std::max(Sb.MruPlansMs + Sb.OpLoopMs, 0.01);
      const double W547RefRatio = 1.02 / 5.47;
      const double W547NormPct = 100.0 * (W547Ratio - W547RefRatio) / W547RefRatio;
      // W547 baseline (e168865ee, CI 52398999773):
      // SB32: flagslive=0.28ms, untouched tempgpr+op_loop=0.32+6.59=6.91ms
      const double W548Ratio = Sb.FlagsLiveMs / std::max(Sb.TempGprMs + Sb.OpLoopMs, 0.01);
      const double W548RefRatio = 0.28 / 6.91;
      const double W548NormPct = 100.0 * (W548Ratio - W548RefRatio) / W548RefRatio;
      // W548 baseline (aee00f1f1, CI 52400522965):
      // SB32: defuse=0.20ms, untouched tempgpr+op_loop=0.20+3.83=4.03ms
      const double W549Ratio = Sb.DefUseMs / std::max(Sb.TempGprMs + Sb.OpLoopMs, 0.01);
      const double W549RefRatio = 0.20 / 4.03;
      const double W549NormPct = 100.0 * (W549Ratio - W549RefRatio) / W549RefRatio;
      // W549 baseline (dc794989e, CI 52404389238):
      // SB32: tempgpr=0.20ms, untouched defcond+op_loop=0.06+3.64=3.70ms
      const double W550Ratio = Sb.TempGprMs / std::max(Sb.DefCondMs + Sb.OpLoopMs, 0.01);
      const double W550RefRatio = 0.20 / 3.70;
      const double W550NormPct = 100.0 * (W550Ratio - W550RefRatio) / W550RefRatio;
      // Z2 W552: Top 5 remaining CompileWasm64IR sinks (SB32 ms + share of sb_total_ms).
      std::printf(
          "[AUDIT-W552-COMPILE-TOP5] sb_total_ms=%.2f "
          "1=op_loop:%.2f(%.1f%%) 2=mru_plans:%.2f(%.1f%%) "
          "3=epilogue:%.2f(%.1f%%) 4=allops_scan:%.2f(%.1f%%) "
          "5=deadflag_rmw:%.2f(%.1f%%)\n",
          Sb.TotalMs,
          Sb.OpLoopMs, 100.0 * Sb.OpLoopMs / std::max(Sb.TotalMs, 0.01),
          Sb.MruPlansMs, 100.0 * Sb.MruPlansMs / std::max(Sb.TotalMs, 0.01),
          Sb.EpilogueMs, 100.0 * Sb.EpilogueMs / std::max(Sb.TotalMs, 0.01),
          Sb.AllOpsMs, 100.0 * Sb.AllOpsMs / std::max(Sb.TotalMs, 0.01),
          Sb.DeadFlagRmwMs, 100.0 * Sb.DeadFlagRmwMs / std::max(Sb.TotalMs, 0.01));
      // W551 baseline (864dd80ca, CI 52408694104):
      // SB32: allops_scan=0.89ms, untouched cfg_scc_locals+op_loop=0.33+3.69=4.02ms
      const double W552Ratio = Sb.AllOpsMs / std::max(Sb.CfgSccMs + Sb.OpLoopMs, 0.01);
      const double W552RefRatio = 0.89 / 4.02;
      const double W552NormPct = 100.0 * (W552Ratio - W552RefRatio) / W552RefRatio;
      // W552 baseline (6c2171a26, CI 52409895196):
      // SB32: op_loop=3.79ms, untouched cfg_scc_locals+deadflag_rmw=0.40+0.66=1.06ms
      const double W553Ratio = Sb.OpLoopMs / std::max(Sb.CfgSccMs + Sb.DeadFlagRmwMs, 0.01);
      const double W553RefRatio = 3.79 / 1.06;
      const double W553NormPct = 100.0 * (W553Ratio - W553RefRatio) / W553RefRatio;
      // Z2 W555: Full accounting of sb_total_ms (>= 90% target) across every timed phase.
      const double W555AccountedMs =
          Sb.SetupMs + Sb.DecodeExtMs + Sb.WasmPassesMs + Sb.RaPostExtMs +
          Sb.PostChkMs + Sb.IrSetupMs + Sb.IrBlkPreMs + Sb.IrEmitMs + Sb.FinalizeMs;
      const double W555UnaccountedMs = Sb.TotalMs - W555AccountedMs;
      const double W555AccountedPct = 100.0 * W555AccountedMs / std::max(Sb.TotalMs, 0.01);
      std::printf(
          "[AUDIT-W555-FULL-BREAKDOWN] sb_total_ms=%.2f accounted_ms=%.2f(%.1f%%) unaccounted_ms=%.2f "
          "setup=%.2f(%.1f%%) ext_fex_decode=%.2f(%.1f%%) wasm_passes=%.2f(%.1f%%) ra_post=%.2f(%.1f%%) "
          "post_chk=%.2f(%.1f%%) ir_setup=%.2f(%.1f%%) ir_blkpre=%.2f(%.1f%%) ir_emit=%.2f(%.1f%%) "
          "finalize=%.2f(%.1f%%) emit_split=blk_hdr:%.2f+op_loop:%.2f+epi:%.2f+hlp:%.2f+fin:%.2f\n",
          Sb.TotalMs, W555AccountedMs, W555AccountedPct, W555UnaccountedMs,
          Sb.SetupMs, 100.0 * Sb.SetupMs / std::max(Sb.TotalMs, 0.01),
          Sb.DecodeExtMs, 100.0 * Sb.DecodeExtMs / std::max(Sb.TotalMs, 0.01),
          Sb.WasmPassesMs, 100.0 * Sb.WasmPassesMs / std::max(Sb.TotalMs, 0.01),
          Sb.RaPostExtMs, 100.0 * Sb.RaPostExtMs / std::max(Sb.TotalMs, 0.01),
          Sb.PostChkMs, 100.0 * Sb.PostChkMs / std::max(Sb.TotalMs, 0.01),
          Sb.IrSetupMs, 100.0 * Sb.IrSetupMs / std::max(Sb.TotalMs, 0.01),
          Sb.IrBlkPreMs, 100.0 * Sb.IrBlkPreMs / std::max(Sb.TotalMs, 0.01),
          Sb.IrEmitMs, 100.0 * Sb.IrEmitMs / std::max(Sb.TotalMs, 0.01),
          Sb.FinalizeMs, 100.0 * Sb.FinalizeMs / std::max(Sb.TotalMs, 0.01),
          Sb.BlkHdrMs, Sb.OpLoopMs, Sb.EpilogueMs, Sb.HelpersMs, Sb.FinishMs);
      std::printf(
          "[PASS] Z2 W581 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=emit_block_op_dest_class_and_meta op_loop_ms=%.2f ir_emit_ms=%.2f z3_w493_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.OpLoopMs, Sb.IrEmitMs);
      std::printf(
          "[PASS] Z2 W580 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=op_loop_span_barrier_and_tls_skip op_loop_ms=%.2f ir_emit_ms=%.2f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.OpLoopMs, Sb.IrEmitMs);
      std::printf(
          "[PASS] Z2 W579 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=alg_walk1_single_const_probe alg_ms=%.2f wasm_passes_ms=%.2f h3_w525_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassAlgMs, Sb.WasmPassesMs);
      std::printf(
          "[PASS] Z2 W578 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=deadflagalu_prefix_skip_and_me_tls deadflagalu_ms=%.2f memeff_ms=%.2f h3_w524_folded=1 z3_w491_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassDeadFlagAluMs, Sb.PassMemEffMs);
      std::printf(
          "[PASS] Z2 W577 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=flagsel_single_tls flagsel_ms=%.2f wasm_passes_ms=%.2f "
          "ext_fex_decode_ms=%.2f ra_post_ms=%.2f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassFlagSelMs, Sb.WasmPassesMs,
          Sb.DecodeExtMs, Sb.RaPostExtMs);
      std::printf(
          "[PASS] Z2 W576 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=localctx_special_skip localctx_ms=%.2f wasm_passes_ms=%.2f z3_w489_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassLocalCtxMs, Sb.WasmPassesMs);
      std::printf(
          "[PASS] Z2 W575 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=alg_gate_walk2_walk4 alg_ms=%.2f wasm_passes_ms=%.2f z3_w488_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassAlgMs, Sb.WasmPassesMs);
      std::printf(
          "[PASS] Z2 W574 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=op_loop_hoist_and_store_zext op_loop_ms=%.2f ir_emit_ms=%.2f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.OpLoopMs, Sb.IrEmitMs);
      std::printf(
          "[PASS] Z2 W573 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=deadflag_hoist_deferred deadflag_rmw_ms=%.2f ir_blkpre_ms=%.2f z3_w487_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.DeadFlagRmwMs, Sb.IrBlkPreMs);
      std::printf(
          "[PASS] Z2 W572 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=allops_scalar_and_fused_dirty_clear allops_ms=%.2f ir_setup_ms=%.2f h3_w522_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.AllOpsMs, Sb.IrSetupMs);
      std::printf(
          "[PASS] Z2 W571 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=lazy_elide_ext_load liveafter_ext_ms=%.2f h3_w521_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.LiveAfterExtMs);
      std::printf(
          "[PASS] Z2 W570 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=lazy_deadflag_rmw deadflag_rmw_ms=%.2f z3_w486_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.DeadFlagRmwMs);
      std::printf(
          "[PASS] Z2 W569 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=fused_mru_hints_and_huff_abba5 fn_pro_ms=%.2f mru_plans_ms=%.2f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.FnProMs, Sb.MruPlansMs);
      std::printf(
          "[PASS] Z2 W568 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=lazy_mru_opt_tables mru_plans_ms=%.2f defcond_ms=%.2f h3_w520_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.MruPlansMs, Sb.DefCondMs);
      std::printf(
          "[PASS] Z2 W567 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=csr_rev_succs cfg_scc_ms=%.2f z3_w485_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.CfgSccMs);
      // W565 baseline (920283af9, CI 52430915692):
      // SB32: cfg_scc_locals=0.32ms (W561 baseline; mru_plans+allops_scan=2.50ms)
      std::printf(
          "[PASS] Z2 W566 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=csr_forward_succs cfg_scc_ms=%.2f z3_w484_folded=1 h3_w519_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.CfgSccMs);
      // W564 baseline (f8ae30119, CI 52429373479):
      // SB32: allops_scan=0.86ms (W561 baseline; mru_plans=1.66ms)
      std::printf(
          "[PASS] Z2 W565 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=allops_scan_resize allops_ms=%.2f h3_w517_518_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.AllOpsMs);
      // W563 baseline (a3f2e198f, CI 52426051264):
      // SB32: flagslive+tempgpr normalized against mru_plans+allops_scan.
      std::printf(
          "[PASS] Z2 W564 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=liveout_resize flagslive_ms=%.2f tempgpr_ms=%.2f z3_w483_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.FlagsLiveMs, Sb.TempGprMs);
      // W562 baseline (be02e29c7, CI 52424801786):
      // SB32: ir_emit=5.23ms (reverted Buffer.h), alg=0.64ms, untouched mru_plans+allops_scan=1.66+0.84=2.50ms
      const double W563Ratio = Sb.PassAlgMs / std::max(Sb.MruPlansMs + Sb.AllOpsMs, 0.01);
      const double W563RefRatio = 0.64 / 2.50;
      const double W563NormPct = 100.0 * (W563Ratio - W563RefRatio) / W563RefRatio;
      std::printf(
          "[PASS] Z2 W563 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=alg_and_revert_buffer before_alg_ms=0.64 after_alg_ms=%.2f "
          "alg_norm_pct=%.1f buffer_h_reverted=1 z3_w482_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassAlgMs, W563NormPct);
      // W561 baseline (55a24294f, CI 52422122075):
      // SB32: finalize+emit_fin=0.45+0.21=0.66ms, ir_emit=4.84ms, untouched mru_plans+allops_scan=1.66+0.84=2.50ms
      const double W562FinMs = Sb.FinalizeMs + Sb.FinishMs;
      const double W562Ratio = W562FinMs / std::max(Sb.MruPlansMs + Sb.AllOpsMs, 0.01);
      const double W562RefRatio = 0.66 / 2.50;
      const double W562NormPct = 100.0 * (W562Ratio - W562RefRatio) / W562RefRatio;
      std::printf(
          "[PASS] Z2 W562 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=codebuffer_finalize_uleb before_ms=0.66 after_ms=%.2f "
          "split=fin:%.2f+efin:%.2f norm_pct=%.1f z3_w481_folded=1 h3_w515_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          W562FinMs, Sb.FinalizeMs, Sb.FinishMs, W562NormPct);
      std::printf(
          "[PASS] Z2 W561 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=op_loop_finish_rawfast z3_w480_folded=1\n",
          Ok276, Exact276, Funcs.size());
      // W559 baseline (513cb9059, CI 52419023179):
      // SB32: flagsel+localctx+memeff=0.38+0.36+0.26=1.00ms, untouched mru_plans+allops_scan=2.13+1.20=3.33ms
      const double W560SumMs = Sb.PassFlagSelMs + Sb.PassLocalCtxMs + Sb.PassMemEffMs;
      const double W560Ratio = W560SumMs / std::max(Sb.MruPlansMs + Sb.AllOpsMs, 0.01);
      const double W560RefRatio = 1.00 / 3.33;
      const double W560NormPct = 100.0 * (W560Ratio - W560RefRatio) / W560RefRatio;
      std::printf(
          "[PASS] Z2 W560 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=flagsel_localctx_memeff before_ms=1.00 after_ms=%.2f "
          "split=fs:%.2f+lc:%.2f+me:%.2f norm_pct=%.1f z3_w479_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          W560SumMs, Sb.PassFlagSelMs, Sb.PassLocalCtxMs, Sb.PassMemEffMs, W560NormPct);
      std::printf(
          "[PASS] Z2 W559 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=compile_region_glue z3_w478_folded=1 h3_w514_folded=1\n",
          Ok276, Exact276, Funcs.size());
      // Z2 W558: Sub-profile ra_post (External/FEX) + ir_blkpre (wafex-owned deadflag_rmw + liveafter_ext).
      const double W558BlkPreOtherMs = std::max(0.0, Sb.IrBlkPreMs - (Sb.DeadFlagRmwMs + Sb.LiveAfterExtMs));
      std::printf(
          "[AUDIT-W558-RAPOST-BLKPRE] ra_post_ext_ms=%.2f(%.1f%%) ir_blkpre_ms=%.2f(%.1f%%) "
          "deadflag_rmw=%.2f liveafter_ext=%.2f other=%.2f\n",
          Sb.RaPostExtMs, 100.0 * Sb.RaPostExtMs / std::max(Sb.TotalMs, 0.01),
          Sb.IrBlkPreMs, 100.0 * Sb.IrBlkPreMs / std::max(Sb.TotalMs, 0.01),
          Sb.DeadFlagRmwMs, Sb.LiveAfterExtMs, W558BlkPreOtherMs);
      // W557 baseline (b92bb5072, CI 52416590219):
      // SB32: ir_blkpre=1.24ms, untouched mru_plans+allops_scan=1.64+0.93=2.57ms
      const double W558Ratio = Sb.IrBlkPreMs / std::max(Sb.MruPlansMs + Sb.AllOpsMs, 0.01);
      const double W558RefRatio = 1.24 / 2.57;
      const double W558NormPct = 100.0 * (W558Ratio - W558RefRatio) / W558RefRatio;
      std::printf(
          "[PASS] Z2 W558 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=ir_blkpre before_ms=1.24 after_ms=%.2f norm_pct=%.1f h3_w513_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.IrBlkPreMs, W558NormPct);
      // Z2 W557: Break down wasm_passes + ra_post on REAL_ELF_ALL276.
      const double W557OtherPassesMs = std::max(
          0.0, Sb.WasmPassesMs - (Sb.PassAlgMs + Sb.PassDeadFlagAluMs + Sb.PassLocalCtxMs + Sb.PassFlagSelMs + Sb.PassMemEffMs));
      std::printf(
          "[AUDIT-W557-PASSES-SPLIT] wasm_passes_ms=%.2f(%.1f%%) ra_post_ms=%.2f(%.1f%%) "
          "alg=%.2f deadflagalu=%.2f localctx=%.2f flagsel=%.2f memeff=%.2f other=%.2f\n",
          Sb.WasmPassesMs, 100.0 * Sb.WasmPassesMs / std::max(Sb.TotalMs, 0.01),
          Sb.RaPostExtMs, 100.0 * Sb.RaPostExtMs / std::max(Sb.TotalMs, 0.01),
          Sb.PassAlgMs, Sb.PassDeadFlagAluMs, Sb.PassLocalCtxMs, Sb.PassFlagSelMs, Sb.PassMemEffMs, W557OtherPassesMs);
      // W556 baseline (51536af3c, CI 52415522659):
      // SB32: deadflagalu=0.50ms, untouched mru_plans+allops_scan=1.74+0.99=2.73ms
      const double W557Ratio = Sb.PassDeadFlagAluMs / std::max(Sb.MruPlansMs + Sb.AllOpsMs, 0.01);
      const double W557RefRatio = 0.50 / 2.73;
      const double W557NormPct = 100.0 * (W557Ratio - W557RefRatio) / W557RefRatio;
      std::printf(
          "[PASS] Z2 W557 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=deadflagalu before_ms=0.50 after_ms=%.2f norm_pct=%.1f z3_w477_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassDeadFlagAluMs, W557NormPct);
      // Z2 W556: Dissect ir_setup + setup (24.6% of sb_total_ms in W555) including MB64 cached setup.
      const double W556MruSubMs = Sb.FnProMs + Sb.FlagsLiveMs + Sb.DefCondMs + Sb.TempGprMs;
      const double W556MruTailMs = std::max(0.0, Sb.MruPlansMs - W556MruSubMs);
      const double W556IrSetupPlusSetupMs = Sb.IrSetupMs + Sb.SetupMs;
      std::printf(
          "[AUDIT-W556-SETUP-SPLIT] sb_setup_ms=%.2f mb_setup_ms=%.2f sb_ir_setup_ms=%.2f "
          "ir_setup_plus_setup_ms=%.2f(%.1f%%) blocks_reorder=%.2f allops_scan=%.2f "
          "cfg_scc_locals=%.2f mru_plans=%.2f(fn_pro=%.2f[defuse=%.2f+budget=%.2f+rest=%.2f]"
          "+flagslive=%.2f+defcond=%.2f+tempgpr=%.2f+mru_tail=%.2f)\n",
          Sb.SetupMs, Mb.SetupMs, Sb.IrSetupMs, W556IrSetupPlusSetupMs,
          100.0 * W556IrSetupPlusSetupMs / std::max(Sb.TotalMs, 0.01),
          Sb.BlocksReorderMs, Sb.AllOpsMs, Sb.CfgSccMs, Sb.MruPlansMs,
          Sb.FnProMs, Sb.DefUseMs, Sb.BudgetEmitMs, Sb.RestoreMs,
          Sb.FlagsLiveMs, Sb.DefCondMs, Sb.TempGprMs, W556MruTailMs);
      // W555 baseline (63653e913, CI 52414453236):
      // SB32: ir_setup+setup=4.94+2.90=7.84ms, untouched ra_post+ext_fex_decode=2.09+5.88=7.97ms
      const double W556Ratio = W556IrSetupPlusSetupMs / std::max(Sb.RaPostExtMs + Sb.DecodeExtMs, 0.01);
      const double W556RefRatio = 7.84 / 7.97;
      const double W556NormPct = 100.0 * (W556Ratio - W556RefRatio) / W556RefRatio;
      std::printf(
          "[PASS] Z2 W556 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=ir_setup_plus_setup before_ms=7.84 after_ms=%.2f norm_pct=%.1f z3_w476_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          W556IrSetupPlusSetupMs, W556NormPct);
      // W554 baseline (ca87dbc55, CI 52412258899):
      // SB32: alg=0.64ms, untouched mru_plans+deadflag_rmw=1.64+0.70=2.34ms
      const double W555Ratio = Sb.PassAlgMs / std::max(Sb.MruPlansMs + Sb.DeadFlagRmwMs, 0.01);
      const double W555RefRatio = 0.64 / 2.34;
      const double W555NormPct = 100.0 * (W555Ratio - W555RefRatio) / W555RefRatio;
      std::printf(
          "[PASS] Z2 W555 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=alg before_ms=0.64 after_ms=%.2f norm_pct=%.1f h3_w512_folded=1 z3_w475_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassAlgMs, W555NormPct);
      // W553 baseline (15c283d35, CI 52410874079):
      // SB32: epilogue=0.90ms, untouched mru_plans+deadflag_rmw=1.66+0.61=2.27ms
      const double W554Ratio = Sb.EpilogueMs / std::max(Sb.MruPlansMs + Sb.DeadFlagRmwMs, 0.01);
      const double W554RefRatio = 0.90 / 2.27;
      const double W554NormPct = 100.0 * (W554Ratio - W554RefRatio) / W554RefRatio;
      std::printf(
          "[PASS] Z2 W554 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=epilogue before_ms=0.90 after_ms=%.2f norm_pct=%.1f z3_w474_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.EpilogueMs, W554NormPct);
      std::printf(
          "[PASS] Z2 W553 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=op_loop before_ms=3.79 after_ms=%.2f norm_pct=%.1f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.OpLoopMs, W553NormPct);
      std::printf(
          "[PASS] Z2 W552 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=allops_scan before_ms=0.89 after_ms=%.2f norm_pct=%.1f z3_w473_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.AllOpsMs, W552NormPct);
      std::printf(
          "[PASS] Z2 W550 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=tempgpr before_ms=0.20 after_ms=%.2f norm_pct=%.1f z3_w470_w471_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.TempGprMs, W550NormPct);
      std::printf(
          "[PASS] Z2 W549 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=defuse before_ms=0.20 after_ms=%.2f norm_pct=%.1f z3_w469_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.DefUseMs, W549NormPct);
      std::printf(
          "[PASS] Z2 W548 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=flagslive before_ms=0.28 after_ms=%.2f norm_pct=%.1f h3_w511_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.FlagsLiveMs, W548NormPct);
      std::printf(
          "[PASS] Z2 W547 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=allops_scan before_ms=1.02 after_ms=%.2f norm_pct=%.1f z3_w468_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.AllOpsMs, W547NormPct);
      std::printf(
          "[PASS] Z2 W546 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=liveafter_ext before_ms=0.72 after_ms=%.2f norm_pct=%.1f h3_w509_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.LiveAfterExtMs, W546NormPct);
      std::printf(
          "[PASS] Z2 W545 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=cfg_scc_locals before_ms=0.51 after_ms=%.2f norm_pct=%.1f z3_w466_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.CfgSccMs, W545NormPct);
      std::printf(
          "[PASS] Z2 W544 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=fn_pro before_ms=0.91 after_ms=%.2f norm_pct=%.1f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.FnProMs, W544NormPct);
      std::printf(
          "[PASS] Z2 W543 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=op_loop_span_inv before_ms=3.63 after_ms=%.2f norm_pct=%.1f z3_w465_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.OpLoopMs, W543NormPct);
      std::printf(
          "[PASS] Z2 W542 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=deadflag_rmw before_ms=0.91 after_ms=%.2f norm_pct=%.1f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.DeadFlagRmwMs, W537NormPct);
      std::printf(
          "[PASS] Z2 W541 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=flagsel before_ms=0.35 after_ms=%.2f norm_pct=%.1f z3_w464_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassFlagSelMs, W541NormPct);
      std::printf(
          "[PASS] Z2 W540 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=localctx before_ms=0.46 after_ms=%.2f norm_pct=%.1f h3_w507_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassLocalCtxMs, W540NormPct);
      std::printf(
          "[PASS] Z2 W539 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=deadflagalu before_ms=0.70 after_ms=%.2f norm_pct=%.1f h3_w506_folded=1 z3_w462_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassDeadFlagAluMs, W539NormPct);
      std::printf(
          "[PASS] Z2 W538 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=alg_walk1 before_ms=1.09 after_ms=%.2f norm_pct=%.1f h3_w505_folded=1 z3_w461_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PassAlgMs, W538NormPct);
      std::printf(
          "[PASS] Z2 W537 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=deadflag_rmw before_ms=0.91 after_ms=%.2f norm_pct=%.1f h3_w503_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.DeadFlagRmwMs, W537NormPct);
      std::printf(
          "[PASS] Z2 W535 MruPlansOpt: funcs=%zu byte_exact=%zu/%zu "
          "sb_before_ms=1.32 sb_after_ms=%.2f sb_norm_pct=%.1f "
          "mb_before_ms=1.37 mb_after_ms=%.2f mb_norm_pct=%.1f h3_w500_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.MruPlansMs, W535SbNormPct, Mb.MruPlansMs, W535MbNormPct);
      std::printf(
          "[PASS] Z2 W534 Opt: funcs=%zu byte_exact=%zu/%zu "
          "target=allops_scan before_ms=1.30 after_ms=%.2f norm_pct=%.1f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.AllOpsMs, W534NormPct);
      std::printf(
          "[PASS] Z2 W533 RaEpiFinOpt: funcs=%zu byte_exact=%zu/%zu "
          "ra_epi_fin_before_ms=3.73 ra_epi_fin_after_ms=%.2f norm_pct=%.1f h3_w499_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.RaEpiFinMs, W533NormPct);
      std::printf(
          "[PASS] Z2 W532 SetupBlkPreOpt: funcs=%zu byte_exact=%zu/%zu "
          "sb_setup_blkpre_ms=%.2f sb_norm_pct=%.1f mb_setup_blkpre_ms=%.2f mb_norm_pct=%.1f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.SetupPlusBlkPreMs, W532SbNormPct, Mb.SetupPlusBlkPreMs, W532MbNormPct);
      std::printf(
          "[PASS] Z2 W531 PreRaOptAndFold: funcs=%zu byte_exact=%zu/%zu "
          "pre_ra_before_ms=4.88 pre_ra_after_ms=%.2f pre_ra_norm_pct=%.1f "
          "wasm_passes_norm_pct=%.1f total_norm_pct=%.1f h3_w497_folded=1 z3_w455_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.PreRaMs, W531PreNormPct, W531WasmNormPct, W531TotNormPct);
      std::printf(
          "[PASS] Z2 W530 ExitAndRegOpOpt: funcs=%zu byte_exact=%zu/%zu "
          "op_loop_before_ms=5.04 op_loop_after_ms=%.2f op_loop_norm_pct=%.1f "
          "mb_op_loop_norm_pct=%.1f total_norm_pct=%.1f h3_w495_folded=1\n",
          Ok276, Exact276, Funcs.size(),
          Sb.OpLoopMs, W530OpNormPct, W530MbOpNormPct, W530TotNormPct);
      std::printf(
          "[PASS] Z2 W529 OpLoopOpt: funcs=%zu byte_exact=%zu/%zu "
          "op_loop_before_ms=6.38 op_loop_after_ms=%.2f op_loop_norm_pct=%.1f "
          "mb_op_loop_after_ms=%.2f mb_op_loop_norm_pct=%.1f total_norm_pct=%.1f\n",
          Ok276, Exact276, Funcs.size(),
          Sb.OpLoopMs, SbOpNormPct, Mb.OpLoopMs, MbOpNormPct, SbTotNormPct);
      std::printf(
          "[PASS] Z2 W528 IrSetupOpt: funcs=%zu byte_exact=%zu/%zu "
          "sb_allops_mru=%.2f+%.2f=%.2fms sb_ref=%.2fms sb_ratio=%.3f(ref=%.3f) sb_norm_pct=%.1f "
          "mb_allops_mru=%.2f+%.2f=%.2fms mb_ref=%.2fms mb_ratio=%.3f(ref=%.3f) mb_norm_pct=%.1f\n",
          Sb.Funcs, Sb.Exact, Sb.Funcs,
          Sb.AllOpsMs, Sb.MruPlansMs, Sb.AllOpsMs + Sb.MruPlansMs, Sb.RefUntouchedMs, SbPairRatio, SbRefPairRatio, SbNormDeltaPct,
          Mb.AllOpsMs, Mb.MruPlansMs, Mb.AllOpsMs + Mb.MruPlansMs, Mb.RefUntouchedMs, MbPairRatio, MbRefPairRatio, MbNormDeltaPct);
      const double DeltaPct = 100.0 * (Sb.TotalMs - RefSbMs) / RefSbMs;
      const double MbDeltaPct = 100.0 * (Mb.TotalMs - RefMbMs) / RefMbMs;
      std::printf(
          "[PASS] Z2 W527 RealElfJitProfileAndOpt: funcs=%zu byte_exact=%zu/%zu "
          "total_before_ms=%.2f total_after_ms=%.2f delta_pct=%.1f mb_before_ms=%.2f mb_after_ms=%.2f mb_delta_pct=%.1f "
          "top_phase=pre_ra+alg_5to1\n",
          Sb.Funcs, Sb.Exact, Sb.Funcs, RefSbMs, Sb.TotalMs, DeltaPct, RefMbMs, Mb.TotalMs, MbDeltaPct);
      std::fflush(stdout);
      ::_exit(0);
    }
    CHECK(ElfPid > 0);
    int ElfStatus = 0;
    CHECK(::waitpid(ElfPid, &ElfStatus, 0) == ElfPid);
    if (!(WIFEXITED(ElfStatus) && WEXITSTATUS(ElfStatus) == 0)) {
      std::fprintf(stderr, "REAL_ELF_CHILD_STATUS exited=%d code=%d signaled=%d sig=%d\n",
                   WIFEXITED(ElfStatus) ? 1 : 0,
                   WIFEXITED(ElfStatus) ? WEXITSTATUS(ElfStatus) : -1,
                   WIFSIGNALED(ElfStatus) ? 1 : 0,
                   WIFSIGNALED(ElfStatus) ? WTERMSIG(ElfStatus) : -1);
    }
    CHECK(WIFEXITED(ElfStatus) && WEXITSTATUS(ElfStatus) == 0);
  }

  std::puts("PASS [Z2_W487_PRERA_CIR3_E2E] hits=6 declines=4 reuse=1 common_frontend=1 budget_32_to_64=1");
  return 0;
}
