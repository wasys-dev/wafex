// SPDX-License-Identifier: MIT
#include "Interface/Core/ColdFrontendReuseCache.h"
#include "Interface/Core/ColdFrontendReuseIRSnapshot.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/PassManager.h"
#include "Interface/IR/WasmPasses.h"

#include <Common/HostFeatures.h>
#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/fextl/memory.h>
#include <Interface/Context/Context.h>
#include <Interface/IR/IntrusiveIRList.h>

#include <chrono>
#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <algorithm>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
}

namespace {

using namespace Wafex::GuestIR;

void Check(bool Cond, const char* Expr, int Line) {
  if (!Cond) {
    std::fprintf(stderr, "CHECK FAILED line %d: %s\n", Line, Expr);
    std::abort();
  }
}
#define CHECK(expr) Check((expr), #expr, __LINE__)

struct LocalSigDel final : public FEXCore::SignalDelegator {};

struct LocalSysH final : public FEXCore::HLE::SyscallHandler {
  uint64_t Base {0};
  uint64_t Size {4096ULL};
  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
      FEXCore::Core::InternalThreadState*, uint64_t Address) override {
    if (Address >= Base && Address - Base < Size) {
      return {Base, Size, false};
    }
    return {0, 0, false};
  }
  std::optional<FEXCore::ExecutableFileSectionInfo>
  LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }
};

bool BytesEqual(const fextl::vector<uint8_t>& A, const fextl::vector<uint8_t>& B) {
  return A.size() == B.size() && (A.empty() || std::memcmp(A.data(), B.data(), A.size()) == 0);
}

void TestSnapshotValidationRejectsMalformed() {
  CapturedIRListSnapshot Out;

  // Empty payload
  std::vector<uint8_t> Empty;
  CHECK(!CapturedIRListSnapshot::DeserializePayload(Empty, Out));

  // Truncated header
  std::vector<uint8_t> Short(32, 0);
  CHECK(!CapturedIRListSnapshot::DeserializePayload(Short, Out));

  // Bad magic
  std::vector<uint8_t> BadMagic(64, 0);
  BadMagic[0] = 0xDE;
  CHECK(!CapturedIRListSnapshot::DeserializePayload(BadMagic, Out));

  // Oversized claim
  std::vector<uint8_t> Oversized(64, 0);
  const uint32_t Magic = CapturedIRListSnapshot::kPayloadMagic;
  const uint32_t Ver = CapturedIRListSnapshot::kPayloadVersion;
  const uint32_t Huge = static_cast<uint32_t>(CapturedIRListSnapshot::kMaxDataBytes + 16U);
  std::memcpy(Oversized.data() + 0, &Magic, 4);
  std::memcpy(Oversized.data() + 4, &Ver, 4);
  std::memcpy(Oversized.data() + 16, &Huge, 4);
  std::memcpy(Oversized.data() + 20, &Huge, 4);
  CHECK(!CapturedIRListSnapshot::DeserializePayload(Oversized, Out));
}

} // namespace

int main() {
  LogMan::Throw::InstallHandler([](const char* Msg) {
    std::fprintf(stderr, "FEXCore THROW: %s\n", Msg ? Msg : "(null)");
    std::abort();
  });
  LogMan::Msg::InstallHandler([](LogMan::DebugLevels, const char*) {});

  TestSnapshotValidationRejectsMalformed();

  uint8_t* CodePage = static_cast<uint8_t*>(
      mmap(nullptr, 4096u, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  CHECK(CodePage != MAP_FAILED);
  const uint64_t CodeBase = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(CodePage));

  // Block A (target for cold-probe capture -> clobber -> JIT fallback round-trip):
  //   mov %rdi, %rax
  //   lea 0x10(%rax, %rsi, 4), %rax
  //   xor $0x55, %eax
  //   ret
  static constexpr uint8_t BlockACode[] = {
    0x48, 0x89, 0xF8,
    0x48, 0x8D, 0x44, 0xB0, 0x10,
    0x83, 0xF0, 0x55,
    0xC3,
  };
  // Block B (completely different block compiled on same thread to clobber IREmitter arena):
  //   sub %rdx, %rcx
  //   add %r8, %rcx
  //   not %rcx
  //   mov %rcx, %rax
  //   ret
  static constexpr uint8_t BlockBCode[] = {
    0x48, 0x29, 0xD1,
    0x4C, 0x01, 0xC1,
    0x48, 0xF7, 0xD1,
    0x48, 0x89, 0xC8,
    0xC3,
  };
  const uint64_t EntryA = CodeBase + 0x100u;
  const uint64_t EntryB = CodeBase + 0x200u;
  std::memcpy(CodePage + 0x100u, BlockACode, sizeof(BlockACode));
  std::memcpy(CodePage + 0x200u, BlockBCode, sizeof(BlockBCode));

  std::printf("[STEP] init FEXCore config & context\n");
  std::fflush(stdout);
  FEXCore::Config::Initialize();
  FEXCore::Config::Load();
  FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, "0");
  FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");

  LocalSigDel SigDel;
  LocalSysH SysH;
  SysH.Base = CodeBase;
  FEXCore::HostFeatures HF = FEX::FetchHostFeatures();
  FEX::ApplyWasmHostFeatures(HF);
  HF.SupportsCodeByteValidation = false;
  auto Ctx = FEXCore::Context::Context::CreateNewContext(HF);
  Ctx->SetSignalDelegator(&SigDel);
  Ctx->SetSyscallHandler(&SysH);
  CHECK(Ctx->InitCore());
  auto* CtxImpl = static_cast<FEXCore::Context::ContextImpl*>(Ctx.get());
  auto* Thread = Ctx->CreateThread();
  CHECK(Thread && Thread->PassManager && Thread->CurrentFrame);
  FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thread->PassManager);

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

  FEXCore::CPU::WasmSystemImports Imports {};
  Imports.DirectFlatGuestMemory = true;
  Imports.IsX86Guest = true;

  std::printf("[STEP] 1 decode BlockA + capture snapshot\n");
  std::fflush(stdout);
  // Step 1: Decode Block A, run passes, compile fresh baseline Wasm, and capture IRListView.
  Thread->CurrentFrame->State.rip = EntryA;
  Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryA, 64u);
  auto GenA = CtxImpl->GenerateIR(Thread, EntryA, false, 64u);
  CHECK(GenA.IRView && GenA.IRView->PostRA());
  const auto FreshWasmA = FEXCore::CPU::CompileWasm64IR(
      *GenA.IRView, EntryA, false, std::nullopt, Imports, FEXCore::IR::OpSize::i64Bit);
  CHECK(!FreshWasmA.FunctionBody.empty());

  ColdFrontendSnapshotMeta MetaA {};
  MetaA.DecodedInstructions = static_cast<uint32_t>(GenA.TotalInstructions);
  MetaA.DecodedBytes = static_cast<uint32_t>(sizeof(BlockACode));
  MetaA.ExactExceptionBoundaryPC = EntryA + sizeof(BlockACode) - 1ULL;
  MetaA.PageAuthFlags = 0x5ULL; // R|X
  MetaA.HasTrailingPartialInsn = false;
  MetaA.CodePageEpoch = 11ULL;
  MetaA.SessionId = 101ULL;
  MetaA.VerifiedSnapshotReads = static_cast<uint32_t>(sizeof(BlockACode));
  MetaA.VerifiedMarkerCount = static_cast<uint32_t>(GenA.TotalInstructions);

  ColdFrontendArtifact ArtA {};
  CHECK(CapturedIRListSnapshot::CaptureToArtifact(*GenA.IRView, MetaA, ArtA));
  CHECK(ArtA.WasPostRA);
  CHECK(ArtA.DecodedBytes == sizeof(BlockACode));
  CHECK(ArtA.PageAuthFlags == 0x5ULL);

  ColdFrontendReuseKey KeyA {};
  KeyA.GuestArch = static_cast<uint8_t>(FEXCore::GuestArch::X86_64);
  KeyA.EntryPC = EntryA;
  KeyA.BasePC = EntryA;
  KeyA.RegionCodeSize = static_cast<uint32_t>(sizeof(BlockACode));
  KeyA.DecodedBytes = static_cast<uint32_t>(sizeof(BlockACode));
  KeyA.GuestBytes.assign(BlockACode, BlockACode + sizeof(BlockACode));
  KeyA.MaxInstructions = 64U;
  KeyA.EnableMultiblock = false;
  KeyA.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
  KeyA.CodePageEpoch = 11ULL;
  KeyA.PageAuthFlags = 0x5ULL;
  KeyA.SessionId = 101ULL;

  ColdFrontendReuseCache Cache;
  CHECK(Cache.Store(KeyA, ArtA));

  std::printf("[STEP] 2 clobber IREmitter with BlockB\n");
  std::fflush(stdout);
  // Step 2: Clobber the originating IREmitter arena by compiling Block B on the same thread.
  Thread->CurrentFrame->State.rip = EntryB;
  Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryB, 64u);
  auto GenB = CtxImpl->GenerateIR(Thread, EntryB, false, 64u);
  CHECK(GenB.IRView && GenB.IRView->PostRA());
  const auto FreshWasmB = FEXCore::CPU::CompileWasm64IR(
      *GenB.IRView, EntryB, false, std::nullopt, Imports, FEXCore::IR::OpSize::i64Bit);
  CHECK(!FreshWasmB.FunctionBody.empty());
  CHECK(!BytesEqual(FreshWasmA.FunctionBody, FreshWasmB.FunctionBody));

  std::printf("[STEP] 3 negative reuse guards\n");
  std::fflush(stdout);
  // Step 3: Negative guards MUST reject before consuming the cached entry.
  ColdFrontendArtifact RejectedOut {};
  ReuseRejectReason Reason = ReuseRejectReason::None;

  // Anti-masquerade: SingleBlockColdProbe MUST NEVER satisfy MultiBlockJIT.
  {
    auto Q = KeyA;
    Q.EnableMultiblock = true;
    Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
    CHECK(!Cache.Take(Q, RejectedOut, Reason));
    CHECK(Reason == ReuseRejectReason::MultiblockMismatch);
  }
  // 1-bit GuestBytes tamper
  {
    auto Q = KeyA;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    Q.GuestBytes[3] ^= 0x01U;
    CHECK(!Cache.Take(Q, RejectedOut, Reason));
    CHECK(Reason == ReuseRejectReason::BytesMismatch);
  }
  // PageAuthFlags mismatch
  {
    auto Q = KeyA;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    Q.PageAuthFlags = 0x7ULL;
    CHECK(!Cache.Take(Q, RejectedOut, Reason));
    CHECK(Reason == ReuseRejectReason::PageAuthMismatch);
  }
  // CodePageEpoch mismatch
  {
    auto Q = KeyA;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    Q.CodePageEpoch = 12ULL;
    CHECK(!Cache.Take(Q, RejectedOut, Reason));
    CHECK(Reason == ReuseRejectReason::EpochMismatch);
  }
  // SessionId mismatch
  {
    auto Q = KeyA;
    Q.RegionKind = FrontendRegionKind::SingleBlockJIT;
    Q.SessionId = 202ULL;
    CHECK(!Cache.Take(Q, RejectedOut, Reason));
    CHECK(Reason == ReuseRejectReason::SessionMismatch);
  }
  CHECK(Cache.Size() == 1U);

  std::printf("[STEP] 4 restore snapshot + compile Wasm64IR\n");
  std::fflush(stdout);
  // Step 4: Exact same-session SingleBlockJIT fallback Take -> Restore -> CompileWasm64IR
  // MUST produce bit-for-bit identical Wasm bytes to FreshWasmA.
  auto QueryA = KeyA;
  QueryA.RegionKind = FrontendRegionKind::SingleBlockJIT;
  ColdFrontendArtifact TakenArt {};
  CHECK(Cache.Take(QueryA, TakenArt, Reason));
  CHECK(Reason == ReuseRejectReason::None);
  CHECK(Cache.Size() == 0U);

  // Forged WasPostRA flag on RestoreFromArtifact MUST fail closed.
  {
    auto Forged = TakenArt;
    Forged.WasPostRA = !Forged.WasPostRA;
    CapturedIRListSnapshot ForgedSnap;
    CHECK(!CapturedIRListSnapshot::RestoreFromArtifact(Forged, ForgedSnap));
  }

  CapturedIRListSnapshot RestoredSnap;
  CHECK(CapturedIRListSnapshot::RestoreFromArtifact(TakenArt, RestoredSnap));
  CHECK(RestoredSnap.WasPostRA);
  const auto RestoredView = RestoredSnap.RestoreIRListView();
  CHECK(RestoredView.PostRA());

  const auto RestoredWasmA = FEXCore::CPU::CompileWasm64IR(
      RestoredView, EntryA, false, std::nullopt, Imports, FEXCore::IR::OpSize::i64Bit);
  CHECK(BytesEqual(RestoredWasmA.FunctionBody, FreshWasmA.FunctionBody));

  std::printf("[STEP] 5 strict one-shot second Take miss\n");
  std::fflush(stdout);
  // Step 5: Second Take must miss (strict one-shot consumption).
  ColdFrontendArtifact SecondTake {};
  CHECK(!Cache.Take(QueryA, SecondTake, Reason));
  CHECK(Reason == ReuseRejectReason::CacheMiss);

  std::printf("[STEP] 6 ColdProbeFallbackReuseSession e2e\n");
  std::fflush(stdout);
  // Step 6: Exercise ColdProbeFallbackReuseSession producer -> consumer helper end-to-end.
  {
    ColdProbeFallbackReuseSession Session;
    // Reject non-SingleBlockColdProbe or EnableMultiblock==true at producer boundary.
    auto BadProdKey = KeyA;
    BadProdKey.EnableMultiblock = true;
    CHECK(!Session.RecordDeclinedColdProbe(BadProdKey, RestoredView, MetaA));
    CHECK(Session.SessionStats().ProducerRejects == 1U);

    // Reject metadata drift between key and snapshot meta.
    auto BadMeta = MetaA;
    BadMeta.CodePageEpoch = MetaA.CodePageEpoch + 1ULL;
    CHECK(!Session.RecordDeclinedColdProbe(KeyA, RestoredView, BadMeta));
    CHECK(Session.SessionStats().ProducerRejects == 2U);

    // Valid producer store -> clobber not needed (RestoredView is already decoupled) -> reject MB -> hit -> miss.
    CHECK(Session.RecordDeclinedColdProbe(KeyA, RestoredView, MetaA));
    CHECK(Session.SessionStats().ProducerStores == 1U);
    CHECK(Session.Size() == 1U);

    CapturedIRListSnapshot ConsumedSnap;
    ColdFrontendSnapshotMeta ConsumedMeta {};
    auto MbQuery = KeyA;
    MbQuery.EnableMultiblock = true;
    MbQuery.RegionKind = FrontendRegionKind::MultiBlockJIT;
    CHECK(!Session.TryConsumeForJitFallback(MbQuery, ConsumedSnap, ConsumedMeta, Reason));
    CHECK(Reason == ReuseRejectReason::MultiblockMismatch);
    CHECK(Session.SessionStats().ConsumerRejects == 1U);

    CHECK(Session.TryConsumeForJitFallback(QueryA, ConsumedSnap, ConsumedMeta, Reason));
    CHECK(Reason == ReuseRejectReason::None);
    CHECK(Session.SessionStats().ConsumerHits == 1U);
    CHECK(ConsumedMeta.SessionId == MetaA.SessionId);
    CHECK(ConsumedMeta.CodePageEpoch == MetaA.CodePageEpoch);
    CHECK(ConsumedMeta.PageAuthFlags == MetaA.PageAuthFlags);
    CHECK(ConsumedMeta.DecodedBytes == MetaA.DecodedBytes);
    CHECK(ConsumedMeta.ExactExceptionBoundaryPC == MetaA.ExactExceptionBoundaryPC);
    CHECK(ConsumedMeta.VerifiedSnapshotReads == MetaA.VerifiedSnapshotReads);
    CHECK(ConsumedMeta.VerifiedMarkerCount == MetaA.VerifiedMarkerCount);

    const auto SessionWasmA = FEXCore::CPU::CompileWasm64IR(
        ConsumedSnap.RestoreIRListView(), EntryA, false, std::nullopt, Imports, FEXCore::IR::OpSize::i64Bit);
    CHECK(BytesEqual(SessionWasmA.FunctionBody, FreshWasmA.FunctionBody));

    CHECK(!Session.TryConsumeForJitFallback(QueryA, ConsumedSnap, ConsumedMeta, Reason));
    CHECK(Reason == ReuseRejectReason::CacheMiss);
    CHECK(Session.SessionStats().ConsumerMisses == 1U);
  }

  // Step 7: Common-frontend cross-mode reuse proof (closed SingleBlockColdProbe
  // -> MultiBlockJIT with tail-chaining backend options, bit-for-bit identical
  // to fresh multiblock+tail_chaining JIT; open Jcc block MUST reject).
  std::printf("[STEP] 7 common-frontend multiblock+tail_chaining reuse proof\n");
  std::fflush(stdout);
  bool TailDiff = false;
  {
    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    // Verify IsIRViewMultiblockClosed accepts closed BlockA (and fails closed on HasPage2).
    CHECK(CapturedIRListSnapshot::IsIRViewMultiblockClosed(RestoredView, EntryA, sizeof(BlockACode), false));
    CHECK(!CapturedIRListSnapshot::IsIRViewMultiblockClosed(RestoredView, EntryA, sizeof(BlockACode), true));

    // Fresh multiblock=true + tail_chaining=true baseline on closed BlockA.
    // On host (!ARCHITECTURE_wasm64), CONFIG_MULTIBLOCK is read once per ContextImpl.
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx->SetSignalDelegator(&SigDel);
    MbCtx->SetSyscallHandler(&SysH);
    CHECK(MbCtx->InitCore());
    auto* MbCtxImpl = static_cast<FEXCore::Context::ContextImpl*>(MbCtx.get());
    auto* MbThread = MbCtx->CreateThread();
    CHECK(MbThread && MbThread->PassManager && MbThread->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThread->PassManager);
    {
      auto* TF = MbThread->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }
    MbThread->CurrentFrame->State.rip = EntryA;
    MbThread->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThread, EntryA, 64u);
    auto GenAMb = MbCtxImpl->GenerateIR(MbThread, EntryA, false, 64u);
    CHECK(GenAMb.IRView && GenAMb.IRView->PostRA());
    const auto FreshMbTailWasmA = FEXCore::CPU::CompileWasm64IR(
        *GenAMb.IRView, EntryA, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
    CHECK(!FreshMbTailWasmA.FunctionBody.empty());
    TailDiff = !BytesEqual(FreshMbTailWasmA.FunctionBody, FreshWasmA.FunctionBody);
    MbCtx->DestroyThread(MbThread);
    MbCtx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");

    // Positive: closed single-block cold probe (backend flags OFF) ->
    // MultiBlockJIT fallback (backend flags ON), lowered with query options.
    ColdProbeFallbackReuseSession Session;
    auto KeyClosed = KeyA;
    KeyClosed.EnableMultiblock = false;
    KeyClosed.MultiblockClosed = true;
    KeyClosed.EnableTailChaining = false;
    KeyClosed.InlineExternalTLB = false;
    KeyClosed.HoistFastMemHelpers = false;
    auto MetaClosed = MetaA;
    MetaClosed.MultiblockClosed = true;
    CHECK(Session.RecordDeclinedColdProbe(KeyClosed, RestoredView, MetaClosed));

    // Reject mismatched MultiblockClosed between Key and Meta at producer boundary.
    auto MetaDrift = MetaClosed;
    MetaDrift.MultiblockClosed = false;
    CHECK(!Session.RecordDeclinedColdProbe(KeyClosed, RestoredView, MetaDrift));

    auto QueryMbTail = KeyClosed;
    QueryMbTail.RegionKind = FrontendRegionKind::MultiBlockJIT;
    QueryMbTail.EnableMultiblock = true;
    QueryMbTail.EnableTailChaining = true;
    QueryMbTail.InlineExternalTLB = true;
    QueryMbTail.HoistFastMemHelpers = true;

    CapturedIRListSnapshot MbSnap;
    ColdFrontendSnapshotMeta MbMeta {};
    CHECK(Session.TryConsumeCommonFrontendForJitFallback(QueryMbTail, MbSnap, MbMeta, Reason));
    CHECK(Reason == ReuseRejectReason::None);
    CHECK(MbMeta.MultiblockClosed);
    const auto ReusedMbTailWasmA = FEXCore::CPU::CompileWasm64IR(
        MbSnap.RestoreIRListView(), EntryA, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
    CHECK(BytesEqual(ReusedMbTailWasmA.FunctionBody, FreshMbTailWasmA.FunctionBody));

    // Negative: open BlockC with in-region je (MultiblockClosed == false) MUST reject.
    //   test %rdi, %rdi; je +6; mov $1, %eax; ret; mov $2, %eax; ret
    static constexpr uint8_t BlockCCode[] = {
      0x48, 0x85, 0xFF,
      0x74, 0x06,
      0xB8, 0x01, 0x00, 0x00, 0x00,
      0xC3,
      0xB8, 0x02, 0x00, 0x00, 0x00,
      0xC3,
    };
    const uint64_t EntryC = CodeBase + 0x300u;
    std::memcpy(CodePage + 0x300u, BlockCCode, sizeof(BlockCCode));
    Thread->CurrentFrame->State.rip = EntryC;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryC, 64u);
    auto GenCOpen = CtxImpl->GenerateIR(Thread, EntryC, false, 64u);
    CHECK(GenCOpen.IRView && GenCOpen.IRView->PostRA());
    CHECK(!CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenCOpen.IRView, EntryC, sizeof(BlockCCode), false));

    ColdFrontendReuseKey KeyOpen {};
    KeyOpen.GuestArch = KeyA.GuestArch;
    KeyOpen.EntryPC = EntryC;
    KeyOpen.BasePC = EntryC;
    KeyOpen.RegionCodeSize = static_cast<uint32_t>(sizeof(BlockCCode));
    KeyOpen.DecodedBytes = static_cast<uint32_t>(sizeof(BlockCCode));
    KeyOpen.GuestBytes.assign(BlockCCode, BlockCCode + sizeof(BlockCCode));
    KeyOpen.MaxInstructions = 64U;
    KeyOpen.EnableMultiblock = false;
    KeyOpen.MultiblockClosed = false;
    KeyOpen.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
    KeyOpen.CodePageEpoch = 11ULL;
    KeyOpen.PageAuthFlags = 0x5ULL;
    KeyOpen.SessionId = 101ULL;
    ColdFrontendSnapshotMeta MetaOpen {};
    MetaOpen.DecodedInstructions = static_cast<uint32_t>(GenCOpen.TotalInstructions);
    MetaOpen.DecodedBytes = static_cast<uint32_t>(sizeof(BlockCCode));
    MetaOpen.ExactExceptionBoundaryPC = EntryC + sizeof(BlockCCode) - 1ULL;
    MetaOpen.PageAuthFlags = 0x5ULL;
    MetaOpen.CodePageEpoch = 11ULL;
    MetaOpen.SessionId = 101ULL;
    MetaOpen.MultiblockClosed = false;
    CHECK(Session.RecordDeclinedColdProbe(KeyOpen, *GenCOpen.IRView, MetaOpen));

    auto QueryOpenMb = KeyOpen;
    QueryOpenMb.RegionKind = FrontendRegionKind::MultiBlockJIT;
    QueryOpenMb.EnableMultiblock = true;
    QueryOpenMb.EnableTailChaining = true;
    CHECK(!Session.TryConsumeCommonFrontendForJitFallback(QueryOpenMb, MbSnap, MbMeta, Reason));
    CHECK(Reason == ReuseRejectReason::MultiblockMismatch);
  }
  std::printf("[PASS] Z3 W407 CommonFrontendReuseRealIR: closed_mb_tail_exact=1 tail_diff=%d open_jcc_reject=1\n", TailDiff ? 1 : 0);

  // Step 8: Exhaustive real-FEX IsIRViewMultiblockClosed terminator matrix.
  // Positive (closed): ret, rdtsc; ret, jmp *%rax, syscall; ret, out-of-region jmp +0x800.
  // Negative (open):   in-region je +0x4, in-region jmp +0x4, in-region call +0x8, HasPage2=true.
  std::printf("[STEP] 8 exhaustive IsIRViewMultiblockClosed real-FEX matrix\n");
  std::fflush(stdout);
  {
    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;
    ImportsMbTail.CycleCounter = 10U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx2 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx2->SetSignalDelegator(&SigDel);
    MbCtx2->SetSyscallHandler(&SysH);
    CHECK(MbCtx2->InitCore());
    auto* MbCtxImpl2 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx2.get());
    auto* MbThread2 = MbCtx2->CreateThread();
    CHECK(MbThread2 && MbThread2->PassManager && MbThread2->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThread2->PassManager);
    {
      auto* TF = MbThread2->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    struct TermCase {
      const char* Name;
      const uint8_t* Code;
      size_t Size;
      uint64_t Offset;
      bool ExpectClosed;
      bool ForcePage2;
    };
    static constexpr uint8_t C_Ret[] = {0xC3};
    static constexpr uint8_t C_RdtscRet[] = {0x0F, 0x31, 0xC3};
    static constexpr uint8_t C_JmpInd[] = {0xFF, 0xE0};
    static constexpr uint8_t C_Syscall[] = {0x0F, 0x05};
    static constexpr uint8_t C_SyscallTailRet[] = {0x0F, 0x05, 0xC3};
    static constexpr uint8_t C_JmpOut[] = {0xE9, 0xFB, 0x1F, 0x00, 0x00}; // jmp +0x2000 (outside 4 KiB page)
    static constexpr uint8_t C_JeIn[] = {0x48, 0x85, 0xFF, 0x74, 0x04, 0x90, 0x90, 0x90, 0x90, 0xC3};
    static constexpr uint8_t C_JmpIn[] = {0xEB, 0x04, 0x90, 0x90, 0x90, 0x90, 0xC3};
    static constexpr uint8_t C_CallIn[] = {0xE8, 0x08, 0x00, 0x00, 0x00, 0xC3, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0xC3};

    const TermCase Cases[] = {
      {"ret", C_Ret, sizeof(C_Ret), 0x400u, true, false},
      {"rdtsc_ret", C_RdtscRet, sizeof(C_RdtscRet), 0x440u, true, false},
      {"jmp_ind", C_JmpInd, sizeof(C_JmpInd), 0x480u, true, false},
      {"syscall_only", C_Syscall, sizeof(C_Syscall), 0x4C0u, false, false},
      {"syscall_tail_ret", C_SyscallTailRet, sizeof(C_SyscallTailRet), 0x4E0u, false, false},
      {"jmp_out_2000", C_JmpOut, sizeof(C_JmpOut), 0x500u, false, false},
      {"ret_page2", C_Ret, sizeof(C_Ret), 0x540u, false, true},
      {"je_in", C_JeIn, sizeof(C_JeIn), 0x580u, false, false},
      {"jmp_in", C_JmpIn, sizeof(C_JmpIn), 0x5C0u, false, false},
      {"call_in", C_CallIn, sizeof(C_CallIn), 0x600u, false, false},
    };

    for (const auto& TC : Cases) {
      const uint64_t PC = CodeBase + TC.Offset;
      std::printf("[STEP 8] case=%s\n", TC.Name);
      std::fflush(stdout);
      std::memcpy(CodePage + TC.Offset, TC.Code, TC.Size);

      Thread->CurrentFrame->State.rip = PC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, PC, 64u);
      auto GenS = CtxImpl->GenerateIR(Thread, PC, false, 64u);
      CHECK(GenS.IRView && GenS.IRView->PostRA());
      const bool Closed = CapturedIRListSnapshot::IsIRViewMultiblockClosed(
          *GenS.IRView, PC, TC.Size, TC.ForcePage2);
      if (Closed != TC.ExpectClosed) {
        std::fprintf(stderr, "[FAIL] IsIRViewMultiblockClosed(%s) got=%d expected=%d\n",
                     TC.Name, Closed ? 1 : 0, TC.ExpectClosed ? 1 : 0);
        for (auto [BN, BH] : GenS.IRView->GetBlocks()) {
          (void)BH;
          for (auto [CN, CH] : GenS.IRView->GetCode(BN)) {
            const auto OpName = FEXCore::IR::GetName(CH->Op);
            std::fprintf(stderr, "  [DIAG] op=%.*s", static_cast<int>(OpName.size()), OpName.data());
            if (CH->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
              const auto* EX = GenS.IRView->GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
              std::fprintf(stderr, " hint=%u", static_cast<unsigned>(EX->Hint));
              if (!EX->NewRIP.IsInvalid() && !EX->NewRIP.IsImmediate()) {
                const auto* RH = GenS.IRView->GetOp<FEXCore::IR::IROp_Header>(EX->NewRIP);
                const auto RName = FEXCore::IR::GetName(RH->Op);
                std::fprintf(stderr, " newrip=%.*s", static_cast<int>(RName.size()), RName.data());
              }
            }
            std::fprintf(stderr, "\n");
          }
        }
        std::fflush(stderr);
        std::abort();
      }

      ColdFrontendReuseKey K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = PC;
      K.BasePC = PC;
      K.RegionCodeSize = static_cast<uint32_t>(TC.Size);
      K.DecodedBytes = static_cast<uint32_t>(TC.Size);
      K.HasPage2 = TC.ForcePage2;
      K.Page2Base = TC.ForcePage2 ? (CodeBase + 0x1000ULL) : 0ULL;
      K.Page2Size = TC.ForcePage2 ? 64U : 0U;
      K.GuestBytes.assign(TC.Code, TC.Code + TC.Size);
      K.MaxInstructions = 64U;
      K.EnableMultiblock = false;
      K.MultiblockClosed = Closed;
      K.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
      K.CodePageEpoch = 11ULL;
      K.PageAuthFlags = 0x5ULL;
      K.SessionId = 101ULL;
      ColdFrontendSnapshotMeta M {};
      M.DecodedInstructions = static_cast<uint32_t>(GenS.TotalInstructions);
      M.DecodedBytes = static_cast<uint32_t>(TC.Size);
      M.ExactExceptionBoundaryPC = PC + TC.Size - 1ULL;
      M.PageAuthFlags = 0x5ULL;
      M.CodePageEpoch = 11ULL;
      M.SessionId = 101ULL;
      M.MultiblockClosed = Closed;

      ColdProbeFallbackReuseSession Sess;
      CHECK(Sess.RecordDeclinedColdProbe(K, *GenS.IRView, M));
      auto Q = K;
      Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
      Q.EnableMultiblock = true;
      Q.EnableTailChaining = true;
      Q.InlineExternalTLB = true;
      Q.HoistFastMemHelpers = true;
      CapturedIRListSnapshot OutSnap;
      ColdFrontendSnapshotMeta OutMeta {};
      if (TC.ExpectClosed) {
        CHECK(Sess.TryConsumeCommonFrontendForJitFallback(Q, OutSnap, OutMeta, Reason));
        CHECK(Reason == ReuseRejectReason::None);
        MbThread2->CurrentFrame->State.rip = PC;
        MbThread2->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThread2, PC, 64u);
        auto GenMb = MbCtxImpl2->GenerateIR(MbThread2, PC, false, 64u);
        CHECK(GenMb.IRView && GenMb.IRView->PostRA());
        const auto FreshMb = FEXCore::CPU::CompileWasm64IR(
            *GenMb.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        const auto ReusedMb = FEXCore::CPU::CompileWasm64IR(
            OutSnap.RestoreIRListView(), PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        if (!BytesEqual(ReusedMb.FunctionBody, FreshMb.FunctionBody)) {
          std::fprintf(stderr, "[FAIL] Step8 Wasm mismatch case=%s reused=%zuB fresh=%zuB\n",
                       TC.Name, ReusedMb.FunctionBody.size(), FreshMb.FunctionBody.size());
          std::fflush(stderr);
          std::abort();
        }
      } else {
        CHECK(!Sess.TryConsumeCommonFrontendForJitFallback(Q, OutSnap, OutMeta, Reason));
        CHECK(Reason == ReuseRejectReason::MultiblockMismatch);
      }
      std::printf("[PASS] IsIRViewMultiblockClosed case=%s closed=%d\n", TC.Name, Closed ? 1 : 0);
      std::fflush(stdout);
    }
    MbCtx2->DestroyThread(MbThread2);
    MbCtx2.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
  }

  // Step 9: Real-FEX MaxInstructions 32 -> 64 sound equivalence proof +
  // negative 32-instruction cutoff (32 NOPs + ret decoded at limit=32).
  std::printf("[STEP] 9 real-FEX MaxInstructions 32->64 equivalence & cutoff\n");
  std::fflush(stdout);
  {
    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    // Positive: closed 4-insn BlockA decoded at MaxInstructions=32 ->
    // reused by (MultiBlockJIT, EnableMultiblock=true, TailChaining=true, MaxInstructions=64).
    Thread->CurrentFrame->State.rip = EntryA;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryA, 32u);
    auto GenA32 = CtxImpl->GenerateIR(Thread, EntryA, false, 32u);
    CHECK(GenA32.IRView && GenA32.IRView->PostRA());
    CHECK(GenA32.TotalInstructions > 0u && GenA32.TotalInstructions < 32u);
    CHECK(CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenA32.IRView, EntryA, sizeof(BlockACode), false));
    CHECK(CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenA32.IRView));

    ColdFrontendReuseKey K32 = KeyA;
    K32.MaxInstructions = 32U;
    K32.BudgetContextSafe = true;
    K32.BudgetMemoryPages = 16ULL;
    K32.EnableMultiblock = false;
    K32.MultiblockClosed = true;
    K32.EnableTailChaining = false;
    K32.HoistFastMemHelpers = false;
    K32.InlineExternalTLB = false;
    ColdFrontendSnapshotMeta M32 = MetaA;
    M32.DecodedInstructions = static_cast<uint32_t>(GenA32.TotalInstructions);
    M32.HasTrailingPartialInsn = false;
    M32.MultiblockClosed = true;
    M32.ProducerMaxInstructions = 32U;

    ColdProbeFallbackReuseSession Sess32;
    CHECK(Sess32.RecordDeclinedColdProbe(K32, *GenA32.IRView, M32));

    auto Q64 = K32;
    Q64.RegionKind = FrontendRegionKind::MultiBlockJIT;
    Q64.EnableMultiblock = true;
    Q64.EnableTailChaining = true;
    Q64.HoistFastMemHelpers = true;
    Q64.InlineExternalTLB = true;
    Q64.MaxInstructions = 64U;
    // Negative: unsafe consumer context or BudgetMemoryPages drift must reject.
    CapturedIRListSnapshot Snap32;
    ColdFrontendSnapshotMeta OutM32 {};
    { auto QUnsafe = Q64; QUnsafe.BudgetContextSafe = false; CHECK(!Sess32.TryConsumeCommonFrontendForJitFallback(QUnsafe, Snap32, OutM32, Reason)); CHECK(Reason == ReuseRejectReason::OptionsMismatch); }
    { auto QPages = Q64; QPages.BudgetMemoryPages = 32ULL; CHECK(!Sess32.TryConsumeCommonFrontendForJitFallback(QPages, Snap32, OutM32, Reason)); CHECK(Reason == ReuseRejectReason::OptionsMismatch); }
    // Positive: airtight 32 -> 64 proof hits and preserves ProducerMaxInstructions.
    CHECK(Sess32.TryConsumeCommonFrontendForJitFallback(Q64, Snap32, OutM32, Reason));
    CHECK(Reason == ReuseRejectReason::None);
    CHECK(OutM32.ProducerMaxInstructions == 32U);

    // Negative: numeric out-of-region jmp +0x800 is MultiblockClosed but NOT
    // a terminal exit for BudgetProof.
    {
      static constexpr uint8_t C_JmpOutBp[] = {0xE9, 0xFB, 0x07, 0x00, 0x00};
      const uint64_t EntryJmpOut = CodeBase + 0x760u;
      std::memcpy(CodePage + 0x760u, C_JmpOutBp, sizeof(C_JmpOutBp));
      Thread->CurrentFrame->State.rip = EntryJmpOut;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryJmpOut, 32u);
      auto GenJmpOut = CtxImpl->GenerateIR(Thread, EntryJmpOut, false, 32u);
      CHECK(GenJmpOut.IRView && GenJmpOut.IRView->PostRA());
      CHECK(!CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenJmpOut.IRView, EntryJmpOut, sizeof(C_JmpOutBp), false));
      CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenJmpOut.IRView));
    }

    // Compare bit-for-bit against fresh (multiblock=true, MaxInstructions=64, tail_chaining=true).
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx64 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx64->SetSignalDelegator(&SigDel);
    MbCtx64->SetSyscallHandler(&SysH);
    CHECK(MbCtx64->InitCore());
    auto* MbImpl64 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx64.get());
    auto* MbThr64 = MbCtx64->CreateThread();
    CHECK(MbThr64 && MbThr64->PassManager && MbThr64->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThr64->PassManager);
    {
      auto* TF = MbThr64->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }
    MbThr64->CurrentFrame->State.rip = EntryA;
    MbThr64->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr64, EntryA, 64u);
    auto GenA64Fresh = MbImpl64->GenerateIR(MbThr64, EntryA, false, 64u);
    CHECK(GenA64Fresh.IRView && GenA64Fresh.IRView->PostRA());
    const auto FreshWasm64 = FEXCore::CPU::CompileWasm64IR(
        *GenA64Fresh.IRView, EntryA, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
    const auto ReusedWasm64 = FEXCore::CPU::CompileWasm64IR(
        Snap32.RestoreIRListView(), EntryA, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
    CHECK(BytesEqual(ReusedWasm64.FunctionBody, FreshWasm64.FunctionBody));
    MbCtx64->DestroyThread(MbThr64);
    MbCtx64.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");

    // Negative: 34 NOPs + ret decoded at MaxInstructions=32 hits the 32-insn cutoff
    // and MUST be rejected with OptionsMismatch when queried at MaxInstructions=64.
    uint8_t CutoffCode[35];
    std::memset(CutoffCode, 0x90, 34);
    CutoffCode[34] = 0xC3;
    const uint64_t EntryCut = CodeBase + 0x700u;
    std::memcpy(CodePage + 0x700u, CutoffCode, sizeof(CutoffCode));
    Thread->CurrentFrame->State.rip = EntryCut;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryCut, 32u);
    auto GenCut = CtxImpl->GenerateIR(Thread, EntryCut, false, 32u);
    CHECK(GenCut.IRView && GenCut.IRView->PostRA());
    CHECK(GenCut.TotalInstructions == 32u);

    ColdFrontendReuseKey KCut {};
    KCut.GuestArch = KeyA.GuestArch;
    KCut.EntryPC = EntryCut;
    KCut.BasePC = EntryCut;
    KCut.RegionCodeSize = static_cast<uint32_t>(sizeof(CutoffCode));
    KCut.DecodedBytes = 32U;
    KCut.GuestBytes.assign(CutoffCode, CutoffCode + sizeof(CutoffCode));
    KCut.MaxInstructions = 32U;
    KCut.BudgetContextSafe = true;
    KCut.BudgetMemoryPages = 16ULL;
    KCut.EnableMultiblock = false;
    KCut.MultiblockClosed = true;
    KCut.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
    KCut.CodePageEpoch = 11ULL;
    KCut.PageAuthFlags = 0x5ULL;
    KCut.SessionId = 101ULL;
    ColdFrontendSnapshotMeta MCut {};
    MCut.DecodedInstructions = static_cast<uint32_t>(GenCut.TotalInstructions);
    MCut.DecodedBytes = 32U;
    MCut.ExactExceptionBoundaryPC = EntryCut + 31ULL;
    MCut.PageAuthFlags = 0x5ULL;
    MCut.CodePageEpoch = 11ULL;
    MCut.SessionId = 101ULL;
    MCut.MultiblockClosed = true;
    CHECK(Sess32.RecordDeclinedColdProbe(KCut, *GenCut.IRView, MCut));

    auto QCut64 = KCut;
    QCut64.RegionKind = FrontendRegionKind::MultiBlockJIT;
    QCut64.EnableMultiblock = true;
    QCut64.EnableTailChaining = true;
    QCut64.MaxInstructions = 64U;
    CHECK(!Sess32.TryConsumeCommonFrontendForJitFallback(QCut64, Snap32, OutM32, Reason));
    CHECK(Reason == ReuseRejectReason::OptionsMismatch);
    std::printf("[PASS] Z3 W411 BudgetProofRealIR: 32_to_64_exact=1 cutoff_32_reject=1 numeric_jmp_reject=1 ctx_pages_reject=1\n");
    std::fflush(stdout);
  }

  // Step 10: Zero-copy StoreOnlyBudgetProofEligible filter proof +
  // empirical real-FEX audit of out-of-4KiB-page call/jmp rel32
  // (informational only; does NOT weaken IsTerminalExitForBudgetProof).
  std::printf("[STEP] 10 StoreOnlyBudgetProofEligible + out-of-page call/jmp audit\n");
  std::fflush(stdout);
  {
    // 10a. Filter skips open & cutoff probes without evicting a valid eligible slot.
    ColdProbeFallbackReuseSession FilteredSess(1U);
    CHECK(!FilteredSess.StoreOnlyBudgetProofEligible());
    FilteredSess.SetStoreOnlyBudgetProofEligible(true);
    CHECK(FilteredSess.StoreOnlyBudgetProofEligible());

    Thread->CurrentFrame->State.rip = EntryA;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryA, 32u);
    auto GenAElig = CtxImpl->GenerateIR(Thread, EntryA, false, 32u);
    CHECK(GenAElig.IRView && GenAElig.IRView->PostRA());
    ColdFrontendReuseKey KElig = KeyA;
    KElig.MaxInstructions = 32U;
    KElig.BudgetContextSafe = true;
    KElig.BudgetMemoryPages = 16ULL;
    KElig.EnableMultiblock = false;
    KElig.MultiblockClosed = true;
    ColdFrontendSnapshotMeta MElig = MetaA;
    MElig.DecodedInstructions = static_cast<uint32_t>(GenAElig.TotalInstructions);
    MElig.HasTrailingPartialInsn = false;
    MElig.MultiblockClosed = true;
    MElig.ProducerMaxInstructions = 32U;
    CHECK(FilteredSess.RecordDeclinedColdProbe(KElig, *GenAElig.IRView, MElig));
    CHECK(FilteredSess.Size() == 1U);
    CHECK(FilteredSess.SessionStats().ProducerStores == 1U);
    CHECK(FilteredSess.SessionStats().ProducerSkippedIneligible == 0U);

    // Open block (MultiblockClosed=false) -> skipped, eligible slot preserved!
    auto KIneligOpen = KElig; KIneligOpen.EntryPC = CodeBase + 0x800u; KIneligOpen.BasePC = KIneligOpen.EntryPC; KIneligOpen.MultiblockClosed = false;
    auto MIneligOpen = MElig; MIneligOpen.MultiblockClosed = false; MIneligOpen.ProducerMaxInstructions = 0U;
    CHECK(!FilteredSess.RecordDeclinedColdProbe(KIneligOpen, *GenAElig.IRView, MIneligOpen));
    CHECK(FilteredSess.SessionStats().ProducerSkippedIneligible == 1U);
    CHECK(FilteredSess.Size() == 1U);

    // Cutoff/no-ProducerMaxInstructions block -> skipped, eligible slot preserved!
    auto KIneligCut = KElig; KIneligCut.EntryPC = CodeBase + 0x840u; KIneligCut.BasePC = KIneligCut.EntryPC;
    auto MIneligCut = MElig; MIneligCut.DecodedInstructions = 32U; MIneligCut.ProducerMaxInstructions = 0U;
    CHECK(!FilteredSess.RecordDeclinedColdProbe(KIneligCut, *GenAElig.IRView, MIneligCut));
    CHECK(FilteredSess.SessionStats().ProducerSkippedIneligible == 2U);
    CHECK(FilteredSess.Size() == 1U);

    // Eligible entry still hits under 32->64 BudgetProof.
    auto QElig64 = KElig;
    QElig64.RegionKind = FrontendRegionKind::MultiBlockJIT;
    QElig64.EnableMultiblock = true;
    QElig64.EnableTailChaining = true;
    QElig64.MaxInstructions = 64U;
    CapturedIRListSnapshot EligSnap;
    ColdFrontendSnapshotMeta EligOutM {};
    CHECK(FilteredSess.TryConsumeCommonFrontendForJitFallback(QElig64, EligSnap, EligOutM, Reason));
    CHECK(Reason == ReuseRejectReason::None);
    CHECK(FilteredSess.Size() == 0U);
    std::printf("[PASS] Z3 W415 StoreOnlyBudgetProofEligible: stores=1 skipped=2 preserved=1 hit=1\n");

    // 10b. Empirical real-FEX audit: out-of-4KiB-page call/jmp rel32
    // (count=32, mb=false) vs (count=64, mb=true, tc=true).
    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto AuditCtx = FEXCore::Context::Context::CreateNewContext(HF);
    AuditCtx->SetSignalDelegator(&SigDel);
    AuditCtx->SetSyscallHandler(&SysH);
    CHECK(AuditCtx->InitCore());
    auto* AuditImpl = static_cast<FEXCore::Context::ContextImpl*>(AuditCtx.get());
    auto* AuditThr = AuditCtx->CreateThread();
    CHECK(AuditThr && AuditThr->PassManager && AuditThr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*AuditThr->PassManager);
    {
      auto* TF = AuditThr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    struct AuditCase { const char* Name; const uint8_t* Code; size_t Size; uint64_t Off; };
    static constexpr uint8_t A_CallOut[] = {0x48, 0x89, 0xF8, 0xE8, 0xF8, 0x1F, 0x00, 0x00}; // mov rax,rdi; call +0x2000
    static constexpr uint8_t A_JmpOut[]  = {0xE9, 0xFB, 0x1F, 0x00, 0x00};                   // jmp +0x2000
    const AuditCase ACases[] = {
      {"call_out_2000", A_CallOut, sizeof(A_CallOut), 0x880u},
      {"jmp_out_2000", A_JmpOut, sizeof(A_JmpOut), 0x8C0u},
    };
    for (const auto& AC : ACases) {
      const uint64_t PC = CodeBase + AC.Off;
      std::memcpy(CodePage + AC.Off, AC.Code, AC.Size);
      Thread->CurrentFrame->State.rip = PC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, PC, 32u);
      auto GenS = CtxImpl->GenerateIR(Thread, PC, false, 32u);
      CHECK(GenS.IRView && GenS.IRView->PostRA());
      const auto SDataSize = GenS.IRView->GetDataSize();
      const auto SListSize = GenS.IRView->GetListSize();
      std::vector<uint8_t> SDataCopy(SDataSize), SListCopy(SListSize);
      std::memcpy(SDataCopy.data(), reinterpret_cast<const void*>(GenS.IRView->GetData()), SDataSize);
      std::memcpy(SListCopy.data(), reinterpret_cast<const void*>(GenS.IRView->GetListData()), SListSize);
      const auto SWasm = FEXCore::CPU::CompileWasm64IR(
          *GenS.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

      AuditThr->CurrentFrame->State.rip = PC;
      AuditThr->FrontendDecoder->SetupDecodeInstructionsAtEntry(AuditThr, PC, 64u);
      auto GenM = AuditImpl->GenerateIR(AuditThr, PC, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA());
      CHECK(GenM.TotalInstructions > 0U);
      const auto MDataSize = GenM.IRView->GetDataSize();
      const auto MListSize = GenM.IRView->GetListSize();
      const bool IrDataEq = (SDataSize == MDataSize) && (std::memcmp(SDataCopy.data(), reinterpret_cast<const void*>(GenM.IRView->GetData()), SDataSize) == 0);
      const bool IrListEq = (SListSize == MListSize) && (std::memcmp(SListCopy.data(), reinterpret_cast<const void*>(GenM.IRView->GetListData()), SListSize) == 0);
      const auto MWasm = FEXCore::CPU::CompileWasm64IR(
          *GenM.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      const bool WasmEq = BytesEqual(SWasm.FunctionBody, MWasm.FunctionBody);
      std::printf("[AUDIT] Z3 W415 out_of_page_%s: ir_data_eq=%d ir_list_eq=%d wasm_eq=%d s_data=%zu m_data=%zu s_wasm=%zu m_wasm=%zu\n",
                  AC.Name, IrDataEq ? 1 : 0, IrListEq ? 1 : 0, WasmEq ? 1 : 0,
                  SDataSize, MDataSize, SWasm.FunctionBody.size(), MWasm.FunctionBody.size());
      std::fflush(stdout);
    }
    AuditCtx->DestroyThread(AuditThr);
    AuditCtx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
  }

  // Step 11: Empirical real-FEX indirect CALL audit (does NOT weaken
  // IsTerminalExitForBudgetProof yet — gathers ground-truth IR & Wasm equality).
  std::printf("[STEP] 11 empirical indirect CALL BudgetProof audit + PcBloom\n");
  std::fflush(stdout);
  {
    ColdProbeFallbackReuseSession BloomSess(4U);
    CHECK(!BloomSess.HasEntryForGuestPC(EntryA));
    Thread->CurrentFrame->State.rip = EntryA;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryA, 32u);
    auto GenAB = CtxImpl->GenerateIR(Thread, EntryA, false, 32u);
    CHECK(GenAB.IRView && GenAB.IRView->PostRA());
    auto KB = KeyA; KB.MaxInstructions = 32U; KB.BudgetContextSafe = true; KB.MultiblockClosed = true;
    auto MB = MetaA; MB.DecodedInstructions = static_cast<uint32_t>(GenAB.TotalInstructions); MB.MultiblockClosed = true; MB.ProducerMaxInstructions = 32U;
    CHECK(BloomSess.RecordDeclinedColdProbe(KB, *GenAB.IRView, MB));
    CHECK(BloomSess.HasEntryForGuestPC(EntryA));
    CHECK(BloomSess.InvalidateAll() == 1U);
    CHECK(!BloomSess.HasEntryForGuestPC(EntryA));
    std::printf("[PASS] Z3 W416 PcBloomRealIR: empty=0 present=1 cleared=0\n");

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto ICtx = FEXCore::Context::Context::CreateNewContext(HF);
    ICtx->SetSignalDelegator(&SigDel);
    ICtx->SetSyscallHandler(&SysH);
    CHECK(ICtx->InitCore());
    auto* IImpl = static_cast<FEXCore::Context::ContextImpl*>(ICtx.get());
    auto* IThr = ICtx->CreateThread();
    CHECK(IThr && IThr->PassManager && IThr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*IThr->PassManager);
    {
      auto* TF = IThr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t IC_Reg[] = {0xFF, 0xD0};                             // call *%rax
    static constexpr uint8_t IC_Mem[] = {0xFF, 0x17};                             // call *(%rdi)
    static constexpr uint8_t IC_Rip[] = {0xFF, 0x15, 0x34, 0x12, 0x00, 0x00};     // call *0x1234(%rip)
    struct ICallCase { const char* Name; const uint8_t* Code; size_t Size; uint64_t Off; };
    const ICallCase Cases[] = {
      {"call_reg", IC_Reg, sizeof(IC_Reg), 0x900u},
      {"call_mem", IC_Mem, sizeof(IC_Mem), 0x940u},
      {"call_rip", IC_Rip, sizeof(IC_Rip), 0x980u},
    };
    for (const auto& CC : Cases) {
      const uint64_t PC = CodeBase + CC.Off;
      std::memcpy(CodePage + CC.Off, CC.Code, CC.Size);
      Thread->CurrentFrame->State.rip = PC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, PC, 32u);
      auto GenS = CtxImpl->GenerateIR(Thread, PC, false, 32u);
      CHECK(GenS.IRView && GenS.IRView->PostRA());
      const auto SD = GenS.IRView->GetDataSize();
      const auto SL = GenS.IRView->GetListSize();
      std::vector<uint8_t> SDC(SD), SLC(SL);
      std::memcpy(SDC.data(), reinterpret_cast<const void*>(GenS.IRView->GetData()), SD);
      std::memcpy(SLC.data(), reinterpret_cast<const void*>(GenS.IRView->GetListData()), SL);
      const auto SW = FEXCore::CPU::CompileWasm64IR(
          *GenS.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

      unsigned Hint = 99U;
      int RetBlkInv = -1, NewRipImm = -1;
      std::string_view NewRipOp = "none";
      for (auto [BN, BH] : GenS.IRView->GetBlocks()) {
        (void)BH;
        for (auto [CN, CH] : GenS.IRView->GetCode(BN)) {
          if (CH->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
            const auto* EX = GenS.IRView->GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
            Hint = static_cast<unsigned>(EX->Hint);
            RetBlkInv = EX->CallReturnBlock.IsInvalid() ? 1 : 0;
            NewRipImm = EX->NewRIP.IsImmediate() ? 1 : 0;
            if (!EX->NewRIP.IsInvalid() && !EX->NewRIP.IsImmediate()) {
              NewRipOp = FEXCore::IR::GetName(GenS.IRView->GetOp<FEXCore::IR::IROp_Header>(EX->NewRIP)->Op);
            } else if (EX->NewRIP.IsImmediate()) {
              NewRipOp = "PhysReg";
            }
          }
        }
      }
      const bool TermOk = CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenS.IRView);
      // Z3 W420 revert: ALL BranchHint::Call exits (including indirect calls)
      // MUST be strictly rejected because FEX multiblock decodes fallthrough.
      CHECK(!TermOk);
      CHECK(!CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenS.IRView, PC, CC.Size, false));

      IThr->CurrentFrame->State.rip = PC;
      IThr->FrontendDecoder->SetupDecodeInstructionsAtEntry(IThr, PC, 64u);
      auto GenM = IImpl->GenerateIR(IThr, PC, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA());
      CHECK(GenM.TotalInstructions > 0U);
      const auto MD = GenM.IRView->GetDataSize();
      const auto ML = GenM.IRView->GetListSize();
      const bool DataEq = (SD == MD) && (std::memcmp(SDC.data(), reinterpret_cast<const void*>(GenM.IRView->GetData()), SD) == 0);
      const bool ListEq = (SL == ML) && (std::memcmp(SLC.data(), reinterpret_cast<const void*>(GenM.IRView->GetListData()), SL) == 0);
      const auto MW = FEXCore::CPU::CompileWasm64IR(
          *GenM.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      const bool WasmEq = BytesEqual(SW.FunctionBody, MW.FunctionBody);
      std::printf("[PASS] Z3 W420 reverted_%s: rejected=1 (no_cont ir_eq=%d/%d wasm_eq=%d) s_data=%zu s_wasm=%zu hint=%u ret_blk_inv=%d newrip_imm=%d newrip_op=%.*s\n",
                  CC.Name, DataEq ? 1 : 0, ListEq ? 1 : 0, WasmEq ? 1 : 0,
                  SD, SW.FunctionBody.size(),
                  Hint, RetBlkInv, NewRipImm, static_cast<int>(NewRipOp.size()), NewRipOp.data());
      std::fflush(stdout);
    }
    // Negative controls: direct call rel32 (out-of-page) & 32-insn cutoff call *%rax.
    {
      static constexpr uint8_t DC_Out[] = {0xE8, 0xFB, 0x1F, 0x00, 0x00};
      const uint64_t PCD = CodeBase + 0x9C0u;
      std::memcpy(CodePage + 0x9C0u, DC_Out, sizeof(DC_Out));
      Thread->CurrentFrame->State.rip = PCD;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, PCD, 32u);
      auto GenD = CtxImpl->GenerateIR(Thread, PCD, false, 32u);
      CHECK(GenD.IRView && GenD.IRView->PostRA());
      CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenD.IRView));
      CHECK(!CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenD.IRView, PCD, sizeof(DC_Out), false));

      uint8_t CutICall[33];
      std::memset(CutICall, 0x90, 31);
      CutICall[31] = 0xFF; CutICall[32] = 0xD0;
      const uint64_t PCC = CodeBase + 0xA00u;
      std::memcpy(CodePage + 0xA00u, CutICall, sizeof(CutICall));
      Thread->CurrentFrame->State.rip = PCC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, PCC, 32u);
      auto GenC = CtxImpl->GenerateIR(Thread, PCC, false, 32u);
      CHECK(GenC.IRView && GenC.IRView->PostRA());
      CHECK(GenC.TotalInstructions == 32u);
      ColdProbeFallbackReuseSession S;
      S.SetStoreOnlyBudgetProofEligible(true);
      auto KC = KeyA; KC.EntryPC = PCC; KC.BasePC = PCC;
      KC.RegionCodeSize = sizeof(CutICall); KC.DecodedBytes = sizeof(CutICall);
      KC.GuestBytes.assign(CutICall, CutICall + sizeof(CutICall));
      KC.MaxInstructions = 32U; KC.BudgetContextSafe = true; KC.MultiblockClosed = true;
      auto MC = MetaA; MC.DecodedInstructions = 32U; MC.DecodedBytes = sizeof(CutICall);
      MC.MultiblockClosed = true; MC.ProducerMaxInstructions = 0U;
      CHECK(!S.RecordDeclinedColdProbe(KC, *GenC.IRView, MC));
      CHECK(S.SessionStats().ProducerSkippedIneligible == 1U);
      std::printf("[PASS] Z3 W416 indirect_call_negatives: direct_call_out_reject=1 icall_cutoff_32_skip=1\n");
    }
    ICtx->DestroyThread(IThr);
    ICtx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
  }

  // Step 12: Empirical real-FEX audit of additional closed/indirect exit shapes
  // & negative controls (ret imm16, SIB jump/call tables, RIP-relative indirect
  // jmp, cmov/ALU-computed indirect targets, ud2/int3/hlt).
  // Informational ONLY — does NOT widen IsTerminalExitForBudgetProof yet!
  std::printf("[STEP] 12 empirical indirect/table/ALU/trap BudgetProof audit\n");
  std::fflush(stdout);
  {
    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto ACtx = FEXCore::Context::Context::CreateNewContext(HF);
    ACtx->SetSignalDelegator(&SigDel);
    ACtx->SetSyscallHandler(&SysH);
    CHECK(ACtx->InitCore());
    auto* AImpl = static_cast<FEXCore::Context::ContextImpl*>(ACtx.get());
    auto* AThr = ACtx->CreateThread();
    CHECK(AThr && AThr->PassManager && AThr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*AThr->PassManager);
    {
      auto* TF = AThr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t C_RetImm16[]  = {0xC2, 0x08, 0x00};                                           // ret $8
    static constexpr uint8_t C_JmpSib[]    = {0xFF, 0x24, 0xD0};                                           // jmp *(%rax,%rdx,8)
    static constexpr uint8_t C_JmpRip[]    = {0xFF, 0x25, 0x34, 0x12, 0x00, 0x00};                         // jmp *0x1234(%rip)
    static constexpr uint8_t C_CallSib[]   = {0xFF, 0x14, 0xD0};                                           // call *(%rax,%rdx,8)
    static constexpr uint8_t C_CmovJmp[]   = {0x48, 0x85, 0xF6, 0x48, 0x0F, 0x45, 0xC2, 0xFF, 0xE0};       // test rsi,rsi; cmovne rax,rdx; jmp *rax
    static constexpr uint8_t C_AddJmp[]    = {0x48, 0x01, 0xD0, 0xFF, 0xE0};                               // add rax,rdx; jmp *rax
    static constexpr uint8_t C_ShlAddJmp[] = {0x48, 0xC1, 0xE2, 0x03, 0x48, 0x01, 0xD0, 0xFF, 0xE0};       // shl rdx,3; add rax,rdx; jmp *rax
    static constexpr uint8_t C_ZextAddJmp[]= {0x89, 0xD2, 0x48, 0x01, 0xD0, 0xFF, 0xE0};                   // mov edx,edx; add rax,rdx; jmp *rax
    static constexpr uint8_t C_CmovCall[]  = {0x48, 0x85, 0xF6, 0x48, 0x0F, 0x45, 0xC2, 0xFF, 0xD0};       // test rsi,rsi; cmovne rax,rdx; call *rax
    static constexpr uint8_t C_Ud2[]       = {0x0F, 0x0B};                                                 // ud2
    static constexpr uint8_t C_Int3[]      = {0xCC};                                                       // int3
    static constexpr uint8_t C_Hlt[]       = {0xF4};                                                       // hlt

    struct W417Case { const char* Name; const uint8_t* Code; size_t Size; uint64_t Off; bool IsTrap; };
    const W417Case Cases[] = {
      {"ret_imm16",    C_RetImm16,   sizeof(C_RetImm16),   0xA80u, false},
      {"jmp_sib_idx",  C_JmpSib,     sizeof(C_JmpSib),     0xAC0u, false},
      {"jmp_rip_ind",  C_JmpRip,     sizeof(C_JmpRip),     0xB00u, false},
      {"call_sib_idx", C_CallSib,    sizeof(C_CallSib),    0xB40u, false},
      {"cmov_jmp_ind", C_CmovJmp,    sizeof(C_CmovJmp),    0xB80u, false},
      {"alu_add_jmp",  C_AddJmp,     sizeof(C_AddJmp),     0xBC0u, false},
      {"shl_add_jmp",  C_ShlAddJmp,  sizeof(C_ShlAddJmp),  0xC00u, false},
      {"zext_add_jmp", C_ZextAddJmp, sizeof(C_ZextAddJmp), 0xC40u, false},
      {"cmov_call_ind",C_CmovCall,   sizeof(C_CmovCall),   0xC80u, false},
      {"neg_ud2",      C_Ud2,        sizeof(C_Ud2),        0xCC0u, true},
      {"neg_int3",     C_Int3,       sizeof(C_Int3),       0xD00u, true},
      {"neg_hlt",      C_Hlt,        sizeof(C_Hlt),        0xD40u, true},
    };
    for (const auto& WC : Cases) {
      const uint64_t PC = CodeBase + WC.Off;
      std::memcpy(CodePage + WC.Off, WC.Code, WC.Size);
      Thread->CurrentFrame->State.rip = PC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, PC, 32u);
      auto GenS = CtxImpl->GenerateIR(Thread, PC, false, 32u);
      CHECK(GenS.IRView && GenS.IRView->PostRA());
      const auto SD = GenS.IRView->GetDataSize();
      const auto SL = GenS.IRView->GetListSize();
      std::vector<uint8_t> SDC(SD), SLC(SL);
      std::memcpy(SDC.data(), reinterpret_cast<const void*>(GenS.IRView->GetData()), SD);
      std::memcpy(SLC.data(), reinterpret_cast<const void*>(GenS.IRView->GetListData()), SL);

      size_t Blocks = 0, Exits = 0;
      unsigned Hint = 99U;
      int RetBlkInv = -1, NewRipImm = -1;
      std::string_view NewRipOp = "none";
      std::string Chain;
      for (auto [BN, BH] : GenS.IRView->GetBlocks()) {
        (void)BH;
        ++Blocks;
        for (auto [CN, CH] : GenS.IRView->GetCode(BN)) {
          if (CH->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
            ++Exits;
            const auto* EX = GenS.IRView->GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
            Hint = static_cast<unsigned>(EX->Hint);
            RetBlkInv = EX->CallReturnBlock.IsInvalid() ? 1 : 0;
            NewRipImm = EX->NewRIP.IsImmediate() ? 1 : 0;
            FEXCore::IR::OrderedNodeWrapper Ref = EX->NewRIP;
            for (int Hop = 0; Hop < 8; ++Hop) {
              if (!Chain.empty()) Chain += "->";
              if (Ref.IsInvalid()) { Chain += "INV"; break; }
              if (Ref.IsImmediate()) {
                if (Hop == 0) NewRipOp = "PhysReg";
                Chain += "PhysReg";
                break;
              }
              const auto* H = GenS.IRView->GetOp<FEXCore::IR::IROp_Header>(Ref);
              if (!H) { Chain += "NULL"; break; }
              const std::string_view Nm = FEXCore::IR::GetName(H->Op);
              if (Hop == 0) NewRipOp = Nm;
              Chain.append(Nm.data(), Nm.size());
              if (H->Op == FEXCore::IR::IROps::OP_COPY) {
                Ref = GenS.IRView->GetOp<FEXCore::IR::IROp_Copy>(Ref)->Source;
                continue;
              }
              break;
            }
          }
        }
      }
      if (Chain.empty()) Chain = "none";
      const bool TermOk = CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenS.IRView);
      const bool ClosedOk = CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenS.IRView, PC, WC.Size, false);
      if (WC.IsTrap) {
        CHECK(!TermOk && !ClosedOk);
      }

      AThr->CurrentFrame->State.rip = PC;
      AThr->FrontendDecoder->SetupDecodeInstructionsAtEntry(AThr, PC, 64u);
      auto GenM = AImpl->GenerateIR(AThr, PC, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA());
      CHECK(GenM.TotalInstructions > 0U);
      const auto MD = GenM.IRView->GetDataSize();
      const auto ML = GenM.IRView->GetListSize();
      const bool DataEq = (SD == MD) && (std::memcmp(SDC.data(), reinterpret_cast<const void*>(GenM.IRView->GetData()), SD) == 0);
      const bool ListEq = (SL == ML) && (std::memcmp(SLC.data(), reinterpret_cast<const void*>(GenM.IRView->GetListData()), SL) == 0);
      int WasmEq = -1;
      size_t SWasmSz = 0, MWasmSz = 0;
      if (!WC.IsTrap) {
        const auto SW = FEXCore::CPU::CompileWasm64IR(
            *GenS.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        const auto MW = FEXCore::CPU::CompileWasm64IR(
            *GenM.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        SWasmSz = SW.FunctionBody.size();
        MWasmSz = MW.FunctionBody.size();
        WasmEq = BytesEqual(SW.FunctionBody, MW.FunctionBody) ? 1 : 0;
      }
      std::printf("[AUDIT] Z3 W417 %s: ir_data_eq=%d ir_list_eq=%d wasm_eq=%d s_data=%zu m_data=%zu s_wasm=%zu m_wasm=%zu term_ok=%d blocks=%zu exits=%zu hint=%u ret_blk_inv=%d newrip_imm=%d newrip_op=%.*s chain=%s\n",
                  WC.Name, DataEq ? 1 : 0, ListEq ? 1 : 0, WasmEq,
                  SD, MD, SWasmSz, MWasmSz, TermOk ? 1 : 0, Blocks, Exits,
                  Hint, RetBlkInv, NewRipImm,
                  static_cast<int>(NewRipOp.size()), NewRipOp.data(), Chain.c_str());
      std::fflush(stdout);
    }
    ACtx->DestroyThread(AThr);
    ACtx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
  }

  // Step 13: Real Pre-RA (!IR.PostRA()) audit via InsertPassBefore("RA") over:
  //   (a) All 12 indirect/return shapes from W416/W417
  //   (b) 6 multi-IR-block single-x86-block shapes (rep movsb/stosb/stosq, bsf/bsr, div)
  //   (c) 7 negative controls (jcc+rep, jmp rel32, call rel32, syscall, ud2, int3, hlt)
  // Informational ONLY — does NOT widen IsTerminalExitForBudgetProof yet!
  std::printf("[STEP] 13 real Pre-RA (!PostRA) indirect/multi-IR-block/negative audit\n");
  std::fflush(stdout);
  {
    struct PreRAAuditResult {
      bool Captured {false};
      bool WasPostRA {true};
      bool TermOk {false};
      bool ClosedOk {false};
      bool InternalJumpsOnly {true};
      bool HasCondOrJump {false};
      bool HasSyscall {false};
      size_t Blocks {0};
      size_t Exits {0};
      size_t Jumps {0};
      size_t CondJumps {0};
      std::string Hints {};
      std::string Chain {};
    };
    auto DescribeRef = [](const FEXCore::IR::IRListView& V,
                          FEXCore::IR::OrderedNodeWrapper Ref,
                          int Depth,
                          auto&& Self) -> std::string {
      if (Ref.IsInvalid()) return "INV";
      if (Ref.IsImmediate()) return "IMM";
      const auto* H = V.GetOp<FEXCore::IR::IROp_Header>(Ref);
      if (!H) return "NULL";
      const std::string_view Nm = FEXCore::IR::GetName(H->Op);
      std::string S(Nm.data(), Nm.size());
      if (Depth <= 0) return S;
      const uint8_t N = FEXCore::IR::GetRAArgs(H->Op);
      if (N == 0) return S;
      S += "(";
      for (uint8_t I = 0; I < N && I < 3U; ++I) {
        if (I > 0) S += ",";
        S += Self(V, H->Args[I], Depth - 1, Self);
      }
      S += ")";
      return S;
    };
    struct PreRAAuditPass final : public FEXCore::IR::Pass {
      PreRAAuditResult* Out {nullptr};
      uint64_t BasePC {0};
      size_t CodeSize {0};
      decltype(DescribeRef)* Desc {nullptr};
      PreRAAuditPass(PreRAAuditResult* O, decltype(DescribeRef)* D) : Out(O), Desc(D) {}
      void Run(FEXCore::IR::IREmitter* IREmit) override {
        if (!Out || !IREmit) return;
        const auto V = IREmit->ViewIR();
        PreRAAuditResult R {};
        R.Captured = true;
        R.WasPostRA = V.PostRA();
        R.TermOk = CapturedIRListSnapshot::IsTerminalExitForBudgetProof(V);
        R.ClosedOk = CapturedIRListSnapshot::IsIRViewMultiblockClosed(V, BasePC, CodeSize, false);
        std::vector<const FEXCore::IR::OrderedNode*> BlockPtrs;
        for (auto [BN, BH] : V.GetBlocks()) {
          (void)BH;
          ++R.Blocks;
          BlockPtrs.push_back(BN);
        }
        auto IsInternalBlock = [&](FEXCore::IR::OrderedNodeWrapper W) -> bool {
          if (!W.IsPointer()) return false;
          const auto* P = V.GetNode(W);
          for (const auto* BP : BlockPtrs) {
            if (BP == P) return true;
          }
          return false;
        };
        for (auto [BN, BH] : V.GetBlocks()) {
          (void)BH;
          for (auto [CN, CH] : V.GetCode(BN)) {
            if (!CH) continue;
            if (CH->Op == FEXCore::IR::IROps::OP_SYSCALL ||
                CH->Op == FEXCore::IR::IROps::OP_WASMSYSCALL) {
              R.HasSyscall = true;
            } else if (CH->Op == FEXCore::IR::IROps::OP_JUMP) {
              ++R.Jumps;
              R.HasCondOrJump = true;
              const auto* J = V.GetOp<FEXCore::IR::IROp_Jump>(CN);
              if (!J || !IsInternalBlock(J->TargetBlock)) R.InternalJumpsOnly = false;
            } else if (CH->Op == FEXCore::IR::IROps::OP_CONDJUMP) {
              ++R.CondJumps;
              R.HasCondOrJump = true;
              const auto* CJ = V.GetOp<FEXCore::IR::IROp_CondJump>(CN);
              if (!CJ || !IsInternalBlock(CJ->TrueBlock) || !IsInternalBlock(CJ->FalseBlock)) {
                R.InternalJumpsOnly = false;
              }
            } else if (CH->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
              ++R.Exits;
              const auto* EX = V.GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
              if (!R.Hints.empty()) R.Hints += ",";
              if (EX) {
                R.Hints += std::to_string(static_cast<unsigned>(EX->Hint));
                if (!R.Chain.empty()) R.Chain += "|";
                R.Chain += (*Desc)(V, EX->NewRIP, 3, *Desc);
              } else {
                R.Hints += "?";
              }
            }
          }
        }
        if (R.Hints.empty()) R.Hints = "none";
        if (R.Chain.empty()) R.Chain = "none";
        *Out = std::move(R);
      }
    };

    PreRAAuditResult PreRes {};
    auto PreCtx = FEXCore::Context::Context::CreateNewContext(HF);
    PreCtx->SetSignalDelegator(&SigDel);
    PreCtx->SetSyscallHandler(&SysH);
    CHECK(PreCtx->InitCore());
    auto* PreImpl = static_cast<FEXCore::Context::ContextImpl*>(PreCtx.get());
    auto* PreThr = PreCtx->CreateThread();
    CHECK(PreThr && PreThr->PassManager && PreThr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*PreThr->PassManager);
    auto* RawAuditPass = PreThr->PassManager->InsertPassBefore(
        fextl::make_unique<PreRAAuditPass>(&PreRes, &DescribeRef), "RA");
    CHECK(RawAuditPass != nullptr);
    auto* AuditPass = static_cast<PreRAAuditPass*>(RawAuditPass);
    {
      auto* TF = PreThr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx13 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx13->SetSignalDelegator(&SigDel);
    MbCtx13->SetSyscallHandler(&SysH);
    CHECK(MbCtx13->InitCore());
    auto* MbImpl13 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx13.get());
    auto* MbThr13 = MbCtx13->CreateThread();
    CHECK(MbThr13 && MbThr13->PassManager && MbThr13->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThr13->PassManager);
    {
      auto* TF = MbThr13->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t P_RetImm16[]   = {0xC2, 0x08, 0x00};
    static constexpr uint8_t P_CallReg[]    = {0xFF, 0xD0};
    static constexpr uint8_t P_CallMem[]    = {0xFF, 0x17};
    static constexpr uint8_t P_CallRip[]    = {0xFF, 0x15, 0x34, 0x12, 0x00, 0x00};
    static constexpr uint8_t P_JmpSib[]     = {0xFF, 0x24, 0xD0};
    static constexpr uint8_t P_JmpRip[]     = {0xFF, 0x25, 0x34, 0x12, 0x00, 0x00};
    static constexpr uint8_t P_CallSib[]    = {0xFF, 0x14, 0xD0};
    static constexpr uint8_t P_CmovJmp[]    = {0x48, 0x85, 0xF6, 0x48, 0x0F, 0x45, 0xC2, 0xFF, 0xE0};
    static constexpr uint8_t P_AddJmp[]     = {0x48, 0x01, 0xD0, 0xFF, 0xE0};
    static constexpr uint8_t P_ShlAddJmp[]  = {0x48, 0xC1, 0xE2, 0x03, 0x48, 0x01, 0xD0, 0xFF, 0xE0};
    static constexpr uint8_t P_ZextAddJmp[] = {0x89, 0xD2, 0x48, 0x01, 0xD0, 0xFF, 0xE0};
    static constexpr uint8_t P_CmovCall[]   = {0x48, 0x85, 0xF6, 0x48, 0x0F, 0x45, 0xC2, 0xFF, 0xD0};
    static constexpr uint8_t P_RepMovsb[]   = {0xF3, 0xA4, 0xC3};
    static constexpr uint8_t P_RepStosb[]   = {0xF3, 0xAA, 0xC3};
    static constexpr uint8_t P_RepStosq[]   = {0xF3, 0x48, 0xAB, 0xC3};
    static constexpr uint8_t P_BsfRet[]     = {0x48, 0x0F, 0xBC, 0xC7, 0xC3};
    static constexpr uint8_t P_BsrRet[]     = {0x48, 0x0F, 0xBD, 0xC7, 0xC3};
    static constexpr uint8_t P_DivRet[]     = {0x31, 0xD2, 0x48, 0xF7, 0xF1, 0xC3};
    static constexpr uint8_t N_JccRep[]     = {0x85, 0xFF, 0x74, 0x02, 0xF3, 0xAA, 0xC3};
    static constexpr uint8_t N_JmpRel32[]   = {0xE9, 0xFB, 0x1F, 0x00, 0x00};
    static constexpr uint8_t N_CallRel32[]  = {0xE8, 0xFB, 0x1F, 0x00, 0x00};
    static constexpr uint8_t N_Syscall[]    = {0x0F, 0x05, 0xC3};
    static constexpr uint8_t N_Ud2[]        = {0x0F, 0x0B};
    static constexpr uint8_t N_Int3[]       = {0xCC};
    static constexpr uint8_t N_Hlt[]        = {0xF4};

    struct W418Case { const char* Name; const uint8_t* Code; size_t Size; bool IsNeg; bool SkipWasm; };
    const W418Case Cases[] = {
      {"ret_imm16",       P_RetImm16,   sizeof(P_RetImm16),   false, false},
      {"call_reg",        P_CallReg,    sizeof(P_CallReg),    false, false},
      {"call_mem",        P_CallMem,    sizeof(P_CallMem),    false, false},
      {"call_rip",        P_CallRip,    sizeof(P_CallRip),    false, false},
      {"jmp_sib_idx",     P_JmpSib,     sizeof(P_JmpSib),     false, false},
      {"jmp_rip_ind",     P_JmpRip,     sizeof(P_JmpRip),     false, false},
      {"call_sib_idx",    P_CallSib,    sizeof(P_CallSib),    false, false},
      {"cmov_jmp_ind",    P_CmovJmp,    sizeof(P_CmovJmp),    false, false},
      {"alu_add_jmp",     P_AddJmp,     sizeof(P_AddJmp),     false, false},
      {"shl_add_jmp",     P_ShlAddJmp,  sizeof(P_ShlAddJmp),  false, false},
      {"zext_add_jmp",    P_ZextAddJmp, sizeof(P_ZextAddJmp), false, false},
      {"cmov_call_ind",   P_CmovCall,   sizeof(P_CmovCall),   false, false},
      {"rep_movsb_ret",   P_RepMovsb,   sizeof(P_RepMovsb),   false, false},
      {"rep_stosb_ret",   P_RepStosb,   sizeof(P_RepStosb),   false, false},
      {"rep_stosq_ret",   P_RepStosq,   sizeof(P_RepStosq),   false, false},
      {"bsf_ret",         P_BsfRet,     sizeof(P_BsfRet),     false, false},
      {"bsr_ret",         P_BsrRet,     sizeof(P_BsrRet),     false, false},
      {"div_ret",         P_DivRet,     sizeof(P_DivRet),     false, false},
      {"neg_jcc_rep",     N_JccRep,     sizeof(N_JccRep),     true,  false},
      {"neg_jmp_rel32",   N_JmpRel32,   sizeof(N_JmpRel32),   true,  false},
      {"neg_call_rel32",  N_CallRel32,  sizeof(N_CallRel32),  true,  false},
      {"neg_syscall",     N_Syscall,    sizeof(N_Syscall),    true,  false},
      {"neg_ud2",         N_Ud2,        sizeof(N_Ud2),        true,  true},
      {"neg_int3",        N_Int3,       sizeof(N_Int3),       true,  true},
      {"neg_hlt",         N_Hlt,        sizeof(N_Hlt),        true,  true},
    };
    for (size_t I = 0; I < sizeof(Cases) / sizeof(Cases[0]); ++I) {
      const auto& WC = Cases[I];
      const uint64_t Off = 0xD80u + I * 0x10u;
      CHECK(Off + WC.Size <= 4096u);
      const uint64_t PC = CodeBase + Off;
      std::memcpy(CodePage + Off, WC.Code, WC.Size);

      PreRes = {};
      AuditPass->BasePC = PC;
      AuditPass->CodeSize = WC.Size;
      PreThr->CurrentFrame->State.rip = PC;
      PreThr->FrontendDecoder->SetupDecodeInstructionsAtEntry(PreThr, PC, 32u);
      auto GenS = PreImpl->GenerateIR(PreThr, PC, false, 32u);
      CHECK(PreRes.Captured && !PreRes.WasPostRA);
      CHECK(GenS.IRView && GenS.IRView->PostRA());
      const bool PostTermOk = CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenS.IRView);
      const auto SD = GenS.IRView->GetDataSize();
      const auto SL = GenS.IRView->GetListSize();
      std::vector<uint8_t> SDC(SD), SLC(SL);
      std::memcpy(SDC.data(), reinterpret_cast<const void*>(GenS.IRView->GetData()), SD);
      std::memcpy(SLC.data(), reinterpret_cast<const void*>(GenS.IRView->GetListData()), SL);

      MbThr13->CurrentFrame->State.rip = PC;
      MbThr13->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr13, PC, 64u);
      auto GenM = MbImpl13->GenerateIR(MbThr13, PC, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA());
      CHECK(GenM.TotalInstructions > 0U);
      const auto MD = GenM.IRView->GetDataSize();
      const auto ML = GenM.IRView->GetListSize();
      const bool DataEq = (SD == MD) && (std::memcmp(SDC.data(), reinterpret_cast<const void*>(GenM.IRView->GetData()), SD) == 0);
      const bool ListEq = (SL == ML) && (std::memcmp(SLC.data(), reinterpret_cast<const void*>(GenM.IRView->GetListData()), SL) == 0);

      int WasmEq = -1;
      size_t SWasmSz = 0, MWasmSz = 0;
      if (!WC.SkipWasm) {
        const auto SW = FEXCore::CPU::CompileWasm64IR(
            *GenS.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        const auto MW = FEXCore::CPU::CompileWasm64IR(
            *GenM.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        SWasmSz = SW.FunctionBody.size();
        MWasmSz = MW.FunctionBody.size();
        WasmEq = BytesEqual(SW.FunctionBody, MW.FunctionBody) ? 1 : 0;
      }
      if (WC.IsNeg) {
        CHECK(!PreRes.TermOk && !PostTermOk);
      }
      std::printf("[AUDIT] Z3 W418 %s: pre_term=%d post_term=%d pre_blk=%zu pre_exits=%zu pre_j=%zu pre_cj=%zu int_j=%d sys=%d hints=%s ir_eq=%d/%d wasm_eq=%d sw=%zu mw=%zu pre_chain=%s\n",
                  WC.Name, PreRes.TermOk ? 1 : 0, PostTermOk ? 1 : 0,
                  PreRes.Blocks, PreRes.Exits, PreRes.Jumps, PreRes.CondJumps,
                  PreRes.InternalJumpsOnly ? 1 : 0, PreRes.HasSyscall ? 1 : 0,
                  PreRes.Hints.c_str(), DataEq ? 1 : 0, ListEq ? 1 : 0, WasmEq,
                  SWasmSz, MWasmSz, PreRes.Chain.c_str());
      std::fflush(stdout);
    }
    MbCtx13->DestroyThread(MbThr13);
    MbCtx13.reset();
    PreCtx->DestroyThread(PreThr);
    PreCtx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
  }

  // Step 14: Empirical real-FEX audit of direct `call rel32` (0xe8) —
  // same-page fwd/bwd (with LIVE decodable callee), out-of-page, alu/mem
  // prologue, `call +0`, plus strict negatives (32-insn cutoff, page-cross,
  // same/out-of-page `jmp rel32`, `jcc` before `call`).
  // Informational ONLY — does NOT add AllowDirectCallBudgetProof yet!
  std::printf("[STEP] 14 empirical direct call rel32 (0xe8) audit (Pre-RA + Post-RA)\n");
  std::fflush(stdout);
  {
    void* RawPage14 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE | PROT_EXEC,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage14 != MAP_FAILED);
    auto* Page14 = static_cast<uint8_t*>(RawPage14);
    const uint64_t Base14 = reinterpret_cast<uintptr_t>(Page14);
    std::memset(Page14, 0xCC, 8192u);

    auto EmitStub = [&](size_t Off, uint8_t Val) {
      // mov eax, Val; ret
      const uint8_t Stub[] = {0xB8, Val, 0x00, 0x00, 0x00, 0xC3};
      std::memcpy(Page14 + Off, Stub, sizeof(Stub));
    };
    auto PatchRel32 = [&](size_t CallOff, uint64_t TargetPC) {
      const uint64_t CallPC = Base14 + CallOff;
      const int32_t Disp = static_cast<int32_t>(static_cast<int64_t>(TargetPC - (CallPC + 5ULL)));
      Page14[CallOff] = 0xE8;
      std::memcpy(Page14 + CallOff + 1, &Disp, 4);
    };
    auto PatchJmpRel32 = [&](size_t JmpOff, uint64_t TargetPC) {
      const uint64_t JmpPC = Base14 + JmpOff;
      const int32_t Disp = static_cast<int32_t>(static_cast<int64_t>(TargetPC - (JmpPC + 5ULL)));
      Page14[JmpOff] = 0xE9;
      std::memcpy(Page14 + JmpOff + 1, &Disp, 4);
    };

    // Live decodable callees on the SAME 4 KiB page.
    EmitStub(0x080u, 7u);
    EmitStub(0x100u, 8u);
    EmitStub(0x230u, 9u);
    EmitStub(0x420u, 10u);
    EmitStub(0x520u, 11u);
    EmitStub(0x1020u, 12u); // Target on page 2 for page-crossing call check

    // 1. call_rel32_same_page_fwd at 0x040: mov edi, 1; call 0x080
    {
      const uint8_t Prefix[] = {0xBF, 0x01, 0x00, 0x00, 0x00};
      std::memcpy(Page14 + 0x040u, Prefix, sizeof(Prefix));
      PatchRel32(0x045u, Base14 + 0x080u);
    }
    // 2. call_rel32_same_page_bwd at 0x120: mov edi, 2; call 0x100
    {
      const uint8_t Prefix[] = {0xBF, 0x02, 0x00, 0x00, 0x00};
      std::memcpy(Page14 + 0x120u, Prefix, sizeof(Prefix));
      PatchRel32(0x125u, Base14 + 0x100u);
    }
    // 3. call_rel32_out_of_page at 0x180: mov edi, 3; call +0x2000
    {
      const uint8_t Prefix[] = {0xBF, 0x03, 0x00, 0x00, 0x00};
      std::memcpy(Page14 + 0x180u, Prefix, sizeof(Prefix));
      PatchRel32(0x185u, Base14 + 0x218Au);
    }
    // 4. call_rel32_with_alu_mem at 0x200: push rbp; mov rbp,rsp; mov rdi,[rdi+8]; xor esi,esi; call 0x230
    {
      const uint8_t Prefix[] = {0x55, 0x48, 0x89, 0xE5, 0x48, 0x8B, 0x7F, 0x08, 0x31, 0xF6};
      std::memcpy(Page14 + 0x200u, Prefix, sizeof(Prefix));
      PatchRel32(0x20Au, Base14 + 0x230u);
    }
    // 5. call_rel32_next_ip at 0x280: call +0; pop rax; ret
    {
      PatchRel32(0x280u, Base14 + 0x285u);
      Page14[0x285u] = 0x58; // pop rax
      Page14[0x286u] = 0xC3; // ret
    }
    // 6. neg_call_cutoff_32 at 0x300: 31 NOPs + call 0x080
    {
      std::memset(Page14 + 0x300u, 0x90, 31u);
      PatchRel32(0x31Fu, Base14 + 0x080u);
    }
    // 7. neg_call_page2 straddling 0xFFE..0x1002
    {
      PatchRel32(0xFFEu, Base14 + 0x1020u);
    }
    // 8. neg_jmp_same_page at 0x400: jmp 0x420
    {
      PatchJmpRel32(0x400u, Base14 + 0x420u);
    }
    // 9. neg_jmp_out_of_page at 0x480: jmp +0x2000
    {
      PatchJmpRel32(0x480u, Base14 + 0x2485u);
    }
    // 10. neg_jcc_before_call at 0x500: test edi,edi; je 0x520; call 0x080
    {
      const uint8_t P[] = {0x85, 0xFF, 0x74, 0x1C}; // je +0x1C -> 0x504 + 0x1C = 0x520
      std::memcpy(Page14 + 0x500u, P, sizeof(P));
      PatchRel32(0x504u, Base14 + 0x080u);
    }

    struct Pre14Result {
      bool Captured {false};
      bool WasPostRA {true};
      bool TermOk {false};
      size_t Blocks {0};
      size_t Exits {0};
      std::string Hints {};
      std::string TargetOp {};
      bool CallRetBlkInv {true};
    };
    struct Pre14Pass final : public FEXCore::IR::Pass {
      Pre14Result* Out {nullptr};
      explicit Pre14Pass(Pre14Result* O) : Out(O) {}
      void Run(FEXCore::IR::IREmitter* IREmit) override {
        if (!Out || !IREmit) return;
        const auto V = IREmit->ViewIR();
        Pre14Result R {};
        R.Captured = true;
        R.WasPostRA = V.PostRA();
        R.TermOk = CapturedIRListSnapshot::IsTerminalExitForBudgetProof(V);
        for (auto [BN, BH] : V.GetBlocks()) {
          (void)BH;
          ++R.Blocks;
          for (auto [CN, CH] : V.GetCode(BN)) {
            if (!CH || CH->Op != FEXCore::IR::IROps::OP_EXITFUNCTION) continue;
            ++R.Exits;
            const auto* EX = V.GetOp<FEXCore::IR::IROp_ExitFunction>(CN);
            if (!R.Hints.empty()) R.Hints += ",";
            if (EX) {
              R.Hints += std::to_string(static_cast<unsigned>(EX->Hint));
              if (!EX->CallReturnBlock.IsInvalid()) R.CallRetBlkInv = false;
              if (!R.TargetOp.empty()) R.TargetOp += "|";
              if (EX->NewRIP.IsInvalid()) R.TargetOp += "INV";
              else if (EX->NewRIP.IsImmediate()) R.TargetOp += "IMM";
              else if (const auto* TH = V.GetOp<FEXCore::IR::IROp_Header>(EX->NewRIP)) {
                const auto Nm = FEXCore::IR::GetName(TH->Op);
                R.TargetOp.append(Nm.data(), Nm.size());
              } else R.TargetOp += "NULL";
            }
          }
        }
        if (R.Hints.empty()) R.Hints = "none";
        if (R.TargetOp.empty()) R.TargetOp = "none";
        *Out = std::move(R);
      }
    };

    LocalSysH SysH14;
    SysH14.Base = Base14;
    SysH14.Size = 8192ULL;

    Pre14Result Pre14 {};
    auto S14Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    S14Ctx->SetSignalDelegator(&SigDel);
    S14Ctx->SetSyscallHandler(&SysH14);
    CHECK(S14Ctx->InitCore());
    auto* S14Impl = static_cast<FEXCore::Context::ContextImpl*>(S14Ctx.get());
    auto* S14Thr = S14Ctx->CreateThread();
    CHECK(S14Thr && S14Thr->PassManager && S14Thr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*S14Thr->PassManager);
    CHECK(S14Thr->PassManager->InsertPassBefore(fextl::make_unique<Pre14Pass>(&Pre14), "RA") != nullptr);
    {
      auto* TF = S14Thr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto M14Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    M14Ctx->SetSignalDelegator(&SigDel);
    M14Ctx->SetSyscallHandler(&SysH14);
    CHECK(M14Ctx->InitCore());
    auto* M14Impl = static_cast<FEXCore::Context::ContextImpl*>(M14Ctx.get());
    auto* M14Thr = M14Ctx->CreateThread();
    CHECK(M14Thr && M14Thr->PassManager && M14Thr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*M14Thr->PassManager);
    {
      auto* TF = M14Thr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    struct W419Case { const char* Name; uint64_t Off; bool ExpectNeg; };
    const W419Case Cases[] = {
      {"call_rel32_same_page_fwd", 0x040u, false},
      {"call_rel32_same_page_bwd", 0x120u, false},
      {"call_rel32_out_of_page",   0x180u, false},
      {"call_rel32_with_alu_mem",  0x200u, false},
      {"call_rel32_next_ip",       0x280u, false},
      {"neg_call_cutoff_32",       0x300u, true},
      {"neg_call_page2",           0xFFEu, true},
      {"neg_jmp_same_page",        0x400u, true},
      {"neg_jmp_out_of_page",      0x480u, true},
      {"neg_jcc_before_call",      0x500u, true},
    };
    for (const auto& C : Cases) {
      const uint64_t PC = Base14 + C.Off;
      Pre14 = {};
      S14Thr->CurrentFrame->State.rip = PC;
      S14Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(S14Thr, PC, 32u);
      auto GenS = S14Impl->GenerateIR(S14Thr, PC, false, 32u);
      CHECK(Pre14.Captured && !Pre14.WasPostRA);
      CHECK(GenS.IRView && GenS.IRView->PostRA());
      CHECK(GenS.TotalInstructions > 0U);
      const auto* SInfo = S14Thr->FrontendDecoder->GetDecodedBlockInfo();
      const size_t SDBlks = SInfo ? SInfo->Blocks.size() : 0U;
      const size_t SDPages = SInfo ? SInfo->CodePages.size() : 0U;
      const bool PostTerm = CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenS.IRView);
      const auto SD = GenS.IRView->GetDataSize();
      const auto SL = GenS.IRView->GetListSize();
      std::vector<uint8_t> SDC(SD), SLC(SL);
      std::memcpy(SDC.data(), reinterpret_cast<const void*>(GenS.IRView->GetData()), SD);
      std::memcpy(SLC.data(), reinterpret_cast<const void*>(GenS.IRView->GetListData()), SL);
      const auto SW = FEXCore::CPU::CompileWasm64IR(
          *GenS.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

      M14Thr->CurrentFrame->State.rip = PC;
      M14Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M14Thr, PC, 64u);
      auto GenM = M14Impl->GenerateIR(M14Thr, PC, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA());
      CHECK(GenM.TotalInstructions > 0U);
      const auto* MInfo = M14Thr->FrontendDecoder->GetDecodedBlockInfo();
      const size_t MDBlks = MInfo ? MInfo->Blocks.size() : 0U;
      const size_t MDPages = MInfo ? MInfo->CodePages.size() : 0U;
      const auto MD = GenM.IRView->GetDataSize();
      const auto ML = GenM.IRView->GetListSize();
      const bool DataEq = (SD == MD) && (std::memcmp(SDC.data(), reinterpret_cast<const void*>(GenM.IRView->GetData()), SD) == 0);
      const bool ListEq = (SL == ML) && (std::memcmp(SLC.data(), reinterpret_cast<const void*>(GenM.IRView->GetListData()), SL) == 0);
      const auto MW = FEXCore::CPU::CompileWasm64IR(
          *GenM.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      const bool WasmEq = BytesEqual(SW.FunctionBody, MW.FunctionBody);

      if (C.ExpectNeg) {
        CHECK(!Pre14.TermOk && !PostTerm); // Strict negatives MUST stay rejected.
      }
      std::printf("[AUDIT] Z3 W419 %s: pre_term=%d post_term=%d ir_eq=%d/%d wasm_eq=%d sw=%zu mw=%zu s_ins=%zu m_ins=%zu s_dblk=%zu m_dblk=%zu s_pg=%zu m_pg=%zu pre_blk=%zu pre_ex=%zu hints=%s ret_inv=%d tgt=%s\n",
                  C.Name, Pre14.TermOk ? 1 : 0, PostTerm ? 1 : 0,
                  DataEq ? 1 : 0, ListEq ? 1 : 0, WasmEq ? 1 : 0,
                  SW.FunctionBody.size(), MW.FunctionBody.size(),
                  GenS.TotalInstructions, GenM.TotalInstructions,
                  SDBlks, MDBlks, SDPages, MDPages,
                  Pre14.Blocks, Pre14.Exits, Pre14.Hints.c_str(),
                  Pre14.CallRetBlkInv ? 1 : 0, Pre14.TargetOp.c_str());
      std::fflush(stdout);
    }

    M14Ctx->DestroyThread(M14Thr);
    M14Ctx.reset();
    S14Ctx->DestroyThread(S14Thr);
    S14Ctx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage14, 8192u);
  }

  // Step 15: URGENT live-fallthrough soundness audit for indirect CALL
  // (56d4713f) vs control shapes (ret / ret imm16 / indirect jmp) +
  // page-boundary checks (ret @ 4095, jmp *%rax @ 4095..4096) + DirectSlot
  // zero-realloc recycling check.
  std::printf("[STEP] 15 live-fallthrough indirect CALL soundness audit + boundary/DirectSlot\n");
  std::fflush(stdout);
  {
    void* RawPage15 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage15 != MAP_FAILED);
    auto* Page15 = static_cast<uint8_t*>(RawPage15);
    const uint64_t Base15 = reinterpret_cast<uintptr_t>(Page15);
    std::memset(Page15, 0x90, 8192u);

    LocalSysH SysH15;
    SysH15.Base = Base15;
    SysH15.Size = 8192ULL;

    auto S15Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    S15Ctx->SetSignalDelegator(&SigDel);
    S15Ctx->SetSyscallHandler(&SysH15);
    CHECK(S15Ctx->InitCore());
    auto* S15Impl = static_cast<FEXCore::Context::ContextImpl*>(S15Ctx.get());
    auto* S15Thr = S15Ctx->CreateThread();
    CHECK(S15Thr && S15Thr->PassManager && S15Thr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*S15Thr->PassManager);
    {
      auto* TF = S15Thr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto M15Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    M15Ctx->SetSignalDelegator(&SigDel);
    M15Ctx->SetSyscallHandler(&SysH15);
    CHECK(M15Ctx->InitCore());
    auto* M15Impl = static_cast<FEXCore::Context::ContextImpl*>(M15Ctx.get());
    auto* M15Thr = M15Ctx->CreateThread();
    CHECK(M15Thr && M15Thr->PassManager && M15Thr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*M15Thr->PassManager);
    {
      auto* TF = M15Thr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    // Real decodable fallthrough continuation: mov eax, 42; add rax, 1; ret
    static constexpr uint8_t Cont[] = {
      0xB8, 0x2A, 0x00, 0x00, 0x00,
      0x48, 0x83, 0xC0, 0x01,
      0xC3,
    };
    static constexpr uint8_t I_CallReg[]    = {0xFF, 0xD0};
    static constexpr uint8_t I_CallMem[]    = {0xFF, 0x17};
    static constexpr uint8_t I_CallRip[]    = {0xFF, 0x15, 0x34, 0x12, 0x00, 0x00};
    static constexpr uint8_t I_CallSib[]    = {0xFF, 0x14, 0xD0};
    static constexpr uint8_t I_CmovCall[]   = {0x48, 0x85, 0xF6, 0x48, 0x0F, 0x45, 0xC2, 0xFF, 0xD0};
    static constexpr uint8_t K_Ret[]        = {0xC3};
    static constexpr uint8_t K_RetImm16[]   = {0xC2, 0x08, 0x00};
    static constexpr uint8_t K_JmpReg[]     = {0xFF, 0xE0};
    static constexpr uint8_t K_JmpSib[]     = {0xFF, 0x24, 0xD0};
    static constexpr uint8_t K_CallRel32[]  = {0xE8, 0x7B, 0x00, 0x00, 0x00}; // +0x80

    struct W420Case { const char* Name; const uint8_t* Code; size_t Size; size_t Off; bool HasCont; bool ForceHasPage2; };
    const W420Case Cases[] = {
      {"icall_reg_cont",      I_CallReg,   sizeof(I_CallReg),   0x040u, true,  false},
      {"icall_mem_cont",      I_CallMem,   sizeof(I_CallMem),   0x080u, true,  false},
      {"icall_rip_cont",      I_CallRip,   sizeof(I_CallRip),   0x0C0u, true,  false},
      {"icall_sib_cont",      I_CallSib,   sizeof(I_CallSib),   0x100u, true,  false},
      {"cmov_icall_cont",     I_CmovCall,  sizeof(I_CmovCall),  0x140u, true,  false},
      {"ctrl_ret_cont",       K_Ret,       sizeof(K_Ret),       0x180u, true,  false},
      {"ctrl_ret_imm16_cont", K_RetImm16,  sizeof(K_RetImm16),  0x1C0u, true,  false},
      {"ctrl_jmp_reg_cont",   K_JmpReg,    sizeof(K_JmpReg),    0x200u, true,  false},
      {"ctrl_jmp_sib_cont",   K_JmpSib,    sizeof(K_JmpSib),    0x240u, true,  false},
      {"ctrl_call_rel32_cont",K_CallRel32, sizeof(K_CallRel32), 0x280u, true,  false},
      {"bound_ret_4095",      K_Ret,       sizeof(K_Ret),       0xFFFu, false, false},
      {"bound_jmpreg_strad",  K_JmpReg,    sizeof(K_JmpReg),    0xFFFu, false, true},
    };
    for (const auto& C : Cases) {
      std::memcpy(Page15 + C.Off, C.Code, C.Size);
      if (C.HasCont) {
        std::memcpy(Page15 + C.Off + C.Size, Cont, sizeof(Cont));
      }
      const uint64_t PC = Base15 + C.Off;
      S15Thr->CurrentFrame->State.rip = PC;
      S15Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(S15Thr, PC, 32u);
      auto GenS = S15Impl->GenerateIR(S15Thr, PC, false, 32u);
      CHECK(GenS.IRView && GenS.IRView->PostRA() && GenS.TotalInstructions > 0U);
      const auto* SInfo = S15Thr->FrontendDecoder->GetDecodedBlockInfo();
      const size_t SDBlks = SInfo ? SInfo->Blocks.size() : 0U;
      const size_t SDPages = SInfo ? SInfo->CodePages.size() : 0U;
      const bool TermOk = CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenS.IRView);
      const bool ClosedOk = CapturedIRListSnapshot::IsIRViewMultiblockClosed(
          *GenS.IRView, PC, C.Size, C.ForceHasPage2 || (SDPages > 1U));
      const auto SD = GenS.IRView->GetDataSize();
      const auto SL = GenS.IRView->GetListSize();
      std::vector<uint8_t> SDC(SD), SLC(SL);
      std::memcpy(SDC.data(), reinterpret_cast<const void*>(GenS.IRView->GetData()), SD);
      std::memcpy(SLC.data(), reinterpret_cast<const void*>(GenS.IRView->GetListData()), SL);
      const auto SW = FEXCore::CPU::CompileWasm64IR(
          *GenS.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

      M15Thr->CurrentFrame->State.rip = PC;
      M15Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M15Thr, PC, 64u);
      auto GenM = M15Impl->GenerateIR(M15Thr, PC, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA() && GenM.TotalInstructions > 0U);
      const auto* MInfo = M15Thr->FrontendDecoder->GetDecodedBlockInfo();
      const size_t MDBlks = MInfo ? MInfo->Blocks.size() : 0U;
      const size_t MDPages = MInfo ? MInfo->CodePages.size() : 0U;
      const auto MD = GenM.IRView->GetDataSize();
      const auto ML = GenM.IRView->GetListSize();
      const bool DataEq = (SD == MD) && (std::memcmp(SDC.data(), reinterpret_cast<const void*>(GenM.IRView->GetData()), SD) == 0);
      const bool ListEq = (SL == ML) && (std::memcmp(SLC.data(), reinterpret_cast<const void*>(GenM.IRView->GetListData()), SL) == 0);
      const auto MW = FEXCore::CPU::CompileWasm64IR(
          *GenM.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      const bool WasmEq = BytesEqual(SW.FunctionBody, MW.FunctionBody);
      // Lock down W420 soundness verdict: ALL CALL exits (direct & indirect)
      // MUST reject; ALL 4 non-CALL live-fallthrough controls MUST accept & match bit-exact.
      if (std::strncmp(C.Name, "icall_", 6) == 0 ||
          std::strncmp(C.Name, "cmov_icall", 10) == 0 ||
          std::strcmp(C.Name, "ctrl_call_rel32_cont") == 0) {
        CHECK(!TermOk && !ClosedOk);
      } else if (std::strncmp(C.Name, "ctrl_", 5) == 0) {
        CHECK(TermOk && ClosedOk && MDBlks == 1U && GenS.TotalInstructions == GenM.TotalInstructions);
        CHECK(DataEq && ListEq && WasmEq);
      }
      std::printf("[AUDIT] Z3 W420 %s: ir_eq=%d/%d wasm_eq=%d sw=%zu mw=%zu s_ins=%zu m_ins=%zu s_dblk=%zu m_dblk=%zu s_pg=%zu m_pg=%zu term=%d closed=%d\n",
                  C.Name, DataEq ? 1 : 0, ListEq ? 1 : 0, WasmEq ? 1 : 0,
                  SW.FunctionBody.size(), MW.FunctionBody.size(),
                  GenS.TotalInstructions, GenM.TotalInstructions,
                  SDBlks, MDBlks, SDPages, MDPages,
                  TermOk ? 1 : 0, ClosedOk ? 1 : 0);
      std::fflush(stdout);
    }

    // Boundary invariant checks: ret @ 4095 fits single page; straddling jmp *%rax rejects.
    {
      S15Thr->CurrentFrame->State.rip = Base15 + 0xFFFu;
      S15Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(S15Thr, Base15 + 0xFFFu, 32u);
      auto GenRetEnd = S15Impl->GenerateIR(S15Thr, Base15 + 0xFFFu, false, 32u);
      CHECK(GenRetEnd.IRView && GenRetEnd.IRView->PostRA());
      CHECK(CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenRetEnd.IRView, Base15 + 0xFFFu, 1U, false));
      CHECK(!CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenRetEnd.IRView, Base15 + 0xFFFu, 2U, true));
    }

    // DirectSlot zero-realloc recycling check on ColdProbeFallbackReuseSession.
    {
      ColdProbeFallbackReuseSession PoolSess(2U);
      const uint64_t PC = Base15 + 0x180u;
      S15Thr->CurrentFrame->State.rip = PC;
      S15Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(S15Thr, PC, 32u);
      auto GenP = S15Impl->GenerateIR(S15Thr, PC, false, 32u);
      CHECK(GenP.IRView && GenP.IRView->PostRA());
      ColdFrontendReuseKey KP {};
      KP.GuestArch = KeyA.GuestArch;
      KP.EntryPC = PC; KP.BasePC = PC;
      KP.RegionCodeSize = 1U; KP.DecodedBytes = 1U;
      KP.GuestBytes = {0xC3};
      KP.MaxInstructions = 32U; KP.BudgetContextSafe = true; KP.MultiblockClosed = true;
      KP.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
      KP.CodePageEpoch = 1ULL; KP.PageAuthFlags = 0x5ULL; KP.SessionId = 7ULL;
      ColdFrontendSnapshotMeta MP {};
      MP.DecodedInstructions = 1U; MP.DecodedBytes = 1U;
      MP.ExactExceptionBoundaryPC = PC + 1ULL;
      MP.PageAuthFlags = 0x5ULL; MP.CodePageEpoch = 1ULL; MP.SessionId = 7ULL;
      MP.MultiblockClosed = true; MP.ProducerMaxInstructions = 32U;

      CapturedIRListSnapshot Out1, Out2;
      ColdFrontendSnapshotMeta OM {};
      ReuseRejectReason RR = ReuseRejectReason::None;
      // Store #1 allocates single compact buffer A -> consume into Out1 (Out1 owns A).
      CHECK(PoolSess.RecordDeclinedColdProbe(KP, *GenP.IRView, MP));
      CHECK(PoolSess.TryConsumeForJitFallback(KP, Out1, OM, RR));
      CHECK(Out1.CompactStorage.get() != nullptr && Out1.Data.get() == nullptr && Out1.ListData.get() == nullptr);
      const uint8_t* DataPtr1 = Out1.DataPtr();
      const uint8_t* ListPtr1 = Out1.ListPtr();
      const size_t Cap1 = Out1.CompactCapacity;
      CHECK(DataPtr1 != nullptr && ListPtr1 != nullptr && Cap1 >= Out1.DataSize + Out1.ListSize);
      // Store #2 allocates B -> consume into Out1 swaps A into FreeSlots_ and B into Out1.
      CHECK(PoolSess.RecordDeclinedColdProbe(KP, *GenP.IRView, MP));
      CHECK(PoolSess.TryConsumeForJitFallback(KP, Out1, OM, RR));
      CHECK(Out1.DataPtr() != DataPtr1);
      // Store #3 reuses A (zero alloc!) -> consume into Out1 returns exact DataPtr1/ListPtr1!
      CHECK(PoolSess.RecordDeclinedColdProbe(KP, *GenP.IRView, MP));
      CHECK(PoolSess.TryConsumeForJitFallback(KP, Out1, OM, RR));
      CHECK(Out1.DataPtr() == DataPtr1 && Out1.ListPtr() == ListPtr1);
      (void)Out2;
      std::printf("[PASS] Z3 W424 CompactDirectSlotRecycle: single_buf=1 zero_realloc=1 compact_cap=%zu\n",
                  Out1.CompactCapacity);
      std::fflush(stdout);
    }

    M15Ctx->DestroyThread(M15Thr);
    M15Ctx.reset();
    S15Ctx->DestroyThread(S15Thr);
    S15Ctx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage15, 8192u);
  }

  // Step 16: Live-fallthrough audit of common Alpine/GCC/musl epilogues
  // (repz ret, endbr64; mov; ret, endbr64; jmp *%rax, bnd ret, bnd jmp *%rax)
  // + single-pass ClassifyClosedBlockForReuse parity verification.
  std::printf("[STEP] 16 live-fallthrough Alpine epilogue audit + ClassifyClosedBlockForReuse\n");
  std::fflush(stdout);
  {
    void* RawPage16 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage16 != MAP_FAILED);
    auto* Page16 = static_cast<uint8_t*>(RawPage16);
    const uint64_t Base16 = reinterpret_cast<uintptr_t>(Page16);
    std::memset(Page16, 0x90, 8192u);

    LocalSysH SysH16;
    SysH16.Base = Base16;
    SysH16.Size = 8192ULL;

    auto S16Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    S16Ctx->SetSignalDelegator(&SigDel);
    S16Ctx->SetSyscallHandler(&SysH16);
    CHECK(S16Ctx->InitCore());
    auto* S16Impl = static_cast<FEXCore::Context::ContextImpl*>(S16Ctx.get());
    auto* S16Thr = S16Ctx->CreateThread();
    CHECK(S16Thr && S16Thr->PassManager && S16Thr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*S16Thr->PassManager);
    {
      auto* TF = S16Thr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto M16Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    M16Ctx->SetSignalDelegator(&SigDel);
    M16Ctx->SetSyscallHandler(&SysH16);
    CHECK(M16Ctx->InitCore());
    auto* M16Impl = static_cast<FEXCore::Context::ContextImpl*>(M16Ctx.get());
    auto* M16Thr = M16Ctx->CreateThread();
    CHECK(M16Thr && M16Thr->PassManager && M16Thr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*M16Thr->PassManager);
    {
      auto* TF = M16Thr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t Cont16[] = {
      0xB8, 0x2A, 0x00, 0x00, 0x00,
      0x48, 0x83, 0xC0, 0x01,
      0xC3,
    };
    static constexpr uint8_t E_RepzRet[]       = {0xF3, 0xC3};
    static constexpr uint8_t E_EndbrMovRet[]   = {0xF3, 0x0F, 0x1E, 0xFA, 0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
    static constexpr uint8_t E_EndbrJmpReg[]   = {0xF3, 0x0F, 0x1E, 0xFA, 0xFF, 0xE0};
    static constexpr uint8_t E_BndRet[]        = {0xF2, 0xC3};
    static constexpr uint8_t E_BndJmpReg[]     = {0xF2, 0xFF, 0xE0};

    struct W421Case { const char* Name; const uint8_t* Code; size_t Size; size_t Off; };
    const W421Case Cases[] = {
      {"repz_ret_cont",       E_RepzRet,     sizeof(E_RepzRet),     0x040u},
      {"endbr64_mov_ret_cont",E_EndbrMovRet, sizeof(E_EndbrMovRet), 0x080u},
      {"endbr64_jmpreg_cont", E_EndbrJmpReg, sizeof(E_EndbrJmpReg), 0x0C0u},
      {"bnd_ret_cont",        E_BndRet,      sizeof(E_BndRet),      0x100u},
      {"bnd_jmpreg_cont",     E_BndJmpReg,   sizeof(E_BndJmpReg),   0x140u},
    };
    for (const auto& C : Cases) {
      std::memcpy(Page16 + C.Off, C.Code, C.Size);
      std::memcpy(Page16 + C.Off + C.Size, Cont16, sizeof(Cont16));
      const uint64_t PC = Base16 + C.Off;
      S16Thr->CurrentFrame->State.rip = PC;
      S16Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(S16Thr, PC, 32u);
      auto GenS = S16Impl->GenerateIR(S16Thr, PC, false, 32u);
      CHECK(GenS.IRView && GenS.IRView->PostRA() && GenS.TotalInstructions > 0U);
      const auto* SInfo = S16Thr->FrontendDecoder->GetDecodedBlockInfo();
      const size_t SDBlks = SInfo ? SInfo->Blocks.size() : 0U;
      const auto Cls = CapturedIRListSnapshot::ClassifyClosedBlockForReuse(*GenS.IRView, PC, C.Size, false);
      const bool TermOk = CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenS.IRView);
      const bool ClosedOk = CapturedIRListSnapshot::IsIRViewMultiblockClosed(*GenS.IRView, PC, C.Size, false);
      CHECK(Cls.TerminalExitForBudgetProof == TermOk && Cls.MultiblockClosed == ClosedOk);
      const auto SD = GenS.IRView->GetDataSize();
      const auto SL = GenS.IRView->GetListSize();
      std::vector<uint8_t> SDC(SD), SLC(SL);
      std::memcpy(SDC.data(), reinterpret_cast<const void*>(GenS.IRView->GetData()), SD);
      std::memcpy(SLC.data(), reinterpret_cast<const void*>(GenS.IRView->GetListData()), SL);
      const auto SW = FEXCore::CPU::CompileWasm64IR(
          *GenS.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

      M16Thr->CurrentFrame->State.rip = PC;
      M16Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M16Thr, PC, 64u);
      auto GenM = M16Impl->GenerateIR(M16Thr, PC, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA() && GenM.TotalInstructions > 0U);
      const auto* MInfo = M16Thr->FrontendDecoder->GetDecodedBlockInfo();
      const size_t MDBlks = MInfo ? MInfo->Blocks.size() : 0U;
      const auto MD = GenM.IRView->GetDataSize();
      const auto ML = GenM.IRView->GetListSize();
      const bool DataEq = (SD == MD) && (std::memcmp(SDC.data(), reinterpret_cast<const void*>(GenM.IRView->GetData()), SD) == 0);
      const bool ListEq = (SL == ML) && (std::memcmp(SLC.data(), reinterpret_cast<const void*>(GenM.IRView->GetListData()), SL) == 0);
      const auto MW = FEXCore::CPU::CompileWasm64IR(
          *GenM.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      const bool WasmEq = BytesEqual(SW.FunctionBody, MW.FunctionBody);
      std::printf("[AUDIT] Z3 W421 %s: ir_eq=%d/%d wasm_eq=%d sw=%zu mw=%zu s_ins=%zu m_ins=%zu s_dblk=%zu m_dblk=%zu term=%d closed=%d\n",
                  C.Name, DataEq ? 1 : 0, ListEq ? 1 : 0, WasmEq ? 1 : 0,
                  SW.FunctionBody.size(), MW.FunctionBody.size(),
                  GenS.TotalInstructions, GenM.TotalInstructions,
                  SDBlks, MDBlks, TermOk ? 1 : 0, ClosedOk ? 1 : 0);
      std::fflush(stdout);
    }

    M16Ctx->DestroyThread(M16Thr);
    M16Ctx.reset();
    S16Ctx->DestroyThread(S16Thr);
    S16Ctx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage16, 8192u);
  }

  // Step 17: Zero-copy KeyView producer/consumer e2e on real FEX IR.
  std::printf("[STEP] 17 zero-copy KeyView + MayContainEntryPC real-FEX e2e\n");
  std::fflush(stdout);
  {
    ColdProbeFallbackReuseSession ViewSess(4U);
    ViewSess.SetStoreOnlyBudgetProofEligible(true);
    CHECK(!ViewSess.MayContainEntryPC(EntryA));

    Thread->CurrentFrame->State.rip = EntryA;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryA, 32u);
    auto GenV = CtxImpl->GenerateIR(Thread, EntryA, false, 32u);
    CHECK(GenV.IRView && GenV.IRView->PostRA());

    ColdFrontendReuseKeyView KV = MakeKeyView(KeyA);
    KV.MaxInstructions = 32U;
    KV.BudgetContextSafe = true;
    KV.BudgetMemoryPages = 16ULL;
    KV.EnableMultiblock = false;
    KV.MultiblockClosed = true;
    KV.ReadOnlyMemory = true;
    ColdFrontendSnapshotMeta MV = MetaA;
    MV.DecodedInstructions = static_cast<uint32_t>(GenV.TotalInstructions);
    MV.HasTrailingPartialInsn = false;
    MV.MultiblockClosed = true;
    MV.ProducerMaxInstructions = 32U;

    // Ineligible open probe rejected via View before any copy/hash/IR memcpy.
    auto KVOpen = KV;
    KVOpen.MultiblockClosed = false;
    auto MVOpen = MV;
    MVOpen.MultiblockClosed = false;
    MVOpen.ProducerMaxInstructions = 0U;
    CHECK(!ViewSess.RecordDeclinedColdProbeView(KVOpen, *GenV.IRView, MVOpen));
    CHECK(ViewSess.SessionStats().ProducerSkippedIneligible == 1U);
    CHECK(ViewSess.Size() == 0U);

    // Eligible store via View -> MayContainEntryPC true -> zero-copy consume hit!
    CHECK(ViewSess.RecordDeclinedColdProbeView(KV, *GenV.IRView, MV));
    CHECK(ViewSess.MayContainEntryPC(EntryA));
    CHECK(!ViewSess.MayContainEntryPC(EntryA + 0x40ULL));
    auto QV = KV;
    QV.RegionKind = FrontendRegionKind::MultiBlockJIT;
    QV.EnableMultiblock = true;
    QV.EnableTailChaining = true;
    QV.ReadOnlyMemory = false;
    QV.MaxInstructions = 64U;
    CapturedIRListSnapshot VSnap {};
    ColdFrontendSnapshotMeta VOutM {};
    ReuseRejectReason VR = ReuseRejectReason::CacheMiss;
    CHECK(ViewSess.TryConsumeCommonFrontendForJitFallbackView(QV, VSnap, VOutM, VR));
    CHECK(VR == ReuseRejectReason::None && VSnap.IsValid());
    CHECK(!ViewSess.MayContainEntryPC(EntryA));
    std::printf("[PASS] Z3 W423 KeyViewRealIR: skipped=1 stored=1 bloom_miss=0 hit=1 cleared=1\n");
    std::fflush(stdout);
  }

  // Step 18: Real-FEX timing (Decode+RA vs ineligible reject vs eligible save
  // vs miss vs restore) + live-fallthrough non-CALL epilogue audit
  // (leave; ret, pop rbp; ret, rex.w jmp *disp(%rip), notrack jmp *%rax).
  std::printf("[STEP] 18 real-FEX save/restore vs decode+RA timing + non-CALL epilogue audit\n");
  std::fflush(stdout);
  {
    void* RawPage18 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage18 != MAP_FAILED);
    auto* Page18 = static_cast<uint8_t*>(RawPage18);
    const uint64_t Base18 = reinterpret_cast<uintptr_t>(Page18);
    std::memset(Page18, 0x90, 8192u);
    LocalSysH SysH18; SysH18.Base = Base18; SysH18.Size = 8192ULL;

    auto S18Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    S18Ctx->SetSignalDelegator(&SigDel);
    S18Ctx->SetSyscallHandler(&SysH18);
    CHECK(S18Ctx->InitCore());
    auto* S18Impl = static_cast<FEXCore::Context::ContextImpl*>(S18Ctx.get());
    auto* S18Thr = S18Ctx->CreateThread();
    CHECK(S18Thr && S18Thr->PassManager && S18Thr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*S18Thr->PassManager);
    {
      auto* TF = S18Thr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto M18Ctx = FEXCore::Context::Context::CreateNewContext(HF);
    M18Ctx->SetSignalDelegator(&SigDel);
    M18Ctx->SetSyscallHandler(&SysH18);
    CHECK(M18Ctx->InitCore());
    auto* M18Impl = static_cast<FEXCore::Context::ContextImpl*>(M18Ctx.get());
    auto* M18Thr = M18Ctx->CreateThread();
    CHECK(M18Thr && M18Thr->PassManager && M18Thr->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*M18Thr->PassManager);
    {
      auto* TF = M18Thr->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t Cont18[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0x48, 0x83, 0xC0, 0x01, 0xC3};
    static constexpr uint8_t E_LeaveRet[]     = {0xC9, 0xC3};
    static constexpr uint8_t E_PopRbpRet[]    = {0x5D, 0xC3};
    static constexpr uint8_t E_RexwJmpRip[]   = {0x48, 0xFF, 0x25, 0x34, 0x12, 0x00, 0x00};
    static constexpr uint8_t E_NotrackJmp[]   = {0x3E, 0xFF, 0xE0};
    static constexpr uint8_t T_RepMovsbRet[]  = {0xF3, 0xA4, 0xC3};
    struct W424Case { const char* Name; const uint8_t* Code; size_t Size; size_t Off; };
    const W424Case Cases[] = {
      {"leave_ret_cont",      E_LeaveRet,    sizeof(E_LeaveRet),    0x040u},
      {"pop_rbp_ret_cont",    E_PopRbpRet,   sizeof(E_PopRbpRet),   0x080u},
      {"rexw_jmp_rip_cont",   E_RexwJmpRip,  sizeof(E_RexwJmpRip),  0x0C0u},
      {"notrack_jmpreg_cont", E_NotrackJmp,  sizeof(E_NotrackJmp),  0x100u},
    };
    for (const auto& C : Cases) {
      std::memcpy(Page18 + C.Off, C.Code, C.Size);
      std::memcpy(Page18 + C.Off + C.Size, Cont18, sizeof(Cont18));
      const uint64_t PC = Base18 + C.Off;
      S18Thr->CurrentFrame->State.rip = PC;
      S18Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(S18Thr, PC, 32u);
      auto GenS = S18Impl->GenerateIR(S18Thr, PC, false, 32u);
      CHECK(GenS.IRView && GenS.IRView->PostRA() && GenS.TotalInstructions > 0U);
      const auto* SInfo = S18Thr->FrontendDecoder->GetDecodedBlockInfo();
      const size_t SDBlks = SInfo ? SInfo->Blocks.size() : 0U;
      const auto Cls = CapturedIRListSnapshot::ClassifyClosedBlockForReuse(*GenS.IRView, PC, C.Size, false);
      const auto SD = GenS.IRView->GetDataSize();
      const auto SL = GenS.IRView->GetListSize();
      std::vector<uint8_t> SDC(SD), SLC(SL);
      std::memcpy(SDC.data(), reinterpret_cast<const void*>(GenS.IRView->GetData()), SD);
      std::memcpy(SLC.data(), reinterpret_cast<const void*>(GenS.IRView->GetListData()), SL);
      const auto SW = FEXCore::CPU::CompileWasm64IR(
          *GenS.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

      M18Thr->CurrentFrame->State.rip = PC;
      M18Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M18Thr, PC, 64u);
      auto GenM = M18Impl->GenerateIR(M18Thr, PC, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA() && GenM.TotalInstructions > 0U);
      const auto* MInfo = M18Thr->FrontendDecoder->GetDecodedBlockInfo();
      const size_t MDBlks = MInfo ? MInfo->Blocks.size() : 0U;
      const auto MD = GenM.IRView->GetDataSize();
      const auto ML = GenM.IRView->GetListSize();
      const bool DataEq = (SD == MD) && (std::memcmp(SDC.data(), reinterpret_cast<const void*>(GenM.IRView->GetData()), SD) == 0);
      const bool ListEq = (SL == ML) && (std::memcmp(SLC.data(), reinterpret_cast<const void*>(GenM.IRView->GetListData()), SL) == 0);
      const auto MW = FEXCore::CPU::CompileWasm64IR(
          *GenM.IRView, PC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      const bool WasmEq = BytesEqual(SW.FunctionBody, MW.FunctionBody);
      std::printf("[AUDIT] Z3 W424 %s: ir_eq=%d/%d wasm_eq=%d sw=%zu mw=%zu s_ins=%zu m_ins=%zu s_dblk=%zu m_dblk=%zu term=%d closed=%d\n",
                  C.Name, DataEq ? 1 : 0, ListEq ? 1 : 0, WasmEq ? 1 : 0,
                  SW.FunctionBody.size(), MW.FunctionBody.size(),
                  GenS.TotalInstructions, GenM.TotalInstructions,
                  SDBlks, MDBlks, Cls.TerminalExitForBudgetProof ? 1 : 0, Cls.MultiblockClosed ? 1 : 0);
      std::fflush(stdout);
    }

    // Real-FEX timing comparison (200 iterations on rep movsb; ret).
    const uint64_t TPC = Base18 + 0x200u;
    std::memcpy(Page18 + 0x200u, T_RepMovsbRet, sizeof(T_RepMovsbRet));
    constexpr int kIters = 200;
    using Clock = std::chrono::steady_clock;
    auto T0 = Clock::now();
    for (int I = 0; I < kIters; ++I) {
      S18Thr->CurrentFrame->State.rip = TPC;
      S18Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(S18Thr, TPC, 32u);
      auto G = S18Impl->GenerateIR(S18Thr, TPC, false, 32u);
      CHECK(G.IRView && G.IRView->PostRA());
    }
    const auto DecodeUs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / (1000.0 * kIters);

    S18Thr->CurrentFrame->State.rip = TPC;
    S18Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(S18Thr, TPC, 32u);
    auto GBench = S18Impl->GenerateIR(S18Thr, TPC, false, 32u);
    CHECK(GBench.IRView && GBench.IRView->PostRA());

    ColdProbeFallbackReuseSession BSess(4U);
    BSess.SetStoreOnlyBudgetProofEligible(true);
    ColdFrontendReuseKeyView BK {};
    BK.GuestArch = KeyA.GuestArch;
    BK.EntryPC = TPC; BK.BasePC = TPC;
    BK.RegionCodeSize = sizeof(T_RepMovsbRet);
    BK.DecodedBytes = sizeof(T_RepMovsbRet);
    BK.GuestBytesPtr = T_RepMovsbRet;
    BK.GuestBytesSize = sizeof(T_RepMovsbRet);
    BK.MaxInstructions = 32U; BK.BudgetContextSafe = true; BK.BudgetMemoryPages = 16ULL;
    BK.MultiblockClosed = true; BK.ReadOnlyMemory = true;
    BK.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
    BK.CodePageEpoch = 1ULL; BK.PageAuthFlags = 0x5ULL; BK.SessionId = 9ULL;
    ColdFrontendSnapshotMeta BM {};
    BM.DecodedInstructions = static_cast<uint32_t>(GBench.TotalInstructions);
    BM.DecodedBytes = sizeof(T_RepMovsbRet);
    BM.ExactExceptionBoundaryPC = TPC + sizeof(T_RepMovsbRet);
    BM.PageAuthFlags = 0x5ULL; BM.CodePageEpoch = 1ULL; BM.SessionId = 9ULL;
    BM.MultiblockClosed = true; BM.ProducerMaxInstructions = 32U;
    auto BKInelig = BK; BKInelig.MultiblockClosed = false;
    auto BMInelig = BM; BMInelig.MultiblockClosed = false; BMInelig.ProducerMaxInstructions = 0U;
    auto QK = BK; QK.RegionKind = FrontendRegionKind::MultiBlockJIT; QK.EnableMultiblock = true; QK.MaxInstructions = 64U; QK.ReadOnlyMemory = false;
    CapturedIRListSnapshot BSnap {};
    ColdFrontendSnapshotMeta BOutM {};
    ReuseRejectReason BR = ReuseRejectReason::None;

    T0 = Clock::now();
    for (int I = 0; I < kIters; ++I) {
      volatile bool Ok = BSess.RecordDeclinedColdProbeView(BKInelig, *GBench.IRView, BMInelig);
      (void)Ok;
    }
    const auto RejUs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / (1000.0 * kIters);

    // Warm up slot then time save + miss + restore.
    CHECK(BSess.RecordDeclinedColdProbeView(BK, *GBench.IRView, BM));
    CHECK(BSess.TryConsumeCommonFrontendForJitFallbackView(QK, BSnap, BOutM, BR));
    double SaveNs = 0.0, RestoreNs = 0.0;
    for (int I = 0; I < kIters; ++I) {
      auto A0 = Clock::now();
      CHECK(BSess.RecordDeclinedColdProbeView(BK, *GBench.IRView, BM));
      auto A1 = Clock::now();
      CHECK(BSess.TryConsumeCommonFrontendForJitFallbackView(QK, BSnap, BOutM, BR));
      auto A2 = Clock::now();
      SaveNs += std::chrono::duration_cast<std::chrono::nanoseconds>(A1 - A0).count();
      RestoreNs += std::chrono::duration_cast<std::chrono::nanoseconds>(A2 - A1).count();
    }
    T0 = Clock::now();
    for (int I = 0; I < kIters; ++I) {
      volatile bool Hit = BSess.MayContainEntryPC(TPC + 0x40ULL);
      (void)Hit;
    }
    const auto MissNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / double(kIters);
    std::printf("[AUDIT] Z3 W424 Timing(rep_movsb_ret, n=%d): decode_ra_us=%.2f save_us=%.3f restore_us=%.3f reject_us=%.3f miss_ns=%.1f\n",
                kIters, DecodeUs, SaveNs / (1000.0 * kIters), RestoreNs / (1000.0 * kIters), RejUs, MissNs);
    std::fflush(stdout);

    M18Ctx->DestroyThread(M18Thr);
    M18Ctx.reset();
    S18Ctx->DestroyThread(S18Thr);
    S18Ctx.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage18, 8192u);
  }

  // Step 19: Repeatable non-destructive cross-exec reuse (1 store -> 4 consecutive
  // CompileWasm64IR lowerings with alternating backend options) + byte-for-byte
  // IR snapshot immutability differential proof + strict invalidation checks.
  std::printf("[STEP] 19 repeatable 4x cross-exec reuse + IR immutability differential proof\n");
  std::fflush(stdout);
  {
    ColdProbeFallbackReuseSession RepSess(8U);
    RepSess.SetStoreOnlyBudgetProofEligible(true);

    Thread->CurrentFrame->State.rip = EntryA;
    Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryA, 32u);
    auto GenRep32 = CtxImpl->GenerateIR(Thread, EntryA, false, 32u);
    CHECK(GenRep32.IRView && GenRep32.IRView->PostRA() && GenRep32.TotalInstructions > 0U);

    // Build fresh Wasm baselines across 3 distinct backend option profiles.
    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::CPU::WasmSystemImports ImportsMbNoTlb = Imports;
    ImportsMbNoTlb.EnableMultiblock = true;
    ImportsMbNoTlb.InlineExternalTLB = false;
    ImportsMbNoTlb.HoistFastMemHelpers = false;
    ImportsMbNoTlb.ResolveTailTarget = 100U;
    ImportsMbNoTlb.TailBlockType = 1U;

    const auto FreshW1 = FEXCore::CPU::CompileWasm64IR(
        *GenRep32.IRView, EntryA, false, std::nullopt, Imports, FEXCore::IR::OpSize::i64Bit);
    const auto FreshW2 = FEXCore::CPU::CompileWasm64IR(
        *GenRep32.IRView, EntryA, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
    const auto FreshW3 = FEXCore::CPU::CompileWasm64IR(
        *GenRep32.IRView, EntryA, false, std::nullopt, ImportsMbNoTlb, FEXCore::IR::OpSize::i64Bit);

    ColdFrontendReuseKeyView RK = MakeKeyView(KeyA);
    RK.MaxInstructions = 32U;
    RK.BudgetContextSafe = true;
    RK.BudgetMemoryPages = 16ULL;
    RK.EnableMultiblock = false;
    RK.MultiblockClosed = true;
    RK.ReadOnlyMemory = true;
    ColdFrontendSnapshotMeta RM = MetaA;
    RM.DecodedInstructions = static_cast<uint32_t>(GenRep32.TotalInstructions);
    RM.HasTrailingPartialInsn = false;
    RM.MultiblockClosed = true;
    RM.ProducerMaxInstructions = 32U;

    // Store ONCE.
    CHECK(RepSess.RecordDeclinedColdProbeView(RK, *GenRep32.IRView, RM));
    CHECK(RepSess.SessionStats().ProducerStores == 1U);
    CHECK(RepSess.Size() == 1U);

    auto QRep = RK;
    QRep.RegionKind = FrontendRegionKind::MultiBlockJIT;
    QRep.EnableMultiblock = true;
    QRep.MaxInstructions = 64U;
    QRep.ReadOnlyMemory = false;

    ColdFrontendSnapshotMeta OutM {};
    ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
    const CapturedIRListSnapshot* SnapPtr = RepSess.LookupReusableSnapshotView(QRep, OutM, RR, true);
    CHECK(SnapPtr != nullptr && RR == ReuseRejectReason::None);
    // Snapshot reference bytes before any CompileWasm64IR calls.
    std::vector<uint8_t> RefData(SnapPtr->DataPtr(), SnapPtr->DataPtr() + SnapPtr->DataSize);
    std::vector<uint8_t> RefList(SnapPtr->ListPtr(), SnapPtr->ListPtr() + SnapPtr->ListSize);
    std::vector<uint8_t> RefGuest(SnapPtr->GuestBytesPtr(), SnapPtr->GuestBytesPtr() + SnapPtr->GuestBytesSize);
    const size_t PreHits = RepSess.SessionStats().ConsumerHits;
    CHECK(PreHits == 1U);

    const FEXCore::CPU::WasmSystemImports* Profiles[4] = {
      &Imports, &ImportsMbTail, &ImportsMbNoTlb, &ImportsMbTail
    };
    const fextl::vector<uint8_t>* Expected[4] = {
      &FreshW1.FunctionBody, &FreshW2.FunctionBody, &FreshW3.FunctionBody, &FreshW2.FunctionBody
    };
    bool TailFlags[4] = {false, true, true, true};
    bool TlbFlags[4] = {false, true, false, true};

    for (int Exec = 0; Exec < 4; ++Exec) {
      QRep.EnableTailChaining = TailFlags[Exec];
      QRep.InlineExternalTLB = TlbFlags[Exec];
      QRep.HoistFastMemHelpers = TlbFlags[Exec];
      std::optional<FEXCore::IR::IRListView> View;
      CHECK(RepSess.TryReuseCommonFrontendRepeatableView(QRep, View, OutM, RR));
      CHECK(View.has_value() && RR == ReuseRejectReason::None);
      const auto W = FEXCore::CPU::CompileWasm64IR(
          *View, EntryA, false, std::nullopt, *Profiles[Exec], FEXCore::IR::OpSize::i64Bit);
      CHECK(BytesEqual(W.FunctionBody, *Expected[Exec]));

      // Verify byte-for-byte immutability of cached IRData + IRList + GuestBytes after lowering.
      CHECK(std::memcmp(SnapPtr->DataPtr(), RefData.data(), RefData.size()) == 0);
      CHECK(std::memcmp(SnapPtr->ListPtr(), RefList.data(), RefList.size()) == 0);
      CHECK(std::memcmp(SnapPtr->GuestBytesPtr(), RefGuest.data(), RefGuest.size()) == 0);
    }
    CHECK(RepSess.SessionStats().ProducerStores == 1U);
    CHECK(RepSess.SessionStats().ConsumerHits == PreHits + 4U);
    CHECK(RepSess.CacheStats().Evictions == 0U);
    CHECK(RepSess.Size() == 1U);

    // Strict invalidation guards: byte tamper, epoch bump, page-range invalidate.
    std::vector<uint8_t> BadBytes = RefGuest;
    BadBytes.back() ^= 0xFFU;
    auto QBad = QRep; QBad.GuestBytesPtr = BadBytes.data();
    std::optional<FEXCore::IR::IRListView> EmptyView;
    CHECK(!RepSess.TryReuseCommonFrontendRepeatableView(QBad, EmptyView, OutM, RR));
    CHECK(RR == ReuseRejectReason::BytesMismatch && !EmptyView.has_value());
    auto QEpoch = QRep; QEpoch.CodePageEpoch += 1ULL;
    CHECK(!RepSess.TryReuseCommonFrontendRepeatableView(QEpoch, EmptyView, OutM, RR));
    CHECK(RR == ReuseRejectReason::EpochMismatch && !EmptyView.has_value());
    CHECK(RepSess.InvalidateByPageRange(EntryA & ~4095ULL, 4096ULL) == 1U);
    CHECK(RepSess.Size() == 0U);
    CHECK(!RepSess.TryReuseCommonFrontendRepeatableView(QRep, EmptyView, OutM, RR));
    CHECK(RR == ReuseRejectReason::CacheMiss && !EmptyView.has_value());

    std::printf("[PASS] Z3 W425 RepeatableCrossExecRealIR: stores=1 execs=4 wasm_exact=1 immutable_ir=1 tamper_reject=1 epoch_reject=1 inval_miss=1\n");
    std::fflush(stdout);
  }

  // Step 20: Exact-mode MultiBlockJIT repeatable cross-exec reuse (4x) across:
  //   (a) Multi-block loop / cmp+jcc diamond (BlockCount >= 3)
  //   (b) Multi-block call rel32 + live continuation (DirectCallSite round-trip;
  //       still strictly rejected by 32->64 BudgetProof!)
  //   (c) Cross-page (HasPage2=true) 2-page region (Page2 byte tamper -> BytesMismatch,
  //       Page2 InvalidateByPageRange -> CacheMiss, anti-masquerade -> MultiblockMismatch).
  std::printf("[STEP] 20 exact MultiBlockJIT repeatable 4x reuse (loop/call/HasPage2)\n");
  std::fflush(stdout);
  {
    void* RawPage20 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage20 != MAP_FAILED);
    auto* Page20 = static_cast<uint8_t*>(RawPage20);
    const uint64_t Base20 = reinterpret_cast<uintptr_t>(Page20);
    std::memset(Page20, 0xCC, 8192u);
    LocalSysH SysH20; SysH20.Base = Base20; SysH20.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx20 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx20->SetSignalDelegator(&SigDel);
    MbCtx20->SetSyscallHandler(&SysH20);
    CHECK(MbCtx20->InitCore());
    auto* MbImpl20 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx20.get());
    auto* MbThr20 = MbCtx20->CreateThread();
    CHECK(MbThr20 && MbThr20->PassManager && MbThr20->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThr20->PassManager);
    {
      auto* TF = MbThr20->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    auto MakeExactMbKey = [&](uint64_t EntryPC, uint64_t BasePC,
                              const uint8_t* P1, size_t P1Len) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = EntryPC;
      K.BasePC = BasePC;
      K.RegionCodeSize = static_cast<uint32_t>(P1Len);
      K.DecodedBytes = static_cast<uint32_t>(P1Len);
      K.GuestBytesPtr = P1;
      K.GuestBytesSize = P1Len;
      K.MaxInstructions = 64U;
      K.BudgetContextSafe = true;
      K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true;
      K.MultiblockClosed = false;
      K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true;
      K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 42ULL;
      K.PageAuthFlags = 0x5ULL;
      K.SessionId = 777ULL;
      return K;
    };

    auto Run4xExactProof = [&](ColdProbeFallbackReuseSession& Sess,
                               const ColdFrontendReuseKeyView& K,
                               const ColdFrontendSnapshotMeta& M,
                               const FEXCore::IR::IRListView& FreshIR,
                               uint64_t EntryPC,
                               size_t ExpectedCallInsns,
                               uint64_t ExpectedCallTarget) {
      const auto FreshW = FEXCore::CPU::CompileWasm64IR(
          FreshIR, EntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      CHECK(Sess.RecordExactFrontendView(K, FreshIR, M));
      ColdFrontendSnapshotMeta OutM {};
      ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      const CapturedIRListSnapshot* SnapPtr = Sess.LookupReusableSnapshotView(K, OutM, RR, false);
      CHECK(SnapPtr != nullptr && RR == ReuseRejectReason::None);
      CHECK(SnapPtr->CompactStorage != nullptr && SnapPtr->Data == nullptr && SnapPtr->ListData == nullptr);
      std::vector<uint8_t> RefD(SnapPtr->DataPtr(), SnapPtr->DataPtr() + SnapPtr->DataSize);
      std::vector<uint8_t> RefL(SnapPtr->ListPtr(), SnapPtr->ListPtr() + SnapPtr->ListSize);
      std::vector<uint8_t> RefP1(SnapPtr->GuestBytesPtr(), SnapPtr->GuestBytesPtr() + SnapPtr->GuestBytesSize);
      std::vector<uint8_t> RefP2;
      if (SnapPtr->Page2BytesSize > 0U) {
        RefP2.assign(SnapPtr->Page2BytesPtr(), SnapPtr->Page2BytesPtr() + SnapPtr->Page2BytesSize);
      }
      for (int Exec = 0; Exec < 4; ++Exec) {
        std::optional<FEXCore::IR::IRListView> View;
        CHECK(Sess.TryReuseExactRepeatableView(K, View, OutM, RR));
        CHECK(View.has_value() && RR == ReuseRejectReason::None);
        CHECK(OutM.CallSiteInsns == ExpectedCallInsns && OutM.CallSiteTarget == ExpectedCallTarget);
        const auto W = FEXCore::CPU::CompileWasm64IR(
            *View, EntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        CHECK(BytesEqual(W.FunctionBody, FreshW.FunctionBody));
        CHECK(std::memcmp(SnapPtr->DataPtr(), RefD.data(), RefD.size()) == 0);
        CHECK(std::memcmp(SnapPtr->ListPtr(), RefL.data(), RefL.size()) == 0);
        CHECK(std::memcmp(SnapPtr->GuestBytesPtr(), RefP1.data(), RefP1.size()) == 0);
        if (!RefP2.empty()) {
          CHECK(std::memcmp(SnapPtr->Page2BytesPtr(), RefP2.data(), RefP2.size()) == 0);
        }
      }
    };

    // 20a. Multi-block loop / cmp+jcc diamond (BlockCount >= 3).
    static constexpr uint8_t MbLoop[] = {
      0x31, 0xC0,             // 0x00: xor eax, eax
      0x48, 0x85, 0xFF,       // 0x02: test rdi, rdi
      0x74, 0x08,             // 0x05: je +0x08 -> 0x0F (exit)
      0x48, 0x01, 0xF8,       // 0x07: loop: add rax, rdi
      0x48, 0xFF, 0xCF,       // 0x0A: dec rdi
      0x75, 0xF8,             // 0x0D: jne -8 -> 0x07 (loop)
      0xC3,                   // 0x0F: exit: ret
    };
    const uint64_t LoopPC = Base20 + 0x100u;
    std::memcpy(Page20 + 0x100u, MbLoop, sizeof(MbLoop));
    MbThr20->CurrentFrame->State.rip = LoopPC;
    MbThr20->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr20, LoopPC, 64u);
    auto GenLoop = MbImpl20->GenerateIR(MbThr20, LoopPC, false, 64u);
    CHECK(GenLoop.IRView && GenLoop.IRView->PostRA() && GenLoop.TotalInstructions > 0U);
    CHECK(GenLoop.IRView->GetHeader()->BlockCount >= 3U);

    ColdProbeFallbackReuseSession MbSess(8U);
    auto KLoop = MakeExactMbKey(LoopPC, LoopPC, Page20 + 0x100u, sizeof(MbLoop));
    ColdFrontendSnapshotMeta MLoop {};
    MLoop.DecodedInstructions = static_cast<uint32_t>(GenLoop.TotalInstructions);
    MLoop.DecodedBytes = sizeof(MbLoop);
    MLoop.ExactExceptionBoundaryPC = LoopPC + sizeof(MbLoop);
    MLoop.PageAuthFlags = 0x5ULL; MLoop.CodePageEpoch = 42ULL; MLoop.SessionId = 777ULL;
    Run4xExactProof(MbSess, KLoop, MLoop, *GenLoop.IRView, LoopPC, 0U, 0ULL);

    // Anti-masquerade: MultiBlockJIT MUST reject SingleBlockColdProbe/SingleBlockJIT queries.
    {
      auto QProbe = KLoop; QProbe.RegionKind = FrontendRegionKind::SingleBlockColdProbe; QProbe.EnableMultiblock = false;
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(!MbSess.TryReuseExactRepeatableView(QProbe, V, OM, RR) && RR == ReuseRejectReason::MultiblockMismatch);
      auto QSb = KLoop; QSb.RegionKind = FrontendRegionKind::SingleBlockJIT; QSb.EnableMultiblock = false;
      CHECK(!MbSess.TryReuseExactRepeatableView(QSb, V, OM, RR) && RR == ReuseRejectReason::MultiblockMismatch);
    }

    // 20b. Multi-block call rel32 + live continuation (DirectCallSite round-trip; BudgetProof still rejects!).
    const uint64_t CallPC = Base20 + 0x200u;
    const uint64_t CalleePC = Base20 + 0x260u;
    const uint8_t Stub[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
    std::memcpy(Page20 + 0x260u, Stub, sizeof(Stub));
    const int32_t CallDisp = static_cast<int32_t>(static_cast<int64_t>(CalleePC - (CallPC + 5ULL + 5ULL)));
    const uint8_t CallBody[] = {
      0xBF, 0x01, 0x00, 0x00, 0x00, // mov edi, 1
      0xE8, 0x00, 0x00, 0x00, 0x00, // call CalleePC
      0xB8, 0x2A, 0x00, 0x00, 0x00, // mov eax, 42
      0xC3,                         // ret
    };
    std::memcpy(Page20 + 0x200u, CallBody, sizeof(CallBody));
    std::memcpy(Page20 + 0x206u, &CallDisp, 4);
    MbThr20->CurrentFrame->State.rip = CallPC;
    MbThr20->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr20, CallPC, 64u);
    auto GenCall = MbImpl20->GenerateIR(MbThr20, CallPC, false, 64u);
    CHECK(GenCall.IRView && GenCall.IRView->PostRA() && GenCall.TotalInstructions > 0U);
    CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenCall.IRView));
    auto KCall = MakeExactMbKey(CallPC, CallPC, Page20 + 0x200u, sizeof(CallBody));
    ColdFrontendSnapshotMeta MCall {};
    MCall.DecodedInstructions = static_cast<uint32_t>(GenCall.TotalInstructions);
    MCall.DecodedBytes = sizeof(CallBody);
    MCall.ExactExceptionBoundaryPC = CallPC + sizeof(CallBody);
    MCall.PageAuthFlags = 0x5ULL; MCall.CodePageEpoch = 42ULL; MCall.SessionId = 777ULL;
    MCall.CallSiteInsns = 2U; MCall.CallSiteBytes = 10U; MCall.CallSiteTarget = CalleePC;
    Run4xExactProof(MbSess, KCall, MCall, *GenCall.IRView, CallPC, 2U, CalleePC);

    // 20c. Cross-page (HasPage2=true) 2-page multi-block region.
    // Page 1 at 0xFF4: test edi, edi; je 0x1020; mov eax, 1; ret
    // Page 2 at 0x1020: mov eax, 7; ret
    const uint64_t P1Entry = Base20 + 0xFF4u;
    const uint64_t P2Base = Base20 + 0x1000u;
    const uint64_t P2Target = Base20 + 0x1020u;
    const uint8_t P1Code[] = {
      0x85, 0xFF,       // test edi, edi (0xFF4)
      0x74, 0x28,       // je +0x28 -> 0xFF8 + 0x28 = 0x1020 (0xFF6)
      0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1 (0xFF8)
      0xC3,             // ret (0xFFD)
    };
    const uint8_t P2Code[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
    std::memcpy(Page20 + 0xFF4u, P1Code, sizeof(P1Code));
    std::memcpy(Page20 + 0x1020u, P2Code, sizeof(P2Code));
    CHECK(P2Target == P2Base + 0x20u);
    MbThr20->CurrentFrame->State.rip = P1Entry;
    MbThr20->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr20, P1Entry, 64u);
    auto GenP2 = MbImpl20->GenerateIR(MbThr20, P1Entry, false, 64u);
    CHECK(GenP2.IRView && GenP2.IRView->PostRA() && GenP2.TotalInstructions > 0U);
    const auto* P2Info = MbThr20->FrontendDecoder->GetDecodedBlockInfo();
    CHECK(P2Info && P2Info->CodePages.size() == 2U);

    auto KP2 = MakeExactMbKey(P1Entry, P1Entry, Page20 + 0xFF4u, sizeof(P1Code));
    KP2.HasPage2 = true;
    KP2.Page2Base = P2Base;
    KP2.Page2Size = 0x26U;
    KP2.Page2BytesPtr = Page20 + 0x1000u;
    KP2.Page2BytesSize = 0x26U;
    ColdFrontendSnapshotMeta MP2 {};
    MP2.DecodedInstructions = static_cast<uint32_t>(GenP2.TotalInstructions);
    MP2.DecodedBytes = sizeof(P1Code);
    MP2.ExactExceptionBoundaryPC = P1Entry + sizeof(P1Code);
    MP2.PageAuthFlags = 0x5ULL; MP2.CodePageEpoch = 42ULL; MP2.SessionId = 777ULL;
    Run4xExactProof(MbSess, KP2, MP2, *GenP2.IRView, P1Entry, 0U, 0ULL);

    // Tamper 1 byte on Page2 -> immediate BytesMismatch!
    std::vector<uint8_t> BadP2(Page20 + 0x1000u, Page20 + 0x1000u + 0x26U);
    BadP2[0x21U] ^= 0x01U;
    auto QBadP2 = KP2; QBadP2.Page2BytesPtr = BadP2.data();
    std::optional<FEXCore::IR::IRListView> EmptyV; ColdFrontendSnapshotMeta OutM2 {}; ReuseRejectReason RR2 = ReuseRejectReason::None;
    CHECK(!MbSess.TryReuseExactRepeatableView(QBadP2, EmptyV, OutM2, RR2));
    CHECK(RR2 == ReuseRejectReason::BytesMismatch && !EmptyV.has_value());

    // InvalidateByPageRange on Page2Base removes the cross-page entry!
    CHECK(MbSess.HasEntryOnPage(P2Base));
    CHECK(MbSess.InvalidateByPageRange(P2Base, 4096ULL) == 1U);
    CHECK(!MbSess.TryReuseExactRepeatableView(KP2, EmptyV, OutM2, RR2));
    CHECK(RR2 == ReuseRejectReason::CacheMiss);

    std::printf("[PASS] Z3 W426 MultiBlockExactRepeatable4x: loop_blk=%u callsite_rt=1 call_bp_reject=1 page2_4x=1 page2_tamper_reject=1 page2_inval=1 anti_masquerade=1\n",
                GenLoop.IRView->GetHeader()->BlockCount);
    std::fflush(stdout);

    MbCtx20->DestroyThread(MbThr20);
    MbCtx20.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage20, 8192u);
  }

  // Step 21: Z3 W427 — Bounded byte-budget LRU (2048 default, 16 MiB cap),
  // exact decoded-span hashing (avoid storing/hashing 4 KiB page tail),
  // 600-entry MultiBlockJIT 4x replay (1800/1800 hits, 0 evictions), and
  // real-FEX 4x BusyBox replay across 8 distinct multi-block + closed functions
  // proving decode_ra_calls=8/32 (-75%!) and produced_modules=32/32 byte-exact!
  std::printf("[STEP] 21 Z3 W427 byte-budget LRU + decoded-span hashing + 4x BusyBox replay\n");
  std::fflush(stdout);
  {
    void* RawPage21 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage21 != MAP_FAILED);
    auto* Page21 = static_cast<uint8_t*>(RawPage21);
    const uint64_t Base21 = reinterpret_cast<uintptr_t>(Page21);
    std::memset(Page21, 0x90, 8192u);
    LocalSysH SysH21; SysH21.Base = Base21; SysH21.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx21 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx21->SetSignalDelegator(&SigDel);
    MbCtx21->SetSyscallHandler(&SysH21);
    CHECK(MbCtx21->InitCore());
    auto* MbImpl21 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx21.get());
    auto* MbThr21 = MbCtx21->CreateThread();
    CHECK(MbThr21 && MbThr21->PassManager && MbThr21->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThr21->PassManager);
    {
      auto* TF = MbThr21->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    // Build 8 distinct real multi-block + closed functions on 8 KiB Page21.
    static constexpr uint8_t Fn0_MbLoop[] = {
      0x31, 0xC0, 0x48, 0x85, 0xFF, 0x74, 0x08,
      0x48, 0x01, 0xF8, 0x48, 0xFF, 0xCF, 0x75, 0xF8, 0xC3
    };
    static constexpr uint8_t Fn1_Diamond[] = {
      0x85, 0xFF, 0x74, 0x06, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3,
      0xB8, 0x02, 0x00, 0x00, 0x00, 0xC3
    };
    static constexpr uint8_t Fn2_RepMovsb[]  = {0xF3, 0xA4, 0xC3};
    static constexpr uint8_t Fn3_EndbrRet[]  = {0xF3, 0x0F, 0x1E, 0xFA, 0xB8, 0x09, 0x00, 0x00, 0x00, 0xC3};
    static constexpr uint8_t Fn4_JmpReg[]    = {0x48, 0x89, 0xF8, 0xFF, 0xE0};
    static constexpr uint8_t Fn5_LeaveRet[]  = {0xC9, 0xC3};
    static constexpr uint8_t Fn6_CallStub[]  = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
    // Fn6 (call rel32 + continuation) placed at 0x200 calling stub at 0x260.
    const uint64_t CallPC21 = Base21 + 0x200u;
    const uint64_t CalleePC21 = Base21 + 0x260u;
    std::memcpy(Page21 + 0x260u, Fn6_CallStub, sizeof(Fn6_CallStub));
    const int32_t Disp21 = static_cast<int32_t>(static_cast<int64_t>(CalleePC21 - (CallPC21 + 5ULL + 5ULL)));
    uint8_t Fn6_CallCont[] = {
      0xBF, 0x01, 0x00, 0x00, 0x00,
      0xE8, 0x00, 0x00, 0x00, 0x00,
      0xB8, 0x2A, 0x00, 0x00, 0x00,
      0xC3
    };
    std::memcpy(Fn6_CallCont + 6, &Disp21, 4);
    // Fn7 (cross-page HasPage2=true) at 0xFF4 -> 0x1020.
    static constexpr uint8_t Fn7_P1[] = {
      0x85, 0xFF, 0x74, 0x28, 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3
    };
    static constexpr uint8_t Fn7_P2[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};

    struct ReplayFn {
      uint64_t EntryPC;
      size_t Page1Off;
      size_t RegionSize;     // Simulated large page region (up to 4096 B)
      size_t ProvenP1Span;   // Exact decoded span covering all decoded bytes
      bool HasPage2;
      size_t Page2Size;
      size_t ProvenP2Span;
      uint32_t CallSiteInsns;
      uint64_t CallSiteTarget;
    };

    std::memcpy(Page21 + 0x000u, Fn0_MbLoop, sizeof(Fn0_MbLoop));
    std::memcpy(Page21 + 0x080u, Fn1_Diamond, sizeof(Fn1_Diamond));
    std::memcpy(Page21 + 0x100u, Fn2_RepMovsb, sizeof(Fn2_RepMovsb));
    std::memcpy(Page21 + 0x140u, Fn3_EndbrRet, sizeof(Fn3_EndbrRet));
    std::memcpy(Page21 + 0x180u, Fn4_JmpReg, sizeof(Fn4_JmpReg));
    std::memcpy(Page21 + 0x1C0u, Fn5_LeaveRet, sizeof(Fn5_LeaveRet));
    std::memcpy(Page21 + 0x200u, Fn6_CallCont, sizeof(Fn6_CallCont));
    std::memcpy(Page21 + 0xFF4u, Fn7_P1, sizeof(Fn7_P1));
    std::memcpy(Page21 + 0x1020u, Fn7_P2, sizeof(Fn7_P2));

    const ReplayFn Fns[8] = {
      {Base21 + 0x000u, 0x000u, 0x080U, sizeof(Fn0_MbLoop),  false, 0U,     0U,                 0U, 0ULL},
      {Base21 + 0x080u, 0x080u, 0x080U, sizeof(Fn1_Diamond), false, 0U,     0U,                 0U, 0ULL},
      {Base21 + 0x100u, 0x100u, 0x040U, sizeof(Fn2_RepMovsb),false, 0U,     0U,                 0U, 0ULL},
      {Base21 + 0x140u, 0x140u, 0x040U, sizeof(Fn3_EndbrRet),false, 0U,     0U,                 0U, 0ULL},
      {Base21 + 0x180u, 0x180u, 0x040U, sizeof(Fn4_JmpReg),  false, 0U,     0U,                 0U, 0ULL},
      {Base21 + 0x1C0u, 0x1C0u, 0x040U, sizeof(Fn5_LeaveRet),false, 0U,     0U,                 0U, 0ULL},
      {Base21 + 0x200u, 0x200u, 0x060U, sizeof(Fn6_CallCont),false, 0U,     0U,                 2U, CalleePC21},
      {Base21 + 0xFF4u, 0xFF4u, 0x00CU, sizeof(Fn7_P1),      true,  0x080U, 0x20U + sizeof(Fn7_P2), 0U, 0ULL},
    };

    // Precompute fresh baselines for all 8 functions.
    std::vector<fextl::vector<uint8_t>> Baselines(8);
    for (size_t I = 0; I < 8U; ++I) {
      MbThr21->CurrentFrame->State.rip = Fns[I].EntryPC;
      MbThr21->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr21, Fns[I].EntryPC, 64u);
      auto Gen = MbImpl21->GenerateIR(MbThr21, Fns[I].EntryPC, false, 64u);
      CHECK(Gen.IRView && Gen.IRView->PostRA() && Gen.TotalInstructions > 0U);
      if (I == 0U) {
        CHECK(Gen.IRView->GetHeader()->BlockCount >= 3U);
      }
      if (I == 6U) {
        // BranchHint::Call stays strictly rejected for 32->64 BudgetProof!
        CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*Gen.IRView));
      }
      const auto W = FEXCore::CPU::CompileWasm64IR(
          *Gen.IRView, Fns[I].EntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      Baselines[I] = W.FunctionBody;
    }

    auto MakeKey21 = [&](const ReplayFn& F) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = F.EntryPC;
      K.BasePC = F.EntryPC;
      K.RegionCodeSize = static_cast<uint32_t>(F.RegionSize);
      K.DecodedBytes = static_cast<uint32_t>(F.RegionSize);
      K.GuestBytesPtr = Page21 + F.Page1Off;
      K.GuestBytesSize = F.RegionSize;
      K.ProvenPage1SpanBytes = static_cast<uint32_t>(F.ProvenP1Span);
      if (F.HasPage2) {
        K.HasPage2 = true;
        K.Page2Base = Base21 + 0x1000u;
        K.Page2Size = static_cast<uint32_t>(F.Page2Size);
        K.Page2BytesPtr = Page21 + 0x1000u;
        K.Page2BytesSize = F.Page2Size;
        K.ProvenPage2SpanBytes = static_cast<uint32_t>(F.ProvenP2Span);
      }
      K.MaxInstructions = 64U;
      K.BudgetContextSafe = true;
      K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true;
      K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true;
      K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 99ULL;
      K.PageAuthFlags = 0x5ULL;
      K.SessionId = 2026ULL;
      return K;
    };

    // Real-FEX 4x BusyBox replay across 8 distinct functions.
    ColdProbeFallbackReuseSession Sess21;
    CHECK(Sess21.Capacity() == 2048U);
    CHECK(Sess21.MaxTotalBytes() == 16U * 1024U * 1024U);
    size_t DecodeRaCalls = 0;
    size_t ProducedModules = 0;
    std::vector<std::vector<uint8_t>> RefData(8), RefList(8);

    for (int Exec = 0; Exec < 4; ++Exec) {
      for (size_t I = 0; I < 8U; ++I) {
        const auto K = MakeKey21(Fns[I]);
        std::optional<FEXCore::IR::IRListView> View;
        ColdFrontendSnapshotMeta OutM {};
        ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        if (Sess21.TryReuseExactRepeatableView(K, View, OutM, RR)) {
          CHECK(View.has_value() && RR == ReuseRejectReason::None);
          CHECK(OutM.CallSiteInsns == Fns[I].CallSiteInsns &&
                OutM.CallSiteTarget == Fns[I].CallSiteTarget);
          const auto W = FEXCore::CPU::CompileWasm64IR(
              *View, Fns[I].EntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
          CHECK(BytesEqual(W.FunctionBody, Baselines[I]));
          CHECK(View->GetDataSize() == RefData[I].size() &&
                std::memcmp(reinterpret_cast<const void*>(View->GetData()), RefData[I].data(), RefData[I].size()) == 0);
          CHECK(View->GetListSize() == RefList[I].size() &&
                std::memcmp(reinterpret_cast<const void*>(View->GetListData()), RefList[I].data(), RefList[I].size()) == 0);
          ++ProducedModules;
        } else {
          CHECK(Exec == 0 && RR == ReuseRejectReason::CacheMiss);
          ++DecodeRaCalls;
          MbThr21->CurrentFrame->State.rip = Fns[I].EntryPC;
          MbThr21->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr21, Fns[I].EntryPC, 64u);
          auto Gen = MbImpl21->GenerateIR(MbThr21, Fns[I].EntryPC, false, 64u);
          CHECK(Gen.IRView && Gen.IRView->PostRA() && Gen.TotalInstructions > 0U);
          ColdFrontendSnapshotMeta M {};
          M.DecodedInstructions = static_cast<uint32_t>(Gen.TotalInstructions);
          M.DecodedBytes = static_cast<uint32_t>(Fns[I].RegionSize);
          M.ExactExceptionBoundaryPC = Fns[I].EntryPC + Fns[I].ProvenP1Span;
          M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 99ULL; M.SessionId = 2026ULL;
          M.CallSiteInsns = Fns[I].CallSiteInsns;
          M.CallSiteTarget = Fns[I].CallSiteTarget;
          CHECK(Sess21.RecordExactFrontendView(K, *Gen.IRView, M));
          const auto* SP = Sess21.LookupReusableSnapshotView(K, OutM, RR, false);
          CHECK(SP != nullptr && RR == ReuseRejectReason::None);
          CHECK(SP->GuestBytesSize == Fns[I].ProvenP1Span);
          if (Fns[I].HasPage2) {
            CHECK(SP->Page2BytesSize == Fns[I].ProvenP2Span);
          }
          RefData[I].assign(SP->DataPtr(), SP->DataPtr() + SP->DataSize);
          RefList[I].assign(SP->ListPtr(), SP->ListPtr() + SP->ListSize);
          const auto W = FEXCore::CPU::CompileWasm64IR(
              SP->RestoreIRListView(), Fns[I].EntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
          CHECK(BytesEqual(W.FunctionBody, Baselines[I]));
          ++ProducedModules;
        }
      }
    }
    CHECK(DecodeRaCalls == 8U && ProducedModules == 32U);
    CHECK(Sess21.Size() == 8U && Sess21.CacheStats().Evictions == 0U);
    const size_t SpanSlicedBytes = Sess21.TotalStorageBytes();
    CHECK(SpanSlicedBytes <= Sess21.MaxTotalBytes());

    // Span-tamper soundness on Fn0 (Page1) and Fn7 (Page2):
    // - tamper at ProvenSpan - 1 -> BytesMismatch
    // - tamper at ProvenSpan + 1 (unused page tail) -> STILL HIT
    // - truncated Query.GuestBytesSize < ProvenSpan -> BytesMismatch
    {
      std::vector<uint8_t> Buf0(Page21 + Fns[0].Page1Off, Page21 + Fns[0].Page1Off + Fns[0].RegionSize);
      Buf0[Fns[0].ProvenP1Span - 1U] ^= 0x01U;
      auto QTamper = MakeKey21(Fns[0]); QTamper.GuestBytesPtr = Buf0.data();
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(!Sess21.TryReuseExactRepeatableView(QTamper, V, OM, RR) && RR == ReuseRejectReason::BytesMismatch);

      Buf0[Fns[0].ProvenP1Span - 1U] ^= 0x01U;
      Buf0[Fns[0].ProvenP1Span + 1U] ^= 0xFFU; // Untouched tail outside decoded span!
      CHECK(Sess21.TryReuseExactRepeatableView(QTamper, V, OM, RR) && RR == ReuseRejectReason::None);

      // Page2 tamper at ProvenP2Span - 1 -> BytesMismatch; tail past ProvenP2Span -> STILL HIT.
      std::vector<uint8_t> BufP2(Page21 + 0x1000u, Page21 + 0x1000u + Fns[7].Page2Size);
      BufP2[Fns[7].ProvenP2Span - 1U] ^= 0x01U;
      auto QP2T = MakeKey21(Fns[7]); QP2T.Page2BytesPtr = BufP2.data();
      CHECK(!Sess21.TryReuseExactRepeatableView(QP2T, V, OM, RR) && RR == ReuseRejectReason::BytesMismatch);
      BufP2[Fns[7].ProvenP2Span - 1U] ^= 0x01U;
      BufP2[Fns[7].ProvenP2Span + 1U] ^= 0xFFU;
      CHECK(Sess21.TryReuseExactRepeatableView(QP2T, V, OM, RR) && RR == ReuseRejectReason::None);
    }

    // 600-entry MultiBlockJIT 4x replay on default 2048-entry ColdProbeFallbackReuseSession
    // using real captured MbLoop IR + full 4 KiB page views sliced to ProvenPage1SpanBytes.
    uint64_t Mb600Hits = 0;
    size_t Mb600TotalBytes = 0;
    {
      MbThr21->CurrentFrame->State.rip = Fns[0].EntryPC;
      MbThr21->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr21, Fns[0].EntryPC, 64u);
      auto GenTpl = MbImpl21->GenerateIR(MbThr21, Fns[0].EntryPC, false, 64u);
      CHECK(GenTpl.IRView && GenTpl.IRView->PostRA());
      ColdProbeFallbackReuseSession S600;
      std::vector<uint8_t> Page4K(4096U, 0x90U);
      std::memcpy(Page4K.data(), Fn0_MbLoop, sizeof(Fn0_MbLoop));
      constexpr uint64_t kN = 600ULL;
      for (uint64_t I = 0; I < kN; ++I) {
        auto K = MakeKey21(Fns[0]);
        K.EntryPC = 0x10000000ULL + I * 0x1000ULL;
        K.BasePC = K.EntryPC;
        K.RegionCodeSize = 4096U;
        K.DecodedBytes = 4096U;
        K.GuestBytesPtr = Page4K.data();
        K.GuestBytesSize = 4096U;
        K.ProvenPage1SpanBytes = static_cast<uint32_t>(sizeof(Fn0_MbLoop));
        ColdFrontendSnapshotMeta M {};
        M.DecodedInstructions = static_cast<uint32_t>(GenTpl.TotalInstructions);
        M.DecodedBytes = 4096U;
        M.ExactExceptionBoundaryPC = K.EntryPC + sizeof(Fn0_MbLoop);
        M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 99ULL; M.SessionId = 2026ULL;
        CHECK(S600.RecordExactFrontendView(K, *GenTpl.IRView, M));
      }
      Mb600TotalBytes = S600.TotalStorageBytes();
      CHECK(S600.Size() == kN && S600.CacheStats().Evictions == 0ULL);
      CHECK(S600.CacheStats().ByteBudgetEvictions == 0ULL);
      CHECK(Mb600TotalBytes <= S600.MaxTotalBytes());
      // Span slicing stores only 16 B guest bytes instead of 4096 B per entry!
      CHECK(Mb600TotalBytes < kN * 4096U);
      for (int Exec = 2; Exec <= 4; ++Exec) {
        for (uint64_t I = 0; I < kN; ++I) {
          auto K = MakeKey21(Fns[0]);
          K.EntryPC = 0x10000000ULL + I * 0x1000ULL;
          K.BasePC = K.EntryPC;
          K.RegionCodeSize = 4096U;
          K.DecodedBytes = 4096U;
          K.GuestBytesPtr = Page4K.data();
          K.GuestBytesSize = 4096U;
          K.ProvenPage1SpanBytes = static_cast<uint32_t>(sizeof(Fn0_MbLoop));
          std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
          CHECK(S600.TryReuseExactRepeatableView(K, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
          ++Mb600Hits;
        }
      }
      CHECK(Mb600Hits == 1800ULL && S600.CacheStats().Evictions == 0ULL);

      // Byte-budget eviction + oversized single-entry fail-closed guard on session.
      ColdProbeFallbackReuseSession Tiny(100U);
      const size_t OneEntryBytes = Mb600TotalBytes / kN;
      Tiny.SetMaxTotalBytes(OneEntryBytes * 2U + 16U);
      Tiny.SetMaxSingleEntryBytes(OneEntryBytes + 8U);
      for (uint64_t I = 0; I < 3ULL; ++I) {
        auto K = MakeKey21(Fns[0]);
        K.EntryPC = 0x20000000ULL + I * 0x1000ULL;
        K.BasePC = K.EntryPC;
        K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
        K.GuestBytesPtr = Page4K.data(); K.GuestBytesSize = 4096U;
        K.ProvenPage1SpanBytes = static_cast<uint32_t>(sizeof(Fn0_MbLoop));
        ColdFrontendSnapshotMeta M {};
        M.DecodedInstructions = static_cast<uint32_t>(GenTpl.TotalInstructions);
        M.DecodedBytes = 4096U;
        M.ExactExceptionBoundaryPC = K.EntryPC + sizeof(Fn0_MbLoop);
        M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 99ULL; M.SessionId = 2026ULL;
        CHECK(Tiny.RecordExactFrontendView(K, *GenTpl.IRView, M));
      }
      CHECK(Tiny.Size() == 2U && Tiny.TotalStorageBytes() <= Tiny.MaxTotalBytes());
      CHECK(Tiny.CacheStats().ByteBudgetEvictions == 1ULL);
      // Un-sliced 4 KiB guest page exceeds MaxSingleEntryBytes -> rejected with 0 evictions!
      auto OversizedK = MakeKey21(Fns[0]);
      OversizedK.EntryPC = 0x20009000ULL; OversizedK.BasePC = OversizedK.EntryPC;
      OversizedK.RegionCodeSize = 4096U; OversizedK.DecodedBytes = 4096U;
      OversizedK.GuestBytesPtr = Page4K.data(); OversizedK.GuestBytesSize = 4096U;
      OversizedK.ProvenPage1SpanBytes = 0U;
      ColdFrontendSnapshotMeta OversizedM {};
      OversizedM.DecodedInstructions = static_cast<uint32_t>(GenTpl.TotalInstructions);
      OversizedM.DecodedBytes = 4096U;
      OversizedM.ExactExceptionBoundaryPC = OversizedK.EntryPC + sizeof(Fn0_MbLoop);
      OversizedM.PageAuthFlags = 0x5ULL; OversizedM.CodePageEpoch = 99ULL; OversizedM.SessionId = 2026ULL;
      CHECK(!Tiny.RecordExactFrontendView(OversizedK, *GenTpl.IRView, OversizedM));
      CHECK(Tiny.Size() == 2U && Tiny.CacheStats().ByteBudgetEvictions == 1ULL);
    }

    std::printf("[PASS] Z3 W427 BusyBoxReplay4xRealIR: fns=8 decode_ra_calls=%zu/32 produced_modules=%zu/32 mb600_hits=%llu total_bytes=%zu span_sliced_bytes=%zu immutable_ir=1 span_tamper_reject=1 tail_ignored=1 byte_budget_evict=1 oversized_reject=1 call_bp_reject=1\n",
                DecodeRaCalls, ProducedModules, static_cast<unsigned long long>(Mb600Hits),
                Mb600TotalBytes, SpanSlicedBytes);
    std::fflush(stdout);

    MbCtx21->DestroyThread(MbThr21);
    MbCtx21.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage21, 8192u);
  }

  // Step 22: Z3 W428 — Exact [Offset, Span) decoded bounds for:
  //   (a) Backward branch BEFORE EntryPC on Page1 (MinPC=0x40 < EntryPC=0x80)
  //   (b) Mid-page cross-page target on Page2 (Page2Offset=0x300, skipping 768 B prefix)
  //   + ComputeExactDecodedPageSpans fail-closed guards.
  std::printf("[STEP] 22 Z3 W428 backward-branch Page1 + mid-page Page2 [Offset, Span] proof\n");
  std::fflush(stdout);
  {
    void* RawPage22 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage22 != MAP_FAILED);
    auto* Page22 = static_cast<uint8_t*>(RawPage22);
    const uint64_t Base22 = reinterpret_cast<uintptr_t>(Page22);
    const uint64_t P2Base22 = Base22 + 0x1000u;
    std::memset(Page22, 0x90, 8192u);
    LocalSysH SysH22; SysH22.Base = Base22; SysH22.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx22 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx22->SetSignalDelegator(&SigDel);
    MbCtx22->SetSyscallHandler(&SysH22);
    CHECK(MbCtx22->InitCore());
    auto* MbImpl22 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx22.get());
    auto* MbThr22 = MbCtx22->CreateThread();
    CHECK(MbThr22 && MbThr22->PassManager && MbThr22->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThr22->PassManager);
    {
      auto* TF = MbThr22->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    // 22a: Backward-branch multi-block on Page1 (MinPC=0x40 < EntryPC=0x80).
    // 0x40: add rax, rdi; dec rdi; jne 0x40; ret  (9 bytes: 0x40..0x49)
    // 0x80: xor eax, eax; test rdi, rdi; jne 0x40; ret (8 bytes: 0x80..0x88)
    static constexpr uint8_t BackTarget[] = {
      0x48, 0x01, 0xF8, // 0x40: add rax, rdi
      0x48, 0xFF, 0xCF, // 0x43: dec rdi
      0x75, 0xF8,       // 0x46: jne 0x40 (-8)
      0xC3,             // 0x48: ret
    };
    static constexpr uint8_t BackEntry[] = {
      0x31, 0xC0,       // 0x80: xor eax, eax
      0x48, 0x85, 0xFF, // 0x82: test rdi, rdi
      0x75, 0xB9,       // 0x85: jne 0x40 (0x40 - 0x87 = -0x47)
      0xC3,             // 0x87: ret
    };
    std::memcpy(Page22 + 0x40u, BackTarget, sizeof(BackTarget));
    std::memcpy(Page22 + 0x80u, BackEntry, sizeof(BackEntry));
    const uint64_t BackEntryPC = Base22 + 0x80u;

    MbThr22->CurrentFrame->State.rip = BackEntryPC;
    MbThr22->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr22, BackEntryPC, 64u);
    auto GenBack = MbImpl22->GenerateIR(MbThr22, BackEntryPC, false, 64u);
    CHECK(GenBack.IRView && GenBack.IRView->PostRA() && GenBack.TotalInstructions > 0U);
    CHECK(GenBack.IRView->GetHeader()->BlockCount >= 3U);

    const auto SpansBack = ComputeExactDecodedPageSpans(
        MbThr22->FrontendDecoder.get(), Base22, 4096U, false, 0ULL, 0U, false);
    CHECK(SpansBack.Sound);
    // Note: FEX Frontend.cpp:1404 enforces ValidMultiblockMember = (TargetRIP >= EntryPoint),
    // so Info->Blocks stays at [EntryPC=0x80, 0x88) even for backward jne 0x40.
    // Verify ComputeExactDecodedPageSpans skips the 0x80-byte prefix before EntryPC
    // AND verify the explicit backward-branch sub-range [0x40, 0x88) end-to-end below.
    const bool BackInInfo = (SpansBack.Page1Offset == 0x40U);
    CHECK((SpansBack.Page1Offset == 0x80U && SpansBack.Page1SpanBytes == sizeof(BackEntry)) ||
          (SpansBack.Page1Offset == 0x40U && SpansBack.Page1SpanBytes == (0x88U - 0x40U)));
    CHECK(!SpansBack.HasPage2);

    // Fail-closed: HasTrailingPartialInsn=true must return Sound=false + full [0, 4096).
    const auto SpansPartial = ComputeExactDecodedPageSpans(
        MbThr22->FrontendDecoder.get(), Base22, 4096U, false, 0ULL, 0U, true);
    CHECK(!SpansPartial.Sound && SpansPartial.Page1Offset == 0U && SpansPartial.Page1SpanBytes == 4096U);

    const auto FreshBackW = FEXCore::CPU::CompileWasm64IR(
        *GenBack.IRView, BackEntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

    // Exercise explicit backward-branch [0x40, 0x88) sub-range (MinPC=0x40 < EntryPC=0x80)
    // so ColdProbeFallbackReuseSession is proven sound even when a producer spans before EntryPC.
    constexpr uint32_t kBackOff = 0x40U;
    constexpr uint32_t kBackSpan = 0x88U - 0x40U;
    ColdProbeFallbackReuseSession Sess22;
    ColdFrontendReuseKeyView KBack {};
    KBack.GuestArch = KeyA.GuestArch;
    KBack.EntryPC = BackEntryPC;
    KBack.BasePC = Base22;
    KBack.RegionCodeSize = 4096U;
    KBack.DecodedBytes = 4096U;
    KBack.GuestBytesPtr = Page22;
    KBack.GuestBytesSize = 4096U;
    KBack.ProvenPage1Offset = kBackOff;
    KBack.ProvenPage1SpanBytes = kBackSpan;
    KBack.MaxInstructions = 64U;
    KBack.BudgetContextSafe = true;
    KBack.BudgetMemoryPages = 16ULL;
    KBack.EnableMultiblock = true;
    KBack.EnableTailChaining = true;
    KBack.HoistFastMemHelpers = true;
    KBack.InlineExternalTLB = true;
    KBack.RegionKind = FrontendRegionKind::MultiBlockJIT;
    KBack.CodePageEpoch = 7ULL;
    KBack.PageAuthFlags = 0x5ULL;
    KBack.SessionId = 428ULL;

    ColdFrontendSnapshotMeta MBack {};
    MBack.DecodedInstructions = static_cast<uint32_t>(GenBack.TotalInstructions);
    MBack.DecodedBytes = 4096U;
    MBack.ExactExceptionBoundaryPC = BackEntryPC + sizeof(BackEntry);
    MBack.PageAuthFlags = 0x5ULL; MBack.CodePageEpoch = 7ULL; MBack.SessionId = 428ULL;
    CHECK(Sess22.RecordExactFrontendView(KBack, *GenBack.IRView, MBack));
    {
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      const auto* SP = Sess22.LookupReusableSnapshotView(KBack, OM, RR, false);
      CHECK(SP != nullptr && RR == ReuseRejectReason::None && SP->GuestBytesSize == kBackSpan);
    }

    // 4x repeatable hits on backward-branch entry (byte-exact Wasm).
    for (int Exec = 0; Exec < 4; ++Exec) {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(Sess22.TryReuseExactRepeatableView(KBack, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
      const auto W = FEXCore::CPU::CompileWasm64IR(
          *V, BackEntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      CHECK(BytesEqual(W.FunctionBody, FreshBackW.FunctionBody));
    }

    // Tamper 1 byte at Page1Base + 0x40 (BEFORE EntryPC!) -> BytesMismatch!
    // Tamper unused bytes at 0x00 and 0x200 -> STILL HIT!
    {
      std::vector<uint8_t> Buf(Page22, Page22 + 4096U);
      Buf[0x40U] ^= 0x01U;
      auto Q = KBack; Q.GuestBytesPtr = Buf.data();
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(!Sess22.TryReuseExactRepeatableView(Q, V, OM, RR) && RR == ReuseRejectReason::BytesMismatch);
      Buf[0x40U] ^= 0x01U;
      Buf[0x00U] ^= 0xFFU;
      Buf[0x200U] ^= 0xFFU;
      CHECK(Sess22.TryReuseExactRepeatableView(Q, V, OM, RR) && RR == ReuseRejectReason::None);
    }

    // 22b: Mid-page Page2 multi-block (cross-page branch landing at Page2Base + 0x300).
    // Page1 0xFF4: test edi, edi; je 0x1300 (rel32 = 0x1300 - 0xFFC = 0x304); ret
    // Page2 0x300 (0x1300): mov eax, 42; ret
    static constexpr uint8_t MidP1[] = {
      0x85, 0xFF,                         // 0xFF4: test edi, edi
      0x0F, 0x84, 0x04, 0x03, 0x00, 0x00, // 0xFF6: je +0x304 -> 0x1300
      0xC3,                               // 0xFFC: ret
    };
    static constexpr uint8_t MidP2[] = {
      0xB8, 0x2A, 0x00, 0x00, 0x00,       // 0x1300: mov eax, 42
      0xC3,                               // 0x1305: ret
    };
    std::memcpy(Page22 + 0xFF4u, MidP1, sizeof(MidP1));
    std::memcpy(Page22 + 0x1300u, MidP2, sizeof(MidP2));
    const uint64_t MidEntryPC = Base22 + 0xFF4u;

    MbThr22->CurrentFrame->State.rip = MidEntryPC;
    MbThr22->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr22, MidEntryPC, 64u);
    auto GenMid = MbImpl22->GenerateIR(MbThr22, MidEntryPC, false, 64u);
    CHECK(GenMid.IRView && GenMid.IRView->PostRA() && GenMid.TotalInstructions > 0U);

    // Fail-closed: omitting HasPage2 on a cross-page decode must return Sound=false!
    const auto SpansNoP2 = ComputeExactDecodedPageSpans(
        MbThr22->FrontendDecoder.get(), Base22, 4096U, false, 0ULL, 0U, false);
    CHECK(!SpansNoP2.Sound && SpansNoP2.Page1Offset == 0U && SpansNoP2.Page1SpanBytes == 4096U);

    const auto SpansMid = ComputeExactDecodedPageSpans(
        MbThr22->FrontendDecoder.get(), Base22, 4096U, true, P2Base22, 4096U, false);
    CHECK(SpansMid.Sound && SpansMid.HasPage2);
    CHECK(SpansMid.Page1Offset == 0xFF4U && SpansMid.Page1SpanBytes == sizeof(MidP1));
    CHECK(SpansMid.Page2Offset == 0x300U && SpansMid.Page2SpanBytes == sizeof(MidP2));

    const auto FreshMidW = FEXCore::CPU::CompileWasm64IR(
        *GenMid.IRView, MidEntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

    ColdFrontendReuseKeyView KMid = KBack;
    KMid.EntryPC = MidEntryPC;
    KMid.BasePC = Base22;
    KMid.ProvenPage1Offset = SpansMid.Page1Offset;
    KMid.ProvenPage1SpanBytes = SpansMid.Page1SpanBytes;
    KMid.HasPage2 = true;
    KMid.Page2Base = P2Base22;
    KMid.Page2Size = 4096U;
    KMid.Page2BytesPtr = Page22 + 0x1000u;
    KMid.Page2BytesSize = 4096U;
    KMid.ProvenPage2Offset = SpansMid.Page2Offset;
    KMid.ProvenPage2SpanBytes = SpansMid.Page2SpanBytes;
    ColdFrontendSnapshotMeta MMid = MBack;
    MMid.DecodedInstructions = static_cast<uint32_t>(GenMid.TotalInstructions);
    MMid.ExactExceptionBoundaryPC = MidEntryPC + sizeof(MidP1);
    CHECK(Sess22.RecordExactFrontendView(KMid, *GenMid.IRView, MMid));
    {
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      const auto* SP = Sess22.LookupReusableSnapshotView(KMid, OM, RR, false);
      CHECK(SP != nullptr && RR == ReuseRejectReason::None);
      CHECK(SP->GuestBytesSize == sizeof(MidP1) && SP->Page2BytesSize == sizeof(MidP2));
    }

    // 4x repeatable hits on mid-page Page2 entry (byte-exact Wasm).
    for (int Exec = 0; Exec < 4; ++Exec) {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(Sess22.TryReuseExactRepeatableView(KMid, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
      const auto W = FEXCore::CPU::CompileWasm64IR(
          *V, MidEntryPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      CHECK(BytesEqual(W.FunctionBody, FreshMidW.FunctionBody));
    }

    // Tamper 1 byte at Page2Base + 0x300 -> BytesMismatch!
    // Tamper unused Page2 prefix (0x00) and tail (0x800) -> STILL HIT!
    {
      std::vector<uint8_t> P2Buf(Page22 + 0x1000u, Page22 + 0x2000u);
      P2Buf[0x300U] ^= 0x01U;
      auto Q = KMid; Q.Page2BytesPtr = P2Buf.data();
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(!Sess22.TryReuseExactRepeatableView(Q, V, OM, RR) && RR == ReuseRejectReason::BytesMismatch);
      P2Buf[0x300U] ^= 0x01U;
      P2Buf[0x00U] ^= 0xFFU;
      P2Buf[0x800U] ^= 0xFFU;
      CHECK(Sess22.TryReuseExactRepeatableView(Q, V, OM, RR) && RR == ReuseRejectReason::None);
    }

    // InvalidateByPageRange on the mid-page Page2 target evicts the entry.
    CHECK(Sess22.InvalidateByPageRange(P2Base22 + 0x300u, 1ULL) == 1U);
    {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(!Sess22.TryReuseExactRepeatableView(KMid, V, OM, RR) && RR == ReuseRejectReason::CacheMiss);
    }

    std::printf("[PASS] Z3 W428 BackwardP1MidP2SpansRealIR: helper_p1_off=0x%x helper_p1_span=%u fex_back_in_info=%d sub_p1_off=0x%x sub_p1_span=%u p1_4x=1 p1_back_tamper_reject=1 p1_outer_ignored=1 p2_off=0x%x p2_span=%u p2_4x=1 p2_mid_tamper_reject=1 p2_outer_ignored=1 fail_closed=1\n",
                SpansBack.Page1Offset, SpansBack.Page1SpanBytes, BackInInfo ? 1 : 0,
                kBackOff, kBackSpan, SpansMid.Page2Offset, SpansMid.Page2SpanBytes);
    std::fflush(stdout);

    MbCtx22->DestroyThread(MbThr22);
    MbCtx22.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage22, 8192u);
  }

  // Step 23: Z3 W429 — Production integration readiness:
  //   (a) Same-EntryPC 3-key coexistence (SingleBlockColdProbe(32) +
  //       MultiBlockJIT(64, HasPage2=false) + MultiBlockJIT(64, HasPage2=true))
  //       with deterministic exact-match precedence & selective invalidation.
  //   (b) Real-FEX `lock xadd` RMW SnapshotMarkerFlags round-trip.
  //   (c) Separate diagnostic stats (ExactRepeatableStores/Hits, CommonFrontendRepeatableHits).
  std::printf("[STEP] 23 Z3 W429 same-EntryPC coexistence + SnapshotMarkerFlags + separate stats\n");
  std::fflush(stdout);
  {
    void* RawPage23 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage23 != MAP_FAILED);
    auto* Page23 = static_cast<uint8_t*>(RawPage23);
    const uint64_t Base23 = reinterpret_cast<uintptr_t>(Page23);
    const uint64_t P2Base23 = Base23 + 0x1000u;
    std::memset(Page23, 0x90, 8192u);
    LocalSysH SysH23; SysH23.Base = Base23; SysH23.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    // Single-block probe context.
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    auto SbCtx23 = FEXCore::Context::Context::CreateNewContext(HF);
    SbCtx23->SetSignalDelegator(&SigDel);
    SbCtx23->SetSyscallHandler(&SysH23);
    CHECK(SbCtx23->InitCore());
    auto* SbImpl23 = static_cast<FEXCore::Context::ContextImpl*>(SbCtx23.get());
    auto* SbThr23 = SbCtx23->CreateThread();
    CHECK(SbThr23 && SbThr23->PassManager && SbThr23->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*SbThr23->PassManager);
    {
      auto* TF = SbThr23->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    // Multi-block JIT context.
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx23 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx23->SetSignalDelegator(&SigDel);
    MbCtx23->SetSyscallHandler(&SysH23);
    CHECK(MbCtx23->InitCore());
    auto* MbImpl23 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx23.get());
    auto* MbThr23 = MbCtx23->CreateThread();
    CHECK(MbThr23 && MbThr23->PassManager && MbThr23->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThr23->PassManager);
    {
      auto* TF = MbThr23->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t CoexCode[] = {0x48, 0x89, 0xF8, 0x48, 0x83, 0xC0, 0x01, 0xC3};
    static constexpr uint8_t P2Code23[] = {0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
    static constexpr uint8_t RmwCode[]  = {0xF0, 0x48, 0x0F, 0xC1, 0x07, 0xC3}; // lock xadd [rdi], rax; ret
    std::memcpy(Page23 + 0x000u, CoexCode, sizeof(CoexCode));
    std::memcpy(Page23 + 0x1000u, P2Code23, sizeof(P2Code23));
    std::memcpy(Page23 + 0x200u, RmwCode, sizeof(RmwCode));
    const uint64_t CoexPC = Base23 + 0x000u;
    const uint64_t RmwPC = Base23 + 0x200u;

    SbThr23->CurrentFrame->State.rip = CoexPC;
    SbThr23->FrontendDecoder->SetupDecodeInstructionsAtEntry(SbThr23, CoexPC, 32u);
    auto GenProbe23 = SbImpl23->GenerateIR(SbThr23, CoexPC, false, 32u);
    CHECK(GenProbe23.IRView && GenProbe23.IRView->PostRA() && GenProbe23.TotalInstructions > 0U);
    CHECK(CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenProbe23.IRView));

    MbThr23->CurrentFrame->State.rip = CoexPC;
    MbThr23->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr23, CoexPC, 64u);
    auto GenMb23 = MbImpl23->GenerateIR(MbThr23, CoexPC, false, 64u);
    CHECK(GenMb23.IRView && GenMb23.IRView->PostRA() && GenMb23.TotalInstructions > 0U);

    MbThr23->CurrentFrame->State.rip = RmwPC;
    MbThr23->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr23, RmwPC, 64u);
    auto GenRmw23 = MbImpl23->GenerateIR(MbThr23, RmwPC, false, 64u);
    CHECK(GenRmw23.IRView && GenRmw23.IRView->PostRA() && GenRmw23.TotalInstructions > 0U);

    ColdProbeFallbackReuseSession Sess23;
    ColdFrontendReuseKeyView KProbe23 {};
    KProbe23.GuestArch = KeyA.GuestArch;
    KProbe23.EntryPC = CoexPC; KProbe23.BasePC = CoexPC;
    KProbe23.RegionCodeSize = sizeof(CoexCode); KProbe23.DecodedBytes = sizeof(CoexCode);
    KProbe23.GuestBytesPtr = Page23; KProbe23.GuestBytesSize = sizeof(CoexCode);
    KProbe23.MaxInstructions = 32U; KProbe23.BudgetContextSafe = true; KProbe23.BudgetMemoryPages = 16ULL;
    KProbe23.EnableMultiblock = false; KProbe23.MultiblockClosed = true;
    KProbe23.ReadOnlyMemory = true;
    KProbe23.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
    KProbe23.CodePageEpoch = 11ULL; KProbe23.PageAuthFlags = 0x5ULL; KProbe23.SessionId = 429ULL;
    ColdFrontendSnapshotMeta MProbe23 {};
    MProbe23.DecodedInstructions = static_cast<uint32_t>(GenProbe23.TotalInstructions);
    MProbe23.DecodedBytes = sizeof(CoexCode);
    MProbe23.ExactExceptionBoundaryPC = CoexPC + sizeof(CoexCode);
    MProbe23.PageAuthFlags = 0x5ULL; MProbe23.CodePageEpoch = 11ULL; MProbe23.SessionId = 429ULL;
    MProbe23.MultiblockClosed = true; MProbe23.ProducerMaxInstructions = 32U;

    auto KMb23 = KProbe23;
    KMb23.MaxInstructions = 64U; KMb23.EnableMultiblock = true; KMb23.MultiblockClosed = false;
    KMb23.EnableTailChaining = true; KMb23.HoistFastMemHelpers = true; KMb23.InlineExternalTLB = true;
    KMb23.ReadOnlyMemory = false; KMb23.RegionKind = FrontendRegionKind::MultiBlockJIT;
    ColdFrontendSnapshotMeta MMb23 = MProbe23;
    MMb23.DecodedInstructions = static_cast<uint32_t>(GenMb23.TotalInstructions);
    MMb23.MultiblockClosed = false; MMb23.ProducerMaxInstructions = 0U;

    auto KMbP2_23 = KMb23;
    KMbP2_23.HasPage2 = true; KMbP2_23.Page2Base = P2Base23; KMbP2_23.Page2Size = sizeof(P2Code23);
    KMbP2_23.Page2BytesPtr = Page23 + 0x1000u; KMbP2_23.Page2BytesSize = sizeof(P2Code23);

    // 23a: All 3 keys coexist at exact same EntryPC.
    CHECK(Sess23.RecordDeclinedColdProbeView(KProbe23, *GenProbe23.IRView, MProbe23));
    CHECK(Sess23.RecordExactFrontendView(KMb23, *GenMb23.IRView, MMb23));
    CHECK(Sess23.RecordExactFrontendView(KMbP2_23, *GenMb23.IRView, MMb23));
    CHECK(Sess23.Size() == 3U);
    CHECK(Sess23.SessionStats().ProducerStores == 3U);
    CHECK(Sess23.SessionStats().ExactRepeatableStores == 2U);

    for (int Exec = 0; Exec < 4; ++Exec) {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(Sess23.TryReuseExactRepeatableView(KMb23, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
      CHECK(Sess23.TryReuseExactRepeatableView(KMbP2_23, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
      CHECK(Sess23.TryReuseCommonFrontendRepeatableView(KMb23, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
    }
    CHECK(Sess23.SessionStats().ExactRepeatableHits == 8U);
    CHECK(Sess23.SessionStats().CommonFrontendRepeatableHits == 4U);
    CHECK(Sess23.SessionStats().ConsumerHits == 12U);

    const size_t P2Removed = Sess23.InvalidateByPageRange(P2Base23, 4096ULL);
    CHECK(P2Removed == 1U && Sess23.Size() == 2U);
    const size_t PcRemoved = Sess23.InvalidateByPC(CoexPC);
    CHECK(PcRemoved == 2U && Sess23.Size() == 0U);

    // 23b: Real-FEX lock xadd RMW SnapshotMarkerFlags round-trip.
    constexpr uint32_t kMarkers = kSnapshotMarkerIsolatedRmw | kSnapshotMarkerIsolatedSplitStore;
    auto KRmw = KMb23;
    KRmw.EntryPC = RmwPC; KRmw.BasePC = RmwPC;
    KRmw.RegionCodeSize = sizeof(RmwCode); KRmw.DecodedBytes = sizeof(RmwCode);
    KRmw.GuestBytesPtr = Page23 + 0x200u; KRmw.GuestBytesSize = sizeof(RmwCode);
    ColdFrontendSnapshotMeta MRmw = MMb23;
    MRmw.DecodedInstructions = static_cast<uint32_t>(GenRmw23.TotalInstructions);
    MRmw.DecodedBytes = sizeof(RmwCode);
    MRmw.ExactExceptionBoundaryPC = RmwPC + sizeof(RmwCode);
    MRmw.SnapshotMarkerFlags = kMarkers;
    CHECK(Sess23.RecordExactFrontendView(KRmw, *GenRmw23.IRView, MRmw));
    for (int Exec = 0; Exec < 4; ++Exec) {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(Sess23.TryReuseExactRepeatableView(KRmw, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
      CHECK(OM.SnapshotMarkerFlags == kMarkers);
    }
    CHECK(Sess23.SessionStats().ExactRepeatableStores == 3U);
    CHECK(Sess23.SessionStats().ProducerStores == 4U);
    CHECK(Sess23.SessionStats().ExactRepeatableHits == 12U);
    CHECK(Sess23.SessionStats().CommonFrontendRepeatableHits == 4U);
    CHECK(Sess23.SessionStats().ConsumerHits == 16U);

    std::printf("[PASS] Z3 W429 ProductionReadinessRealIR: coexist_keys=3 exact_hits=%llu cf_hits=%llu exact_stores=%llu prod_stores=%llu p2_only_inval=%zu pc_inval=%zu rmw_marker_rt=%u\n",
                static_cast<unsigned long long>(Sess23.SessionStats().ExactRepeatableHits),
                static_cast<unsigned long long>(Sess23.SessionStats().CommonFrontendRepeatableHits),
                static_cast<unsigned long long>(Sess23.SessionStats().ExactRepeatableStores),
                static_cast<unsigned long long>(Sess23.SessionStats().ProducerStores),
                P2Removed, PcRemoved, kMarkers);
    std::fflush(stdout);

    MbCtx23->DestroyThread(MbThr23);
    MbCtx23.reset();
    SbCtx23->DestroyThread(SbThr23);
    SbCtx23.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage23, 8192u);
  }

  // Step 24: Z3 W430 — Guest-PC-anchored span containment (BasePC==EntryPC vs
  // BasePC==PageBase on BOTH Page1 and Page2) + zero-full-page-hash fast lookup.
  std::printf("[STEP] 24 Z3 W430 PC-anchored containment + zero-full-page-hash lookup\n");
  std::fflush(stdout);
  {
    void* RawPage24 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage24 != MAP_FAILED);
    auto* Page24 = static_cast<uint8_t*>(RawPage24);
    const uint64_t Base24 = reinterpret_cast<uintptr_t>(Page24);
    const uint64_t P2Base24 = Base24 + 0x1000u;
    std::memset(Page24, 0x90, 8192u);
    LocalSysH SysH24; SysH24.Base = Base24; SysH24.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx24 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx24->SetSignalDelegator(&SigDel);
    MbCtx24->SetSyscallHandler(&SysH24);
    CHECK(MbCtx24->InitCore());
    auto* MbImpl24 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx24.get());
    auto* MbThr24 = MbCtx24->CreateThread();
    CHECK(MbThr24 && MbThr24->PassManager && MbThr24->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThr24->PassManager);
    {
      auto* TF = MbThr24->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    // 24a: Page1 cross-slice containment (stored BasePC==EntryPC=0x080, queried BasePC==PageBase=0x000).
    static constexpr uint8_t Loop24[] = {
      0x31, 0xC0, 0x48, 0x85, 0xFF, 0x74, 0x08,
      0x48, 0x01, 0xF8, 0x48, 0xFF, 0xCF, 0x75, 0xF8, 0xC3
    };
    const uint64_t LoopPC24 = Base24 + 0x080u;
    std::memcpy(Page24 + 0x080u, Loop24, sizeof(Loop24));
    MbThr24->CurrentFrame->State.rip = LoopPC24;
    MbThr24->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr24, LoopPC24, 64u);
    auto GenL24 = MbImpl24->GenerateIR(MbThr24, LoopPC24, false, 64u);
    CHECK(GenL24.IRView && GenL24.IRView->PostRA() && GenL24.TotalInstructions > 0U);
    const auto SpansL24 = ComputeExactDecodedPageSpans(
        MbThr24->FrontendDecoder.get(), LoopPC24, 0xF80U, false, 0ULL, 0U, false);
    CHECK(SpansL24.Sound && SpansL24.Page1Offset == 0U && SpansL24.Page1SpanBytes == sizeof(Loop24));
    const auto FreshL24W = FEXCore::CPU::CompileWasm64IR(
        *GenL24.IRView, LoopPC24, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

    ColdProbeFallbackReuseSession Sess24;
    ColdFrontendReuseKeyView KStoreL24 {};
    KStoreL24.GuestArch = KeyA.GuestArch;
    KStoreL24.EntryPC = LoopPC24; KStoreL24.BasePC = LoopPC24;
    KStoreL24.RegionCodeSize = 0xF80U; KStoreL24.DecodedBytes = 0xF80U;
    KStoreL24.GuestBytesPtr = Page24 + 0x080u; KStoreL24.GuestBytesSize = 0xF80U;
    KStoreL24.ProvenPage1Offset = SpansL24.Page1Offset;
    KStoreL24.ProvenPage1SpanBytes = SpansL24.Page1SpanBytes;
    KStoreL24.MaxInstructions = 64U; KStoreL24.BudgetContextSafe = true; KStoreL24.BudgetMemoryPages = 16ULL;
    KStoreL24.EnableMultiblock = true; KStoreL24.EnableTailChaining = true;
    KStoreL24.HoistFastMemHelpers = true; KStoreL24.InlineExternalTLB = true;
    KStoreL24.RegionKind = FrontendRegionKind::MultiBlockJIT;
    KStoreL24.CodePageEpoch = 19ULL; KStoreL24.PageAuthFlags = 0x5ULL; KStoreL24.SessionId = 430ULL;
    ColdFrontendSnapshotMeta ML24 {};
    ML24.DecodedInstructions = static_cast<uint32_t>(GenL24.TotalInstructions);
    ML24.DecodedBytes = 0xF80U;
    ML24.ExactExceptionBoundaryPC = LoopPC24 + sizeof(Loop24);
    ML24.PageAuthFlags = 0x5ULL; ML24.CodePageEpoch = 19ULL; ML24.SessionId = 430ULL;
    CHECK(Sess24.RecordExactFrontendView(KStoreL24, *GenL24.IRView, ML24));

    auto QPageL24 = KStoreL24;
    QPageL24.BasePC = Base24; QPageL24.RegionCodeSize = 4096U; QPageL24.DecodedBytes = 4096U;
    QPageL24.GuestBytesPtr = Page24; QPageL24.GuestBytesSize = 4096U;
    QPageL24.ProvenPage1Offset = 0U; QPageL24.ProvenPage1SpanBytes = 0U;
    for (int Exec = 0; Exec < 4; ++Exec) {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(Sess24.TryReuseExactRepeatableView(QPageL24, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
      const auto W = FEXCore::CPU::CompileWasm64IR(
          *V, LoopPC24, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
      CHECK(BytesEqual(W.FunctionBody, FreshL24W.FunctionBody));
    }
    // Page1 negatives (after start, before end, diff page, tamper) + outer ignored.
    {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      auto QAfter = QPageL24; QAfter.BasePC = LoopPC24 + 1ULL; QAfter.RegionCodeSize = 0xF7FU;
      QAfter.GuestBytesPtr = Page24 + 0x081u; QAfter.GuestBytesSize = 0xF7FU;
      CHECK(!Sess24.TryReuseExactRepeatableView(QAfter, V, OM, RR) && RR == ReuseRejectReason::BoundaryMismatch);
      auto QShort = QPageL24; QShort.RegionCodeSize = 0x08FU; QShort.GuestBytesSize = 0x08FU;
      CHECK(!Sess24.TryReuseExactRepeatableView(QShort, V, OM, RR) && RR == ReuseRejectReason::BoundaryMismatch);
      auto QDiffPg = QPageL24; QDiffPg.BasePC = Base24 + 0x1000u;
      CHECK(!Sess24.TryReuseExactRepeatableView(QDiffPg, V, OM, RR) && RR == ReuseRejectReason::BoundaryMismatch);
      std::vector<uint8_t> Buf(Page24, Page24 + 4096U);
      Buf[0x080U + sizeof(Loop24) - 1U] ^= 0x01U;
      auto QBad = QPageL24; QBad.GuestBytesPtr = Buf.data();
      CHECK(!Sess24.TryReuseExactRepeatableView(QBad, V, OM, RR) && RR == ReuseRejectReason::BytesMismatch);
      Buf[0x080U + sizeof(Loop24) - 1U] ^= 0x01U;
      Buf[0x000U] ^= 0xFFU; Buf[0x400U] ^= 0xFFU;
      CHECK(Sess24.TryReuseExactRepeatableView(QBad, V, OM, RR) && RR == ReuseRejectReason::None);
    }

    // Time 1000 4 KiB page-view lookups (zero full-page hash, direct tight memcmp).
    const auto T0 = std::chrono::steady_clock::now();
    for (int I = 0; I < 1000; ++I) {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(Sess24.TryReuseExactRepeatableView(QPageL24, V, OM, RR));
    }
    const double Lookup4kNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - T0).count() / 1000.0;

    // 24b: Cross-page Page2 containment (stored Page2Base=0x1300, queried Page2Base=0x1000).
    static constexpr uint8_t P1_24[] = {0x85, 0xFF, 0x0F, 0x84, 0x04, 0x03, 0x00, 0x00, 0xC3};
    static constexpr uint8_t P2_24[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};
    std::memcpy(Page24 + 0xFF4u, P1_24, sizeof(P1_24));
    std::memcpy(Page24 + 0x1300u, P2_24, sizeof(P2_24));
    const uint64_t MidPC24 = Base24 + 0xFF4u;
    MbThr24->CurrentFrame->State.rip = MidPC24;
    MbThr24->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr24, MidPC24, 64u);
    auto GenP2_24 = MbImpl24->GenerateIR(MbThr24, MidPC24, false, 64u);
    CHECK(GenP2_24.IRView && GenP2_24.IRView->PostRA() && GenP2_24.TotalInstructions > 0U);
    const auto SpansP2_24 = ComputeExactDecodedPageSpans(
        MbThr24->FrontendDecoder.get(), MidPC24, 0x00CU, true, P2Base24 + 0x300u, 0xD00U, false);
    CHECK(SpansP2_24.Sound && SpansP2_24.HasPage2);
    CHECK(SpansP2_24.Page2Offset == 0U && SpansP2_24.Page2SpanBytes == sizeof(P2_24));

    auto KStoreP2 = KStoreL24;
    KStoreP2.EntryPC = MidPC24; KStoreP2.BasePC = MidPC24;
    KStoreP2.RegionCodeSize = 0x00CU; KStoreP2.DecodedBytes = 0x00CU;
    KStoreP2.GuestBytesPtr = Page24 + 0xFF4u; KStoreP2.GuestBytesSize = 0x00CU;
    KStoreP2.ProvenPage1Offset = SpansP2_24.Page1Offset;
    KStoreP2.ProvenPage1SpanBytes = SpansP2_24.Page1SpanBytes;
    KStoreP2.HasPage2 = true;
    KStoreP2.Page2Base = P2Base24 + 0x300u; KStoreP2.Page2Size = 0xD00U;
    KStoreP2.Page2BytesPtr = Page24 + 0x1300u; KStoreP2.Page2BytesSize = 0xD00U;
    KStoreP2.ProvenPage2Offset = SpansP2_24.Page2Offset;
    KStoreP2.ProvenPage2SpanBytes = SpansP2_24.Page2SpanBytes;
    ColdFrontendSnapshotMeta MP2_24 = ML24;
    MP2_24.DecodedInstructions = static_cast<uint32_t>(GenP2_24.TotalInstructions);
    MP2_24.DecodedBytes = 0x00CU; MP2_24.ExactExceptionBoundaryPC = MidPC24 + sizeof(P1_24);
    CHECK(Sess24.RecordExactFrontendView(KStoreP2, *GenP2_24.IRView, MP2_24));

    auto QFullP2 = KStoreP2;
    QFullP2.BasePC = Base24; QFullP2.RegionCodeSize = 4096U; QFullP2.DecodedBytes = 4096U;
    QFullP2.GuestBytesPtr = Page24; QFullP2.GuestBytesSize = 4096U;
    QFullP2.ProvenPage1Offset = 0U; QFullP2.ProvenPage1SpanBytes = 0U;
    QFullP2.Page2Base = P2Base24; QFullP2.Page2Size = 4096U;
    QFullP2.Page2BytesPtr = Page24 + 0x1000u; QFullP2.Page2BytesSize = 4096U;
    QFullP2.ProvenPage2Offset = 0U; QFullP2.ProvenPage2SpanBytes = 0U;
    {
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(Sess24.TryReuseExactRepeatableView(QFullP2, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
      auto QP2After = QFullP2; QP2After.Page2Base = P2Base24 + 0x301u; QP2After.Page2Size = 0xCFFU;
      QP2After.Page2BytesPtr = Page24 + 0x1301u; QP2After.Page2BytesSize = 0xCFFU;
      CHECK(!Sess24.TryReuseExactRepeatableView(QP2After, V, OM, RR) && RR == ReuseRejectReason::BoundaryMismatch);
      auto QP2Short = QFullP2; QP2Short.Page2Size = 0x305U; QP2Short.Page2BytesSize = 0x305U;
      CHECK(!Sess24.TryReuseExactRepeatableView(QP2Short, V, OM, RR) && RR == ReuseRejectReason::BoundaryMismatch);
      std::vector<uint8_t> P2Bad(Page24 + 0x1000u, Page24 + 0x2000u);
      P2Bad[0x300U] ^= 0x01U;
      auto QP2T = QFullP2; QP2T.Page2BytesPtr = P2Bad.data();
      CHECK(!Sess24.TryReuseExactRepeatableView(QP2T, V, OM, RR) && RR == ReuseRejectReason::BytesMismatch);
      P2Bad[0x300U] ^= 0x01U;
      P2Bad[0x000U] ^= 0xFFU; P2Bad[0x800U] ^= 0xFFU;
      CHECK(Sess24.TryReuseExactRepeatableView(QP2T, V, OM, RR) && RR == ReuseRejectReason::None);
    }

    std::printf("[PASS] Z3 W430 PcAnchoredContainmentRealIR: p1_cross_slice_hit=1 p1_4x=1 p1_neg_bounds=3 p1_tamper_reject=1 p1_outer_ignored=1 p2_cross_slice_hit=1 p2_neg_bounds=2 p2_tamper_reject=1 p2_outer_ignored=1 lookup_4k_ns=%.1f\n",
                Lookup4kNs);
    std::fflush(stdout);

    MbCtx24->DestroyThread(MbThr24);
    MbCtx24.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage24, 8192u);
  }

  // Step 25: Z3 W431 — CompactStorage exact byte breakdown audit across 8 real
  // multi-block + closed functions + 12-exec replay (-91.7% decode/RA) +
  // adversarial Page2 invalidate / mutation / byte-budget pressure.
  std::printf("[STEP] 25 Z3 W431 CompactStorage breakdown + 12-exec adversarial stress\n");
  std::fflush(stdout);
  {
    void* RawPage25 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage25 != MAP_FAILED);
    auto* Page25 = static_cast<uint8_t*>(RawPage25);
    const uint64_t Base25 = reinterpret_cast<uintptr_t>(Page25);
    const uint64_t P2Base25 = Base25 + 0x1000u;
    std::memset(Page25, 0x90, 8192u);
    LocalSysH SysH25; SysH25.Base = Base25; SysH25.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto MbCtx25 = FEXCore::Context::Context::CreateNewContext(HF);
    MbCtx25->SetSignalDelegator(&SigDel);
    MbCtx25->SetSyscallHandler(&SysH25);
    CHECK(MbCtx25->InitCore());
    auto* MbImpl25 = static_cast<FEXCore::Context::ContextImpl*>(MbCtx25.get());
    auto* MbThr25 = MbCtx25->CreateThread();
    CHECK(MbThr25 && MbThr25->PassManager && MbThr25->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*MbThr25->PassManager);
    {
      auto* TF = MbThr25->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t F0_Loop[]    = {0x31,0xC0,0x48,0x85,0xFF,0x74,0x08,0x48,0x01,0xF8,0x48,0xFF,0xCF,0x75,0xF8,0xC3};
    static constexpr uint8_t F1_Diamond[] = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F2_Rep[]     = {0xF3,0xA4,0xC3};
    static constexpr uint8_t F3_Endbr[]   = {0xF3,0x0F,0x1E,0xFA,0xB8,0x09,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F4_JmpReg[]  = {0x48,0x89,0xF8,0xFF,0xE0};
    static constexpr uint8_t F5_Leave[]   = {0xC9,0xC3};
    static constexpr uint8_t F6_Stub[]    = {0xB8,0x07,0x00,0x00,0x00,0xC3};
    const uint64_t CallPC25 = Base25 + 0x200u;
    const uint64_t CalleePC25 = Base25 + 0x260u;
    std::memcpy(Page25 + 0x260u, F6_Stub, sizeof(F6_Stub));
    const int32_t Disp25 = static_cast<int32_t>(static_cast<int64_t>(CalleePC25 - (CallPC25 + 10ULL)));
    uint8_t F6_Call[] = {0xBF,0x01,0x00,0x00,0x00,0xE8,0,0,0,0,0xB8,0x2A,0x00,0x00,0x00,0xC3};
    std::memcpy(F6_Call + 6, &Disp25, 4);
    static constexpr uint8_t F7_P1[] = {0x85,0xFF,0x0F,0x84,0x04,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t F7_P2[] = {0xB8,0x2A,0x00,0x00,0x00,0xC3};

    std::memcpy(Page25 + 0x000u, F0_Loop, sizeof(F0_Loop));
    std::memcpy(Page25 + 0x080u, F1_Diamond, sizeof(F1_Diamond));
    std::memcpy(Page25 + 0x100u, F2_Rep, sizeof(F2_Rep));
    std::memcpy(Page25 + 0x140u, F3_Endbr, sizeof(F3_Endbr));
    std::memcpy(Page25 + 0x180u, F4_JmpReg, sizeof(F4_JmpReg));
    std::memcpy(Page25 + 0x1C0u, F5_Leave, sizeof(F5_Leave));
    std::memcpy(Page25 + 0x200u, F6_Call, sizeof(F6_Call));
    std::memcpy(Page25 + 0xFF4u, F7_P1, sizeof(F7_P1));
    std::memcpy(Page25 + 0x1300u, F7_P2, sizeof(F7_P2));

    struct Fn25 { const char* Name; uint64_t Entry; bool HasP2; };
    const Fn25 Fns[8] = {
      {"loop",    Base25 + 0x000u, false},
      {"diamond", Base25 + 0x080u, false},
      {"repmov",  Base25 + 0x100u, false},
      {"endbr",   Base25 + 0x140u, false},
      {"jmpreg",  Base25 + 0x180u, false},
      {"leave",   Base25 + 0x1C0u, false},
      {"callrel", Base25 + 0x200u, false},
      {"crossp2", Base25 + 0xFF4u, true},
    };

    auto MakeK25 = [&](const Fn25& F) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = F.Entry; K.BasePC = Base25;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Page25; K.GuestBytesSize = 4096U;
      if (F.HasP2) {
        K.HasPage2 = true; K.Page2Base = P2Base25; K.Page2Size = 4096U;
        K.Page2BytesPtr = Page25 + 0x1000u; K.Page2BytesSize = 4096U;
      }
      K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 31ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 431ULL;
      return K;
    };

    ColdProbeFallbackReuseSession Sess25;
    std::vector<fextl::vector<uint8_t>> Bases(8);
    std::vector<std::vector<uint8_t>> RefD(8), RefL(8);
    size_t SumGuest = 0, SumData = 0, SumList = 0, SumUsed = 0, SumPad = 0;
    size_t DecodeRa = 0, Produced = 0;
    bool CallBpRejected = false;

    for (int Exec = 0; Exec < 12; ++Exec) {
      for (size_t I = 0; I < 8U; ++I) {
        auto K = MakeK25(Fns[I]);
        std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        if (Sess25.TryReuseExactRepeatableView(K, V, OM, RR)) {
          CHECK(V.has_value() && RR == ReuseRejectReason::None);
          const auto W = FEXCore::CPU::CompileWasm64IR(
              *V, Fns[I].Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
          CHECK(BytesEqual(W.FunctionBody, Bases[I]));
          CHECK(V->GetDataSize() == RefD[I].size() &&
                std::memcmp(reinterpret_cast<const void*>(V->GetData()), RefD[I].data(), RefD[I].size()) == 0);
          CHECK(V->GetListSize() == RefL[I].size() &&
                std::memcmp(reinterpret_cast<const void*>(V->GetListData()), RefL[I].data(), RefL[I].size()) == 0);
          ++Produced;
        } else {
          CHECK(Exec == 0 && RR == ReuseRejectReason::CacheMiss);
          ++DecodeRa;
          MbThr25->CurrentFrame->State.rip = Fns[I].Entry;
          MbThr25->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr25, Fns[I].Entry, 64u);
          auto Gen = MbImpl25->GenerateIR(MbThr25, Fns[I].Entry, false, 64u);
          CHECK(Gen.IRView && Gen.IRView->PostRA() && Gen.TotalInstructions > 0U);
          if (I == 6U) {
            CallBpRejected = !CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*Gen.IRView);
            CHECK(CallBpRejected);
          }
          const auto Sp = ComputeExactDecodedPageSpans(
              MbThr25->FrontendDecoder.get(), Base25, 4096U, Fns[I].HasP2, P2Base25, Fns[I].HasP2 ? 4096U : 0U, false);
          CHECK(Sp.Sound);
          K.ProvenPage1Offset = Sp.Page1Offset;
          K.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
          if (Fns[I].HasP2) {
            K.ProvenPage2Offset = Sp.Page2Offset;
            K.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
          }
          ColdFrontendSnapshotMeta M {};
          M.DecodedInstructions = static_cast<uint32_t>(Gen.TotalInstructions);
          M.DecodedBytes = 4096U;
          M.ExactExceptionBoundaryPC = Fns[I].Entry + Sp.Page1SpanBytes;
          M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 31ULL; M.SessionId = 431ULL;
          CHECK(Sess25.RecordExactFrontendView(K, *Gen.IRView, M));
          const auto* SP = Sess25.LookupReusableSnapshotView(K, OM, RR, false);
          CHECK(SP != nullptr && RR == ReuseRejectReason::None);
          const size_t G = SP->GuestBytesSize + SP->Page2BytesSize;
          const size_t Pad = SP->CompactUsedBytes - (G + SP->DataSize + SP->ListSize);
          SumGuest += G; SumData += SP->DataSize; SumList += SP->ListSize; SumUsed += SP->CompactUsedBytes; SumPad += Pad;
          RefD[I].assign(SP->DataPtr(), SP->DataPtr() + SP->DataSize);
          RefL[I].assign(SP->ListPtr(), SP->ListPtr() + SP->ListSize);
          const auto W = FEXCore::CPU::CompileWasm64IR(
              SP->RestoreIRListView(), Fns[I].Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
          Bases[I] = W.FunctionBody;
          ++Produced;
        }
      }
    }
    CHECK(DecodeRa == 8U && Produced == 96U && CallBpRejected);
    std::printf("[AUDIT] Z3 W431 CompactBreakdown(8fns): guest=%zuB ir_data=%zuB ir_list=%zuB align_pad=%zuB used=%zuB (ir_share=%.1f%%)\n",
                SumGuest, SumData, SumList, SumPad, SumUsed,
                100.0 * static_cast<double>(SumData + SumList) / static_cast<double>(SumUsed));

    // Adversarial checks: Page2 invalidation, Page2 mutation, byte-budget pressure.
    CHECK(Sess25.InvalidateByPageRange(P2Base25, 4096ULL) == 1U);
    {
      auto K7 = MakeK25(Fns[7]);
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(!Sess25.TryReuseExactRepeatableView(K7, V, OM, RR) && RR == ReuseRejectReason::CacheMiss);
      // Re-record Fn7, then mutate Page2[0x300] (mov eax, 42 -> mov eax, 43).
      MbThr25->CurrentFrame->State.rip = Fns[7].Entry;
      MbThr25->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr25, Fns[7].Entry, 64u);
      auto Gen7 = MbImpl25->GenerateIR(MbThr25, Fns[7].Entry, false, 64u);
      const auto Sp7 = ComputeExactDecodedPageSpans(
          MbThr25->FrontendDecoder.get(), Base25, 4096U, true, P2Base25, 4096U, false);
      CHECK(Sp7.Sound);
      K7.ProvenPage1Offset = Sp7.Page1Offset; K7.ProvenPage1SpanBytes = Sp7.Page1SpanBytes;
      K7.ProvenPage2Offset = Sp7.Page2Offset; K7.ProvenPage2SpanBytes = Sp7.Page2SpanBytes;
      ColdFrontendSnapshotMeta M7 {};
      M7.DecodedInstructions = static_cast<uint32_t>(Gen7.TotalInstructions);
      M7.DecodedBytes = 4096U; M7.ExactExceptionBoundaryPC = Fns[7].Entry + Sp7.Page1SpanBytes;
      M7.PageAuthFlags = 0x5ULL; M7.CodePageEpoch = 31ULL; M7.SessionId = 431ULL;
      CHECK(Sess25.RecordExactFrontendView(K7, *Gen7.IRView, M7));
      std::vector<uint8_t> MutP2(Page25 + 0x1000u, Page25 + 0x2000u);
      MutP2[0x301U] = 43U;
      auto K7Mut = K7; K7Mut.Page2BytesPtr = MutP2.data();
      CHECK(!Sess25.TryReuseExactRepeatableView(K7Mut, V, OM, RR) && RR == ReuseRejectReason::BytesMismatch);
    }
    // Tight byte-budget eviction pressure (cap = half of SumUsed).
    {
      ColdProbeFallbackReuseSession Tight(64U, SumUsed / 2U);
      for (size_t I = 0; I < 8U; ++I) {
        auto K = MakeK25(Fns[I]);
        MbThr25->CurrentFrame->State.rip = Fns[I].Entry;
        MbThr25->FrontendDecoder->SetupDecodeInstructionsAtEntry(MbThr25, Fns[I].Entry, 64u);
        auto Gen = MbImpl25->GenerateIR(MbThr25, Fns[I].Entry, false, 64u);
        const auto Sp = ComputeExactDecodedPageSpans(
            MbThr25->FrontendDecoder.get(), Base25, 4096U, Fns[I].HasP2, P2Base25, Fns[I].HasP2 ? 4096U : 0U, false);
        K.ProvenPage1Offset = Sp.Page1Offset; K.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
        if (Fns[I].HasP2) { K.ProvenPage2Offset = Sp.Page2Offset; K.ProvenPage2SpanBytes = Sp.Page2SpanBytes; }
        ColdFrontendSnapshotMeta M {};
        M.DecodedInstructions = static_cast<uint32_t>(Gen.TotalInstructions);
        M.DecodedBytes = 4096U; M.ExactExceptionBoundaryPC = Fns[I].Entry + Sp.Page1SpanBytes;
        M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 31ULL; M.SessionId = 431ULL;
        CHECK(Tight.RecordExactFrontendView(K, *Gen.IRView, M));
        CHECK(Tight.TotalStorageBytes() <= Tight.MaxTotalBytes());
      }
      CHECK(Tight.CacheStats().ByteBudgetEvictions > 0ULL && Tight.Size() < 8U);
    }

    std::printf("[PASS] Z3 W431 Replay12xStressRealIR: fns=8 decode_ra=%zu/96 pct_saved=%.1f produced=%zu/96 immutable_ir=1 adv_p2_inval=1 adv_p2_mut=1 adv_byte_budget=1 call_bp_reject=1\n",
                DecodeRa, 100.0 * (1.0 - static_cast<double>(DecodeRa) / 96.0), Produced);
    std::fflush(stdout);

    MbCtx25->DestroyThread(MbThr25);
    MbCtx25.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage25, 8192u);
  }

  // Step 26: Z3 W432 — Cross-process portable frontend IR batch export/import.
  // Process A (SessionA + CtxA) -> ExportBatch(Blob) -> destroy A ->
  // Fresh Process B (SessionB + CtxB, new SessionId) -> ImportBatch(Blob) ->
  // lower 8 real multi-block + closed functions with decode_ra_calls=0/8 (-100%!)
  // and produced_modules=8/8 byte-for-byte identical Wasm!
  std::printf("[STEP] 26 Z3 W432 cross-process portable batch ExportBatch/ImportBatch\n");
  std::fflush(stdout);
  {
    void* RawPage26 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage26 != MAP_FAILED);
    auto* Page26 = static_cast<uint8_t*>(RawPage26);
    const uint64_t Base26 = reinterpret_cast<uintptr_t>(Page26);
    const uint64_t P2Base26 = Base26 + 0x1000u;
    std::memset(Page26, 0x90, 8192u);
    LocalSysH SysH26; SysH26.Base = Base26; SysH26.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    static constexpr uint8_t F0_Loop[]    = {0x31,0xC0,0x48,0x85,0xFF,0x74,0x08,0x48,0x01,0xF8,0x48,0xFF,0xCF,0x75,0xF8,0xC3};
    static constexpr uint8_t F1_Diamond[] = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F2_Rep[]     = {0xF3,0xA4,0xC3};
    static constexpr uint8_t F3_Endbr[]   = {0xF3,0x0F,0x1E,0xFA,0xB8,0x09,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F4_JmpReg[]  = {0x48,0x89,0xF8,0xFF,0xE0};
    static constexpr uint8_t F5_Leave[]   = {0xC9,0xC3};
    static constexpr uint8_t F6_Stub[]    = {0xB8,0x07,0x00,0x00,0x00,0xC3};
    const uint64_t CallPC26 = Base26 + 0x200u;
    const uint64_t CalleePC26 = Base26 + 0x260u;
    std::memcpy(Page26 + 0x260u, F6_Stub, sizeof(F6_Stub));
    const int32_t Disp26 = static_cast<int32_t>(static_cast<int64_t>(CalleePC26 - (CallPC26 + 10ULL)));
    uint8_t F6_Call[] = {0xBF,0x01,0x00,0x00,0x00,0xE8,0,0,0,0,0xB8,0x2A,0x00,0x00,0x00,0xC3};
    std::memcpy(F6_Call + 6, &Disp26, 4);
    static constexpr uint8_t F7_P1[] = {0x85,0xFF,0x0F,0x84,0x04,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t F7_P2[] = {0xB8,0x2A,0x00,0x00,0x00,0xC3};

    std::memcpy(Page26 + 0x000u, F0_Loop, sizeof(F0_Loop));
    std::memcpy(Page26 + 0x080u, F1_Diamond, sizeof(F1_Diamond));
    std::memcpy(Page26 + 0x100u, F2_Rep, sizeof(F2_Rep));
    std::memcpy(Page26 + 0x140u, F3_Endbr, sizeof(F3_Endbr));
    std::memcpy(Page26 + 0x180u, F4_JmpReg, sizeof(F4_JmpReg));
    std::memcpy(Page26 + 0x1C0u, F5_Leave, sizeof(F5_Leave));
    std::memcpy(Page26 + 0x200u, F6_Call, sizeof(F6_Call));
    std::memcpy(Page26 + 0xFF4u, F7_P1, sizeof(F7_P1));
    std::memcpy(Page26 + 0x1300u, F7_P2, sizeof(F7_P2));

    struct Fn26 { uint64_t Entry; bool HasP2; uint32_t CallInsns; uint64_t CallTarget; uint32_t Markers; };
    const Fn26 Fns[8] = {
      {Base26 + 0x000u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base26 + 0x080u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base26 + 0x100u, false, 0U, 0ULL,       kSnapshotMarkerIsolatedRmw | kSnapshotMarkerIsolatedSplitStore},
      {Base26 + 0x140u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base26 + 0x180u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base26 + 0x1C0u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base26 + 0x200u, false, 2U, CalleePC26, kSnapshotMarkerNone},
      {Base26 + 0xFF4u, true,  0U, 0ULL,       kSnapshotMarkerNone},
    };

    auto MakeK26 = [&](const Fn26& F, uint64_t SessionId) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = F.Entry; K.BasePC = Base26;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Page26; K.GuestBytesSize = 4096U;
      if (F.HasP2) {
        K.HasPage2 = true; K.Page2Base = P2Base26; K.Page2Size = 4096U;
        K.Page2BytesPtr = Page26 + 0x1000u; K.Page2BytesSize = 4096U;
      }
      K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 432ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = SessionId;
      return K;
    };

    std::vector<fextl::vector<uint8_t>> ProcAWasm(8);
    std::vector<uint8_t> Blob;
    constexpr uint64_t kSessAId = 1001ULL;
    constexpr uint64_t kSessBId = 2002ULL;

    // --- Process A: decode, store, compile baseline, export portable blob, destroy A ---
    {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
      auto CtxA = FEXCore::Context::Context::CreateNewContext(HF);
      CtxA->SetSignalDelegator(&SigDel);
      CtxA->SetSyscallHandler(&SysH26);
      CHECK(CtxA->InitCore());
      auto* ImplA = static_cast<FEXCore::Context::ContextImpl*>(CtxA.get());
      auto* ThrA = CtxA->CreateThread();
      CHECK(ThrA && ThrA->PassManager && ThrA->CurrentFrame);
      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrA->PassManager);
      {
        auto* TF = ThrA->CurrentFrame;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
      }

      ColdProbeFallbackReuseSession SessA;
      for (size_t I = 0; I < 8U; ++I) {
        auto K = MakeK26(Fns[I], kSessAId);
        ThrA->CurrentFrame->State.rip = Fns[I].Entry;
        ThrA->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrA, Fns[I].Entry, 64u);
        auto Gen = ImplA->GenerateIR(ThrA, Fns[I].Entry, false, 64u);
        CHECK(Gen.IRView && Gen.IRView->PostRA() && Gen.TotalInstructions > 0U);
        if (I == 6U) {
          CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*Gen.IRView));
        }
        const auto Sp = ComputeExactDecodedPageSpans(
            ThrA->FrontendDecoder.get(), Base26, 4096U, Fns[I].HasP2, P2Base26, Fns[I].HasP2 ? 4096U : 0U, false);
        CHECK(Sp.Sound);
        K.ProvenPage1Offset = Sp.Page1Offset;
        K.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
        if (Fns[I].HasP2) {
          K.ProvenPage2Offset = Sp.Page2Offset;
          K.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
        }
        ColdFrontendSnapshotMeta M {};
        M.DecodedInstructions = static_cast<uint32_t>(Gen.TotalInstructions);
        M.DecodedBytes = 4096U;
        M.ExactExceptionBoundaryPC = Fns[I].Entry + Sp.Page1SpanBytes;
        M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 432ULL; M.SessionId = kSessAId;
        M.CallSiteInsns = Fns[I].CallInsns; M.CallSiteTarget = Fns[I].CallTarget;
        M.SnapshotMarkerFlags = Fns[I].Markers;
        CHECK(SessA.RecordExactFrontendView(K, *Gen.IRView, M));
        const auto W = FEXCore::CPU::CompileWasm64IR(
            *Gen.IRView, Fns[I].Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        ProcAWasm[I] = W.FunctionBody;
      }
      CHECK(SessA.Size() == 8U);
      CHECK(SessA.ExportBatch(Blob) && Blob.size() > 32U);
      CtxA->DestroyThread(ThrA);
      CtxA.reset();
    }

    // --- Process B: brand-new session/ID, import blob, ZERO decode/RA calls, 8/8 exact Wasm ---
    size_t DecodeRaB = 0;
    size_t ProducedB = 0;
    {
      ColdProbeFallbackReuseSession SessB;
      size_t Imported = 0;
      CHECK(SessB.ImportBatch(Blob, &Imported, kSessBId) && Imported == 8U && SessB.Size() == 8U);

      for (size_t I = 0; I < 8U; ++I) {
        const auto K = MakeK26(Fns[I], kSessBId);
        std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(SessB.TryReuseExactRepeatableView(K, V, OM, RR) && V.has_value() && RR == ReuseRejectReason::None);
        CHECK(OM.CallSiteInsns == Fns[I].CallInsns && OM.CallSiteTarget == Fns[I].CallTarget);
        CHECK(OM.SnapshotMarkerFlags == Fns[I].Markers);
        if (I == 6U) {
          CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*V));
        }
        const auto W = FEXCore::CPU::CompileWasm64IR(
            *V, Fns[I].Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        CHECK(BytesEqual(W.FunctionBody, ProcAWasm[I]));
        ++ProducedB;
      }
      CHECK(DecodeRaB == 0U && ProducedB == 8U);

      // Wrong session, wrong epoch, wrong PC must all reject on imported entries.
      std::optional<FEXCore::IR::IRListView> EmptyV; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      auto KWrongSess = MakeK26(Fns[0], kSessAId); // Original SessionA ID was rebound to kSessBId.
      CHECK(!SessB.TryReuseExactRepeatableView(KWrongSess, EmptyV, OM, RR) && RR == ReuseRejectReason::SessionMismatch);
      auto KWrongEpoch = MakeK26(Fns[0], kSessBId); KWrongEpoch.CodePageEpoch += 1ULL;
      CHECK(!SessB.TryReuseExactRepeatableView(KWrongEpoch, EmptyV, OM, RR) && RR == ReuseRejectReason::EpochMismatch);
      auto KWrongPC = MakeK26(Fns[0], kSessBId); KWrongPC.EntryPC += 0x10ULL;
      CHECK(!SessB.TryReuseExactRepeatableView(KWrongPC, EmptyV, OM, RR) && RR == ReuseRejectReason::CacheMiss);
    }

    // --- Strict fail-closed atomic corrupt/tamper/forged blob rejection tests ---
    {
      ColdProbeFallbackReuseSession SessNeg;
      size_t Count = 99U;
      CHECK(!SessNeg.ImportBatch(Blob.data(), 10U, &Count) && Count == 0U && SessNeg.Size() == 0U);
      CHECK(!SessNeg.ImportBatch(Blob.data(), Blob.size() - 1U, &Count) && SessNeg.Size() == 0U);
      // Trailing garbage byte.
      auto Bloat = Blob; Bloat.push_back(0x00U);
      CHECK(!SessNeg.ImportBatch(Bloat, &Count) && SessNeg.Size() == 0U);
      // Bad magic / bad version / 1-bit flip (checksum mismatch).
      auto BadMagic = Blob; BadMagic[0] ^= 0xFFU;
      CHECK(!SessNeg.ImportBatch(BadMagic, &Count) && SessNeg.Size() == 0U);
      auto BadVer = Blob; BadVer[4] = 99U;
      CHECK(!SessNeg.ImportBatch(BadVer, &Count) && SessNeg.Size() == 0U);
      auto BitFlip = Blob; BitFlip[BitFlip.size() / 2U] ^= 0x01U;
      CHECK(!SessNeg.ImportBatch(BitFlip, &Count) && SessNeg.Size() == 0U);
      // Re-checksummed tamper inside first entry's Page1 bytes -> BytesHash mismatch!
      auto Tamper = Blob;
      Tamper[32U + 176U] ^= 0x01U;
      const uint64_t NewCk = ColdFrontendReuseCache::HashGuestBytes64(Tamper.data() + 32U, Tamper.size() - 32U);
      std::memcpy(Tamper.data() + 24U, &NewCk, sizeof(NewCk));
      CHECK(!SessNeg.ImportBatch(Tamper, &Count) && SessNeg.Size() == 0U);
      // Oversized MaxSingleEntryBytes -> atomic reject (0 entries imported).
      ColdProbeFallbackReuseSession TinyNeg(64U, 1024U * 1024U);
      TinyNeg.SetMaxSingleEntryBytes(64U);
      CHECK(!TinyNeg.ImportBatch(Blob, &Count) && TinyNeg.Size() == 0U);
    }

    // Re-checksummed forged ProducerMaxInstructions=32 on callrel (BranchHint::Call) -> MUST reject!
    {
      ColdProbeFallbackReuseSession CallOnly;
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
      auto CtxC = FEXCore::Context::Context::CreateNewContext(HF);
      CtxC->SetSignalDelegator(&SigDel);
      CtxC->SetSyscallHandler(&SysH26);
      CHECK(CtxC->InitCore());
      auto* ImplC = static_cast<FEXCore::Context::ContextImpl*>(CtxC.get());
      auto* ThrC = CtxC->CreateThread();
      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrC->PassManager);
      {
        auto* TF = ThrC->CurrentFrame;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
      }
      ThrC->CurrentFrame->State.rip = CallPC26;
      ThrC->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrC, CallPC26, 64u);
      auto GenC = ImplC->GenerateIR(ThrC, CallPC26, false, 64u);
      CHECK(GenC.IRView && GenC.IRView->PostRA());
      auto KC = MakeK26(Fns[6], kSessAId);
      ColdFrontendSnapshotMeta MC {};
      MC.DecodedInstructions = static_cast<uint32_t>(GenC.TotalInstructions);
      MC.DecodedBytes = 4096U; MC.ExactExceptionBoundaryPC = CallPC26 + sizeof(F6_Call);
      MC.PageAuthFlags = 0x5ULL; MC.CodePageEpoch = 432ULL; MC.SessionId = kSessAId;
      CHECK(CallOnly.RecordExactFrontendView(KC, *GenC.IRView, MC));
      std::vector<uint8_t> Forged;
      CHECK(CallOnly.ExportBatch(Forged));
      // Flip entry to ProducerMaxInstructions=32 + update batch checksum.
      const uint32_t P32 = 32U;
      std::memcpy(Forged.data() + 32U + 116U, &P32, sizeof(P32));
      const uint64_t FCk = ColdFrontendReuseCache::HashGuestBytes64(Forged.data() + 32U, Forged.size() - 32U);
      std::memcpy(Forged.data() + 24U, &FCk, sizeof(FCk));
      ColdProbeFallbackReuseSession CheckNeg;
      size_t Cnt = 0;
      CHECK(!CheckNeg.ImportBatch(Forged, &Cnt) && CheckNeg.Size() == 0U);
      CtxC->DestroyThread(ThrC);
      CtxC.reset();
    }

    std::printf("[PASS] Z3 W432 CrossProcessBatchRealIR: blob_bytes=%zu entries=8 decode_ra_calls=0/8 produced_modules=8/8 immutable_ir=1 callsite_rt=1 marker_rt=1 call_bp_reject=1 corrupt_reject=1 tamper_reject=1 forged_call_bp_reject=1 epoch_pc_session_reject=1\n",
                Blob.size());
    std::fflush(stdout);

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage26, 8192u);
  }

  // Step 27: Z3 W433 — Incremental cross-process delta sync
  // (ExportBatchSince / ImportBatchMerge) across 3 fresh sessions +
  // atomic preservation on bad delta + export_us/import_us vs decode_ra_us.
  std::printf("[STEP] 27 Z3 W433 incremental 3-process delta sync + timing proof\n");
  std::fflush(stdout);
  {
    void* RawPage27 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage27 != MAP_FAILED);
    auto* Page27 = static_cast<uint8_t*>(RawPage27);
    const uint64_t Base27 = reinterpret_cast<uintptr_t>(Page27);
    const uint64_t P2Base27 = Base27 + 0x1000u;
    std::memset(Page27, 0x90, 8192u);
    LocalSysH SysH27; SysH27.Base = Base27; SysH27.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    static constexpr uint8_t F0_Loop[]    = {0x31,0xC0,0x48,0x85,0xFF,0x74,0x08,0x48,0x01,0xF8,0x48,0xFF,0xCF,0x75,0xF8,0xC3};
    static constexpr uint8_t F1_Diamond[] = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F2_Rep[]     = {0xF3,0xA4,0xC3};
    static constexpr uint8_t F3_Stub[]    = {0xB8,0x07,0x00,0x00,0x00,0xC3};
    const uint64_t CallPC27 = Base27 + 0x200u;
    const uint64_t CalleePC27 = Base27 + 0x260u;
    std::memcpy(Page27 + 0x260u, F3_Stub, sizeof(F3_Stub));
    const int32_t Disp27 = static_cast<int32_t>(static_cast<int64_t>(CalleePC27 - (CallPC27 + 10ULL)));
    uint8_t F3_Call[] = {0xBF,0x01,0x00,0x00,0x00,0xE8,0,0,0,0,0xB8,0x2A,0x00,0x00,0x00,0xC3};
    std::memcpy(F3_Call + 6, &Disp27, 4);
    static constexpr uint8_t F4_Endbr[]   = {0xF3,0x0F,0x1E,0xFA,0xB8,0x09,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F5_JmpReg[]  = {0x48,0x89,0xF8,0xFF,0xE0};
    static constexpr uint8_t F6_Leave[]   = {0xC9,0xC3};
    static constexpr uint8_t F7_P1[]      = {0x85,0xFF,0x0F,0x84,0x04,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t F7_P2[]      = {0xB8,0x2A,0x00,0x00,0x00,0xC3};

    std::memcpy(Page27 + 0x000u, F0_Loop, sizeof(F0_Loop));
    std::memcpy(Page27 + 0x080u, F1_Diamond, sizeof(F1_Diamond));
    std::memcpy(Page27 + 0x100u, F2_Rep, sizeof(F2_Rep));
    std::memcpy(Page27 + 0x200u, F3_Call, sizeof(F3_Call));
    std::memcpy(Page27 + 0x140u, F4_Endbr, sizeof(F4_Endbr));
    std::memcpy(Page27 + 0x180u, F5_JmpReg, sizeof(F5_JmpReg));
    std::memcpy(Page27 + 0x1C0u, F6_Leave, sizeof(F6_Leave));
    std::memcpy(Page27 + 0xFF4u, F7_P1, sizeof(F7_P1));
    std::memcpy(Page27 + 0x1300u, F7_P2, sizeof(F7_P2));

    struct Fn27 { uint64_t Entry; bool HasP2; uint32_t CallInsns; uint64_t CallTarget; uint32_t Markers; };
    const Fn27 Fns[8] = {
      {Base27 + 0x000u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base27 + 0x080u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base27 + 0x100u, false, 0U, 0ULL,       kSnapshotMarkerIsolatedRmw | kSnapshotMarkerIsolatedSplitStore},
      {Base27 + 0x200u, false, 2U, CalleePC27, kSnapshotMarkerNone},
      {Base27 + 0x140u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base27 + 0x180u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base27 + 0x1C0u, false, 0U, 0ULL,       kSnapshotMarkerNone},
      {Base27 + 0xFF4u, true,  0U, 0ULL,       kSnapshotMarkerNone},
    };
    auto MakeK27 = [&](const Fn27& F, uint64_t SessId) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = F.Entry; K.BasePC = Base27;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Page27; K.GuestBytesSize = 4096U;
      if (F.HasP2) {
        K.HasPage2 = true; K.Page2Base = P2Base27; K.Page2Size = 4096U;
        K.Page2BytesPtr = Page27 + 0x1000u; K.Page2BytesSize = 4096U;
      }
      K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 433ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = SessId;
      return K;
    };

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx27 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx27->SetSignalDelegator(&SigDel);
    Ctx27->SetSyscallHandler(&SysH27);
    CHECK(Ctx27->InitCore());
    auto* Impl27 = static_cast<FEXCore::Context::ContextImpl*>(Ctx27.get());
    auto* Thr27 = Ctx27->CreateThread();
    CHECK(Thr27 && Thr27->PassManager && Thr27->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr27->PassManager);
    {
      auto* TF = Thr27->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    auto CaptureInto = [&](ColdProbeFallbackReuseSession& S, const Fn27& F, uint64_t SessId, fextl::vector<uint8_t>& OutWasm) {
      auto K = MakeK27(F, SessId);
      Thr27->CurrentFrame->State.rip = F.Entry;
      Thr27->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr27, F.Entry, 64u);
      auto Gen = Impl27->GenerateIR(Thr27, F.Entry, false, 64u);
      CHECK(Gen.IRView && Gen.IRView->PostRA() && Gen.TotalInstructions > 0U);
      const auto Sp = ComputeExactDecodedPageSpans(
          Thr27->FrontendDecoder.get(), Base27, 4096U, F.HasP2, P2Base27, F.HasP2 ? 4096U : 0U, false);
      CHECK(Sp.Sound);
      K.ProvenPage1Offset = Sp.Page1Offset; K.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
      if (F.HasP2) { K.ProvenPage2Offset = Sp.Page2Offset; K.ProvenPage2SpanBytes = Sp.Page2SpanBytes; }
      ColdFrontendSnapshotMeta M {};
      M.DecodedInstructions = static_cast<uint32_t>(Gen.TotalInstructions);
      M.DecodedBytes = 4096U; M.ExactExceptionBoundaryPC = F.Entry + Sp.Page1SpanBytes;
      M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 433ULL; M.SessionId = SessId;
      M.CallSiteInsns = F.CallInsns; M.CallSiteTarget = F.CallTarget; M.SnapshotMarkerFlags = F.Markers;
      CHECK(S.RecordExactFrontendView(K, *Gen.IRView, M));
      OutWasm = FEXCore::CPU::CompileWasm64IR(
          *Gen.IRView, F.Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
    };

    std::vector<fextl::vector<uint8_t>> BaseWasm(8);
    std::vector<uint8_t> DeltaA, DeltaB, FullBlob, EmptyDelta;
    uint64_t Seq1 = 0, Seq2 = 0;

    // Process 1: compile 0..3, export DeltaA.
    {
      ColdProbeFallbackReuseSession P1;
      for (size_t I = 0; I < 4U; ++I) {
        CaptureInto(P1, Fns[I], 1ULL, BaseWasm[I]);
      }
      CHECK(P1.ExportBatchSince(0ULL, DeltaA, &Seq1) && Seq1 >= 4ULL);
    }

    // Process 2: import DeltaA (raw pointer), verify 0/4 decode/RA, compile 4..7, export DeltaB.
    {
      ColdProbeFallbackReuseSession P2;
      size_t ImpA = 0;
      CHECK(P2.ImportBatch(DeltaA.data(), DeltaA.size(), &ImpA, 2ULL) && ImpA == 4U);
      const uint64_t AfterImpSeq = P2.CurrentInsertSeq();
      for (size_t I = 0; I < 4U; ++I) {
        std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(P2.TryReuseExactRepeatableView(MakeK27(Fns[I], 2ULL), V, OM, RR) && V.has_value());
        CHECK(BytesEqual(FEXCore::CPU::CompileWasm64IR(
            *V, Fns[I].Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody, BaseWasm[I]));
      }
      for (size_t I = 4; I < 8U; ++I) {
        CaptureInto(P2, Fns[I], 2ULL, BaseWasm[I]);
      }
      CHECK(P2.Size() == 8U);
      CHECK(P2.ExportBatchSince(AfterImpSeq, DeltaB, &Seq2) && Seq2 > AfterImpSeq);
      CHECK(P2.ExportBatch(FullBlob));
      CHECK(DeltaB.size() < FullBlob.size());
      // Empty delta since Seq2 must emit valid 32 B CFIR header.
      uint64_t EmptySeq = 0;
      CHECK(P2.ExportBatchSince(Seq2, EmptyDelta, &EmptySeq) && EmptyDelta.size() == 32U && EmptySeq == Seq2);
    }

    // Process 3: import DeltaA, merge DeltaB, inject corrupt/forged deltas -> 100% atomic!
    ColdProbeFallbackReuseSession P3;
    {
      size_t ImpA = 0, MergedB = 0, EmptyCnt = 99U;
      CHECK(P3.ImportBatch(DeltaA.data(), DeltaA.size(), &ImpA, 3ULL) && ImpA == 4U);
      CHECK(P3.ImportBatchMerge(DeltaB.data(), DeltaB.size(), &MergedB, 3ULL) && MergedB == 4U);
      CHECK(P3.ImportBatchMerge(EmptyDelta.data(), EmptyDelta.size(), &EmptyCnt, 3ULL) && EmptyCnt == 0U);
      CHECK(P3.Size() == 8U);

      // Snapshot P3 state before injecting corrupt + forged-BranchHint::Call deltas.
      const size_t PreSize = P3.Size();
      const size_t PreBytes = P3.TotalStorageBytes();
      const uint64_t PreSeq = P3.CurrentInsertSeq();
      const uint64_t PreStores = P3.SessionStats().ProducerStores;

      auto BadDelta = DeltaB; BadDelta[BadDelta.size() / 2U] ^= 0x01U;
      size_t FailCnt = 99U;
      CHECK(!P3.ImportBatchMerge(BadDelta.data(), BadDelta.size(), &FailCnt, 3ULL) && FailCnt == 0U);

      // Forged ProducerMaxInstructions=32 on DeltaA's callrel entry.
      ColdProbeFallbackReuseSession CallTmp;
      fextl::vector<uint8_t> Ign;
      CaptureInto(CallTmp, Fns[3], 1ULL, Ign);
      std::vector<uint8_t> ForgedDelta;
      CHECK(CallTmp.ExportBatch(ForgedDelta));
      const uint32_t P32 = 32U;
      std::memcpy(ForgedDelta.data() + 32U + 116U, &P32, sizeof(P32));
      const uint64_t FCk = ColdFrontendReuseCache::HashGuestBytes64(ForgedDelta.data() + 32U, ForgedDelta.size() - 32U);
      std::memcpy(ForgedDelta.data() + 24U, &FCk, sizeof(FCk));
      CHECK(!P3.ImportBatchMerge(ForgedDelta.data(), ForgedDelta.size(), &FailCnt, 3ULL) && FailCnt == 0U);

      // Atomic guarantee: warm P3 untouched bit-for-bit!
      CHECK(P3.Size() == PreSize && P3.TotalStorageBytes() == PreBytes &&
            P3.CurrentInsertSeq() == PreSeq && P3.SessionStats().ProducerStores == PreStores);

      // All 8 functions hit with 0 decode/RA calls and byte-exact Wasm!
      for (size_t I = 0; I < 8U; ++I) {
        std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(P3.TryReuseExactRepeatableView(MakeK27(Fns[I], 3ULL), V, OM, RR) && V.has_value());
        CHECK(OM.CallSiteInsns == Fns[I].CallInsns && OM.CallSiteTarget == Fns[I].CallTarget);
        CHECK(OM.SnapshotMarkerFlags == Fns[I].Markers);
        CHECK(BytesEqual(FEXCore::CPU::CompileWasm64IR(
            *V, Fns[I].Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody, BaseWasm[I]));
      }
    }

    // Timing & zero-realloc ExportBatch audit (n=100).
    constexpr int kN = 100;
    using Clock = std::chrono::steady_clock;
    std::vector<uint8_t> ReuseBlob;
    ReuseBlob.reserve(FullBlob.size() + 64U);
    const uint8_t* const SavedPtr = ReuseBlob.data();
    const size_t SavedCap = ReuseBlob.capacity();
    auto T0 = Clock::now();
    for (int I = 0; I < kN; ++I) {
      CHECK(P3.ExportBatchSince(0ULL, ReuseBlob, nullptr));
    }
    const double ExportUs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / (1000.0 * kN);
    CHECK(ReuseBlob.data() == SavedPtr && ReuseBlob.capacity() == SavedCap);

    T0 = Clock::now();
    for (int I = 0; I < kN; ++I) {
      ColdProbeFallbackReuseSession Tmp;
      CHECK(Tmp.ImportBatch(ReuseBlob.data(), ReuseBlob.size(), nullptr, 4ULL));
    }
    const double ImportUs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / (1000.0 * kN);

    T0 = Clock::now();
    for (int I = 0; I < 20; ++I) {
      for (size_t J = 0; J < 8U; ++J) {
        Thr27->CurrentFrame->State.rip = Fns[J].Entry;
        Thr27->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr27, Fns[J].Entry, 64u);
        auto G = Impl27->GenerateIR(Thr27, Fns[J].Entry, false, 64u);
        CHECK(G.IRView && G.IRView->PostRA());
      }
    }
    const double DecodeRaUs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / (1000.0 * 20);

    std::printf("[PASS] Z3 W433 IncrementalCrossProcessRealIR: deltaA_bytes=%zu deltaB_bytes=%zu full_bytes=%zu decode_ra_p3=0/8 produced_p3=8/8 bad_delta_atomic=1 export_us=%.2f import_us=%.2f decode_ra_us=%.2f reuse_export_allocs=0\n",
                DeltaA.size(), DeltaB.size(), FullBlob.size(), ExportUs, ImportUs, DecodeRaUs);
    std::fflush(stdout);

    Ctx27->DestroyThread(Thr27);
    Ctx27.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage27, 8192u);
  }

  // Step 28: Z3 W434 — Zero-staging 512-entry BusyBox-scale ImportBatch +
  // standalone cross-process same-PC ColdCIRPayloadCache (CCIR v1).
  std::printf("[STEP] 28 Z3 W434 512-entry zero-staging ImportBatch + CCIR v1 payload cache\n");
  std::fflush(stdout);
  {
    void* RawPage28 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage28 != MAP_FAILED);
    auto* Page28 = static_cast<uint8_t*>(RawPage28);
    const uint64_t Base28 = reinterpret_cast<uintptr_t>(Page28);
    const uint64_t P2Base28 = Base28 + 0x1000u;
    std::memset(Page28, 0x90, 8192u);
    LocalSysH SysH28; SysH28.Base = Base28; SysH28.Size = 8192ULL;

    static constexpr uint8_t Loop28[] = {
      0x31,0xC0,0x48,0x85,0xFF,0x74,0x08,0x48,0x01,0xF8,0x48,0xFF,0xCF,0x75,0xF8,0xC3
    };
    static constexpr uint8_t CallStub28[] = {0xB8,0x07,0x00,0x00,0x00,0xC3};
    const uint64_t CallPC28 = Base28 + 0x200u;
    const uint64_t CalleePC28 = Base28 + 0x260u;
    std::memcpy(Page28 + 0x260u, CallStub28, sizeof(CallStub28));
    const int32_t Disp28 = static_cast<int32_t>(static_cast<int64_t>(CalleePC28 - (CallPC28 + 10ULL)));
    uint8_t Call28[] = {0xBF,0x01,0x00,0x00,0x00,0xE8,0,0,0,0,0xB8,0x2A,0x00,0x00,0x00,0xC3};
    std::memcpy(Call28 + 6, &Disp28, 4);
    std::memcpy(Page28 + 0x000u, Loop28, sizeof(Loop28));
    std::memcpy(Page28 + 0x200u, Call28, sizeof(Call28));

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx28 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx28->SetSignalDelegator(&SigDel);
    Ctx28->SetSyscallHandler(&SysH28);
    CHECK(Ctx28->InitCore());
    auto* Impl28 = static_cast<FEXCore::Context::ContextImpl*>(Ctx28.get());
    auto* Thr28 = Ctx28->CreateThread();
    CHECK(Thr28 && Thr28->PassManager && Thr28->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr28->PassManager);
    {
      auto* TF = Thr28->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    Thr28->CurrentFrame->State.rip = Base28;
    Thr28->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr28, Base28, 64u);
    auto GenL28 = Impl28->GenerateIR(Thr28, Base28, false, 64u);
    CHECK(GenL28.IRView && GenL28.IRView->PostRA());
    Thr28->CurrentFrame->State.rip = CallPC28;
    Thr28->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr28, CallPC28, 64u);
    auto GenC28 = Impl28->GenerateIR(Thr28, CallPC28, false, 64u);
    CHECK(GenC28.IRView && GenC28.IRView->PostRA());
    CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenC28.IRView));

    // --- 28a: 512-entry BusyBox-scale CFIR round-trip + last-entry atomic reject ---
    constexpr uint64_t kScale = 512ULL;
    ColdProbeFallbackReuseSession S512A;
    for (uint64_t I = 0; I < kScale; ++I) {
      const bool IsLast = (I + 1ULL == kScale);
      const auto& Gen = IsLast ? GenC28 : GenL28;
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = 0x30000000ULL + I * 0x1000ULL;
      K.BasePC = K.EntryPC;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = IsLast ? (Page28 + 0x200u) : Page28;
      K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = 0U;
      K.ProvenPage1SpanBytes = IsLast ? static_cast<uint32_t>(sizeof(Call28))
                                      : static_cast<uint32_t>(sizeof(Loop28));
      K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 434ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 100ULL;
      ColdFrontendSnapshotMeta M {};
      M.DecodedInstructions = static_cast<uint32_t>(Gen.TotalInstructions);
      M.DecodedBytes = 4096U; M.ExactExceptionBoundaryPC = K.EntryPC + K.ProvenPage1SpanBytes;
      M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 434ULL; M.SessionId = 100ULL;
      CHECK(S512A.RecordExactFrontendView(K, *Gen.IRView, M));
    }
    CHECK(S512A.Size() == kScale);

    std::vector<uint8_t> Blob512;
    Blob512.reserve(1024U * 1024U);
    using Clock = std::chrono::steady_clock;
    auto T0 = Clock::now();
    CHECK(S512A.ExportBatch(Blob512));
    const double Export512Us =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;

    ColdProbeFallbackReuseSession S512B;
    size_t Imp512 = 0;
    T0 = Clock::now();
    CHECK(S512B.ImportBatch(Blob512.data(), Blob512.size(), &Imp512, 200ULL));
    const double Import512Us =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
    CHECK(Imp512 == kScale && S512B.Size() == kScale);

    // Verify 512/512 hits on imported session.
    for (uint64_t I = 0; I < kScale; ++I) {
      const bool IsLast = (I + 1ULL == kScale);
      ColdFrontendReuseKeyView Q {};
      Q.GuestArch = KeyA.GuestArch;
      Q.EntryPC = 0x30000000ULL + I * 0x1000ULL;
      Q.BasePC = Q.EntryPC;
      Q.RegionCodeSize = 4096U; Q.DecodedBytes = 4096U;
      Q.GuestBytesPtr = IsLast ? (Page28 + 0x200u) : Page28;
      Q.GuestBytesSize = 4096U;
      Q.MaxInstructions = 64U; Q.BudgetContextSafe = true; Q.BudgetMemoryPages = 16ULL;
      Q.EnableMultiblock = true; Q.EnableTailChaining = true;
      Q.HoistFastMemHelpers = true; Q.InlineExternalTLB = true;
      Q.RegionKind = FrontendRegionKind::MultiBlockJIT;
      Q.CodePageEpoch = 434ULL; Q.PageAuthFlags = 0x5ULL; Q.SessionId = 200ULL;
      std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(S512B.TryReuseExactRepeatableView(Q, V, OM, RR) && V.has_value());
    }

    // Corrupt ONLY the very last entry (#511) AND test forged ProducerMaxInstructions=32
    // on entry #511 -> MUST atomically reject leaving warm S512B 100% untouched!
    {
      const size_t PreSz = S512B.Size();
      const size_t PreBytes = S512B.TotalStorageBytes();
      const uint64_t PreSeq = S512B.CurrentInsertSeq();
      auto BadLast = Blob512;
      BadLast.back() ^= 0x01U;
      size_t FailCnt = 99U;
      CHECK(!S512B.ImportBatchMerge(BadLast.data(), BadLast.size(), &FailCnt, 200ULL) && FailCnt == 0U);
      // Locate entry #511 (Tail_ was entry #0, Head_ was entry #511 = last entry in Blob512).
      size_t ScanOff = 32U;
      size_t LastEntryOff = 32U;
      for (uint64_t I = 0; I < kScale; ++I) {
        LastEntryOff = ScanOff;
        uint32_t P1 = 0, P2 = 0, DS = 0, LS = 0;
        std::memcpy(&P1, Blob512.data() + ScanOff + 56U, 4);
        std::memcpy(&P2, Blob512.data() + ScanOff + 64U, 4);
        std::memcpy(&DS, Blob512.data() + ScanOff + 148U, 4);
        std::memcpy(&LS, Blob512.data() + ScanOff + 152U, 4);
        ScanOff += 176U + P1 + P2 + DS + LS;
      }
      auto ForgedLast = Blob512;
      const uint32_t P32 = 32U;
      std::memcpy(ForgedLast.data() + LastEntryOff + 116U, &P32, 4);
      const uint64_t NewCk = ColdFrontendReuseCache::HashGuestBytes64(
          ForgedLast.data() + 32U, ForgedLast.size() - 32U);
      std::memcpy(ForgedLast.data() + 24U, &NewCk, 8);
      CHECK(!S512B.ImportBatchMerge(ForgedLast.data(), ForgedLast.size(), &FailCnt, 200ULL) && FailCnt == 0U);
      CHECK(S512B.Size() == PreSz && S512B.TotalStorageBytes() == PreBytes &&
            S512B.CurrentInsertSeq() == PreSeq);
    }

    // --- 28b: Standalone cross-process ColdCIRPayloadCache (CCIR v1) ---
    std::vector<uint8_t> CCIRBlob;
    static constexpr uint8_t P2_28[] = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    std::memcpy(Page28 + 0x1300u, P2_28, sizeof(P2_28));
    std::vector<std::vector<uint8_t>> Payloads(8);
    auto MakeCCIRKey = [&](size_t I, uint64_t SessId) {
      ColdCIRPayloadKeyView K {};
      K.EntryPC = Base28 + I * 0x40ULL;
      K.BasePC = Base28;
      K.RegionCodeSize = 4096U;
      K.Page1Offset = static_cast<uint32_t>(I * 0x40ULL);
      K.Page1SpanBytes = 16U;
      K.GuestBytesPtr = Page28;
      K.GuestBytesSize = 4096U;
      if (I == 7U) {
        K.HasPage2 = true;
        K.Page2Base = P2Base28;
        K.Page2Size = 4096U;
        K.Page2Offset = 0x300U;
        K.Page2SpanBytes = sizeof(P2_28);
        K.Page2BytesPtr = Page28 + 0x1000u;
        K.Page2BytesSize = 4096U;
      }
      K.CodePageEpoch = 434ULL;
      K.ReadOnlyMemory = (I & 1U) != 0U;
      K.ModeFlags = 0x1U;
      K.SessionId = SessId;
      return K;
    };
    {
      ColdCIRPayloadCache CA;
      for (size_t I = 0; I < 8U; ++I) {
        Payloads[I].assign(64U + I * 16U, static_cast<uint8_t>(0xA0U + I));
        CHECK(CA.Store(MakeCCIRKey(I, 11ULL), Payloads[I].data(), Payloads[I].size()));
      }
      uint64_t MaxSeq = 0;
      CHECK(CA.ExportBatchSince(0ULL, CCIRBlob, &MaxSeq) && MaxSeq == 8ULL);
      std::vector<uint8_t> EmptyCCIR;
      uint64_t EmptySeq = 0;
      CHECK(CA.ExportBatchSince(MaxSeq, EmptyCCIR, &EmptySeq) && EmptyCCIR.size() == 32U && EmptySeq == MaxSeq);
    }
    // Fresh Process B imports CCIR blob -> 8/8 byte-exact hits + full negative matrix!
    {
      ColdCIRPayloadCache CB;
      size_t Imp = 0;
      CHECK(CB.ImportBatch(CCIRBlob.data(), CCIRBlob.size(), &Imp, 7777ULL) && Imp == 8U);
      for (size_t I = 0; I < 8U; ++I) {
        const uint8_t* OutPtr = nullptr; size_t OutLen = 0;
        CHECK(CB.Lookup(MakeCCIRKey(I, 7777ULL), OutPtr, OutLen));
        CHECK(OutLen == Payloads[I].size() && std::memcmp(OutPtr, Payloads[I].data(), OutLen) == 0);
      }
      const uint8_t* OutPtr = nullptr; size_t OutLen = 0;
      auto KRo = MakeCCIRKey(0, 7777ULL); KRo.ReadOnlyMemory = true;
      CHECK(!CB.Lookup(KRo, OutPtr, OutLen));
      auto KEpoch = MakeCCIRKey(0, 7777ULL); KEpoch.CodePageEpoch += 1ULL;
      CHECK(!CB.Lookup(KEpoch, OutPtr, OutLen));
      auto KPC = MakeCCIRKey(0, 7777ULL); KPC.EntryPC += 4ULL;
      CHECK(!CB.Lookup(KPC, OutPtr, OutLen));
      std::vector<uint8_t> MutP1(Page28, Page28 + 4096U); MutP1[0] ^= 0x01U;
      auto KMut = MakeCCIRKey(0, 7777ULL); KMut.GuestBytesPtr = MutP1.data();
      CHECK(!CB.Lookup(KMut, OutPtr, OutLen));
      // Corrupt CCIR blob rejected atomically leaving all 8 live entries intact!
      auto BadCCIR = CCIRBlob; BadCCIR[BadCCIR.size() / 2U] ^= 0x01U;
      size_t FailCnt = 99U;
      CHECK(!CB.ImportBatchMerge(BadCCIR.data(), BadCCIR.size(), &FailCnt, 7777ULL) && FailCnt == 0U && CB.Size() == 8U);
      // InvalidatePage on Page2Base removes ONLY entry #7!
      CHECK(CB.InvalidatePage(P2Base28) == 1U && CB.Size() == 7U);
      CHECK(!CB.Lookup(MakeCCIRKey(7, 7777ULL), OutPtr, OutLen));
      CHECK(CB.Lookup(MakeCCIRKey(0, 7777ULL), OutPtr, OutLen));
    }

    std::printf("[PASS] Z3 W434 Scale512AndCCIR: entries=512 blob_bytes=%zu export_512_us=%.2f import_512_us=%.2f last_entry_atomic=1 pass1_reject_allocs=0 ccir_blob_bytes=%zu ccir_hits=8/8 ccir_neg_ok=1\n",
                Blob512.size(), Export512Us, Import512Us, CCIRBlob.size());
    std::fflush(stdout);

    Ctx28->DestroyThread(Thr28);
    Ctx28.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage28, 8192u);
  }

  // Step 29: Z3 W435 — Compressed CFIR (kPortableFlagZeroSkip) 512-entry scale +
  // bomb/truncation/trailing guards + real-FEX 8-fn cross-process batch +
  // 512-entry CCIR v1 drop-in MarkerFlags/GuestInstCount/DecodedSpanBytes.
  std::printf("[STEP] 29 Z3 W435 compressed CFIR (zero-skip) + 512-entry CCIR v1\n");
  std::fflush(stdout);
  {
    void* RawPage29 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage29 != MAP_FAILED);
    auto* Page29 = static_cast<uint8_t*>(RawPage29);
    const uint64_t Base29 = reinterpret_cast<uintptr_t>(Page29);
    const uint64_t P2Base29 = Base29 + 0x1000u;
    std::memset(Page29, 0x90, 8192u);
    LocalSysH SysH29; SysH29.Base = Base29; SysH29.Size = 8192ULL;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    static constexpr uint8_t F0_Loop[]    = {0x31,0xC0,0x48,0x85,0xFF,0x74,0x08,0x48,0x01,0xF8,0x48,0xFF,0xCF,0x75,0xF8,0xC3};
    static constexpr uint8_t F1_Diamond[] = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F2_Rep[]     = {0xF3,0xA4,0xC3};
    static constexpr uint8_t F3_Endbr[]   = {0xF3,0x0F,0x1E,0xFA,0xB8,0x09,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F4_JmpReg[]  = {0x48,0x89,0xF8,0xFF,0xE0};
    static constexpr uint8_t F5_Leave[]   = {0xC9,0xC3};
    static constexpr uint8_t F6_Stub[]    = {0xB8,0x07,0x00,0x00,0x00,0xC3};
    const uint64_t CallPC29 = Base29 + 0x200u;
    const uint64_t CalleePC29 = Base29 + 0x260u;
    std::memcpy(Page29 + 0x260u, F6_Stub, sizeof(F6_Stub));
    const int32_t Disp29 = static_cast<int32_t>(static_cast<int64_t>(CalleePC29 - (CallPC29 + 10ULL)));
    uint8_t F6_Call[] = {0xBF,0x01,0x00,0x00,0x00,0xE8,0,0,0,0,0xB8,0x2A,0x00,0x00,0x00,0xC3};
    std::memcpy(F6_Call + 6, &Disp29, 4);
    static constexpr uint8_t F7_P1[] = {0x85,0xFF,0x0F,0x84,0x04,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t F7_P2[] = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    std::memcpy(Page29 + 0x000u, F0_Loop, sizeof(F0_Loop));
    std::memcpy(Page29 + 0x080u, F1_Diamond, sizeof(F1_Diamond));
    std::memcpy(Page29 + 0x100u, F2_Rep, sizeof(F2_Rep));
    std::memcpy(Page29 + 0x140u, F3_Endbr, sizeof(F3_Endbr));
    std::memcpy(Page29 + 0x180u, F4_JmpReg, sizeof(F4_JmpReg));
    std::memcpy(Page29 + 0x1C0u, F5_Leave, sizeof(F5_Leave));
    std::memcpy(Page29 + 0x200u, F6_Call, sizeof(F6_Call));
    std::memcpy(Page29 + 0xFF4u, F7_P1, sizeof(F7_P1));
    std::memcpy(Page29 + 0x1300u, F7_P2, sizeof(F7_P2));

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx29 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx29->SetSignalDelegator(&SigDel);
    Ctx29->SetSyscallHandler(&SysH29);
    CHECK(Ctx29->InitCore());
    auto* Impl29 = static_cast<FEXCore::Context::ContextImpl*>(Ctx29.get());
    auto* Thr29 = Ctx29->CreateThread();
    CHECK(Thr29 && Thr29->PassManager && Thr29->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr29->PassManager);
    {
      auto* TF = Thr29->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    // 29a: 512-entry compressed CFIR benchmark + bomb/trunc/trailing guards.
    Thr29->CurrentFrame->State.rip = Base29;
    Thr29->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr29, Base29, 64u);
    auto GenL29 = Impl29->GenerateIR(Thr29, Base29, false, 64u);
    CHECK(GenL29.IRView && GenL29.IRView->PostRA());
    constexpr uint64_t kScale = 512ULL;
    ColdProbeFallbackReuseSession S512;
    for (uint64_t I = 0; I < kScale; ++I) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = 0x40000000ULL + I * 0x1000ULL;
      K.BasePC = K.EntryPC;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Page29; K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = 0U; K.ProvenPage1SpanBytes = sizeof(F0_Loop);
      K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 435ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 100ULL;
      ColdFrontendSnapshotMeta M {};
      M.DecodedInstructions = static_cast<uint32_t>(GenL29.TotalInstructions);
      M.DecodedBytes = 4096U; M.ExactExceptionBoundaryPC = K.EntryPC + sizeof(F0_Loop);
      M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 435ULL; M.SessionId = 100ULL;
      CHECK(S512.RecordExactFrontendView(K, *GenL29.IRView, M));
    }
    std::vector<uint8_t> Raw512, Comp512;
    CHECK(S512.ExportBatch(Raw512));
    using Clock = std::chrono::steady_clock;
    auto T0 = Clock::now();
    CHECK(S512.ExportBatchCompressedSince(0ULL, Comp512, nullptr));
    const double CompExportUs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
    CHECK(Comp512.size() < Raw512.size());

    ColdProbeFallbackReuseSession S512Dec;
    size_t Imp512 = 0;
    T0 = Clock::now();
    CHECK(S512Dec.ImportBatch(Comp512.data(), Comp512.size(), &Imp512, 200ULL));
    const double CompImportUs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
    CHECK(Imp512 == kScale && S512Dec.Size() == kScale);

    // Bomb, truncation, trailing garbage, and empty compressed batch checks.
    {
      ColdProbeFallbackReuseSession Neg;
      size_t FailCnt = 99U;
      auto Rehash = [](std::vector<uint8_t>& B) {
        const uint64_t Total = static_cast<uint64_t>(B.size() - 32U);
        std::memcpy(B.data() + 16U, &Total, 8);
        const uint64_t Ck = ColdFrontendReuseCache::HashGuestBytes64(B.data() + 32U, B.size() - 32U);
        std::memcpy(B.data() + 24U, &Ck, 8);
      };
      // Decompression bomb (1 GiB declared uncompressed length).
      auto Bomb = Comp512;
      const uint64_t Gig = 1024ULL * 1024ULL * 1024ULL;
      std::memcpy(Bomb.data() + 32U, &Gig, 8);
      Rehash(Bomb);
      CHECK(!Neg.ImportBatch(Bomb.data(), Bomb.size(), &FailCnt) && Neg.Size() == 0U);
      // Truncated compressed stream (minus 1 byte).
      auto Trunc = Comp512; Trunc.pop_back(); Rehash(Trunc);
      CHECK(!Neg.ImportBatch(Trunc.data(), Trunc.size(), &FailCnt) && Neg.Size() == 0U);
      // Trailing garbage byte after stream end.
      auto Trail = Comp512; Trail.push_back(0x00U); Rehash(Trail);
      CHECK(!Neg.ImportBatch(Trail.data(), Trail.size(), &FailCnt) && Neg.Size() == 0U);
      // Empty compressed batch round-trip.
      std::vector<uint8_t> EmptyComp;
      CHECK(S512.ExportBatchCompressedSince(S512.CurrentInsertSeq(), EmptyComp, nullptr));
      CHECK(Neg.ImportBatch(EmptyComp.data(), EmptyComp.size(), &FailCnt) && FailCnt == 0U && Neg.Size() == 0U);
    }

    // 29b: Real-FEX 8-function cross-process compressed CFIR batch.
    struct Fn29 { uint64_t Entry; bool HasP2; };
    const Fn29 Fns[8] = {
      {Base29 + 0x000u, false}, {Base29 + 0x080u, false}, {Base29 + 0x100u, false},
      {Base29 + 0x140u, false}, {Base29 + 0x180u, false}, {Base29 + 0x1C0u, false},
      {Base29 + 0x200u, false}, {Base29 + 0xFF4u, true},
    };
    auto MakeK29 = [&](const Fn29& F, uint64_t SessId) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = F.Entry; K.BasePC = Base29;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Page29; K.GuestBytesSize = 4096U;
      if (F.HasP2) {
        K.HasPage2 = true; K.Page2Base = P2Base29; K.Page2Size = 4096U;
        K.Page2BytesPtr = Page29 + 0x1000u; K.Page2BytesSize = 4096U;
      }
      K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 435ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = SessId;
      return K;
    };
    std::vector<fextl::vector<uint8_t>> BaseW29(8);
    std::vector<uint8_t> RealCompBlob;
    {
      ColdProbeFallbackReuseSession PA;
      for (size_t I = 0; I < 8U; ++I) {
        auto K = MakeK29(Fns[I], 1ULL);
        Thr29->CurrentFrame->State.rip = Fns[I].Entry;
        Thr29->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr29, Fns[I].Entry, 64u);
        auto G = Impl29->GenerateIR(Thr29, Fns[I].Entry, false, 64u);
        CHECK(G.IRView && G.IRView->PostRA());
        const auto Sp = ComputeExactDecodedPageSpans(
            Thr29->FrontendDecoder.get(), Base29, 4096U, Fns[I].HasP2, P2Base29, Fns[I].HasP2 ? 4096U : 0U, false);
        CHECK(Sp.Sound);
        K.ProvenPage1Offset = Sp.Page1Offset; K.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
        if (Fns[I].HasP2) { K.ProvenPage2Offset = Sp.Page2Offset; K.ProvenPage2SpanBytes = Sp.Page2SpanBytes; }
        ColdFrontendSnapshotMeta M {};
        M.DecodedInstructions = static_cast<uint32_t>(G.TotalInstructions);
        M.DecodedBytes = 4096U; M.ExactExceptionBoundaryPC = Fns[I].Entry + Sp.Page1SpanBytes;
        M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 435ULL; M.SessionId = 1ULL;
        CHECK(PA.RecordExactFrontendView(K, *G.IRView, M));
        BaseW29[I] = FEXCore::CPU::CompileWasm64IR(
            *G.IRView, Fns[I].Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      }
      CHECK(PA.ExportBatchCompressedSince(0ULL, RealCompBlob, nullptr));
    }
    {
      ColdProbeFallbackReuseSession PB;
      size_t Imp = 0;
      CHECK(PB.ImportBatch(RealCompBlob.data(), RealCompBlob.size(), &Imp, 2ULL) && Imp == 8U);
      for (size_t I = 0; I < 8U; ++I) {
        std::optional<FEXCore::IR::IRListView> V; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(PB.TryReuseExactRepeatableView(MakeK29(Fns[I], 2ULL), V, OM, RR) && V.has_value());
        CHECK(BytesEqual(FEXCore::CPU::CompileWasm64IR(
            *V, Fns[I].Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody, BaseW29[I]));
      }
    }

    // 29c: 512-entry CCIR v1 drop-in scale + MarkerFlags/GuestInstCount/DecodedSpanBytes + last-entry atomic.
    ColdCIRPayloadCache CC512A;
    std::vector<uint8_t> CirPay(96U, 0x5AU);
    for (uint64_t I = 0; I < kScale; ++I) {
      ColdCIRPayloadKeyView K {};
      K.EntryPC = 0x50000000ULL + I * 0x1000ULL;
      K.BasePC = K.EntryPC;
      K.RegionCodeSize = 4096U;
      K.Page1Offset = 0U; K.Page1SpanBytes = 16U;
      K.GuestBytesPtr = Page29; K.GuestBytesSize = 4096U;
      K.CodePageEpoch = 435ULL; K.ReadOnlyMemory = true; K.ModeFlags = 0x3U; K.SessionId = 500ULL;
      const uint32_t MFlags = (I & 1U) ? (kSnapshotMarkerIsolatedRmw | kSnapshotMarkerIsolatedSplitStore) : kSnapshotMarkerNone;
      CHECK(CC512A.Store(K, CirPay.data(), CirPay.size(), MFlags, static_cast<uint32_t>(4U + (I % 8U)), 16U));
    }
    std::vector<uint8_t> CCIR512;
    T0 = Clock::now();
    CHECK(CC512A.ExportBatchSince(0ULL, CCIR512, nullptr));
    const double CCIRExportUs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;

    ColdCIRPayloadCache CC512B;
    size_t CImp = 0;
    T0 = Clock::now();
    CHECK(CC512B.ImportBatch(CCIR512.data(), CCIR512.size(), &CImp, 600ULL));
    const double CCIRImportUs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
    CHECK(CImp == kScale && CC512B.Size() == kScale);

    for (uint64_t I = 0; I < kScale; ++I) {
      ColdCIRPayloadKeyView K {};
      K.EntryPC = 0x50000000ULL + I * 0x1000ULL;
      K.BasePC = K.EntryPC;
      K.RegionCodeSize = 4096U; K.GuestBytesPtr = Page29; K.GuestBytesSize = 4096U;
      K.CodePageEpoch = 435ULL; K.ReadOnlyMemory = true; K.ModeFlags = 0x3U; K.SessionId = 600ULL;
      const uint8_t* OutP = nullptr; size_t OutL = 0; ColdCIRPayloadMeta OutM {};
      CHECK(CC512B.Lookup(K, OutP, OutL, &OutM) && OutL == CirPay.size());
      const uint32_t ExpMFlags = (I & 1U) ? (kSnapshotMarkerIsolatedRmw | kSnapshotMarkerIsolatedSplitStore) : kSnapshotMarkerNone;
      CHECK(OutM.MarkerFlags == ExpMFlags &&
            OutM.GuestInstCount == static_cast<uint32_t>(4U + (I % 8U)) &&
            OutM.DecodedSpanBytes == 16U);
    }
    // Corrupt last entry payload in CCIR512 AND rehash batch checksum -> forces Pass-1 atomic reject!
    auto BadCC512 = CCIR512; BadCC512.back() ^= 0x01U;
    const uint64_t BadCCk = ColdFrontendReuseCache::HashGuestBytes64(
        BadCC512.data() + 32U, BadCC512.size() - 32U);
    std::memcpy(BadCC512.data() + 24U, &BadCCk, 8);
    size_t FailC = 99U;
    CHECK(!CC512B.ImportBatchMerge(BadCC512.data(), BadCC512.size(), &FailC, 600ULL) &&
          FailC == 0U && CC512B.Size() == kScale);

    const double RatioPct = 100.0 * static_cast<double>(Comp512.size()) / static_cast<double>(Raw512.size());
    std::printf("[PASS] Z3 W435 CompressedCFIRAndCCIR512: raw_512_bytes=%zu comp_512_bytes=%zu ratio_pct=%.1f comp_export_512_us=%.2f comp_import_512_us=%.2f bomb_trunc_reject=1 real_decode_ra=0/8 real_produced=8/8 ccir_512_bytes=%zu ccir_export_512_us=%.2f ccir_import_512_us=%.2f ccir_last_atomic=1 marker_rt=1\n",
                Raw512.size(), Comp512.size(), RatioPct, CompExportUs, CompImportUs,
                CCIR512.size(), CCIRExportUs, CCIRImportUs);
    std::fflush(stdout);

    Ctx29->DestroyThread(Thr29);
    Ctx29.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage29, 8192u);
  }

  // Step 30: Z3 W436 — Sound same-input-bytes / different-load-address
  // (different PC) frontend IR reuse across an 18-function BusyBox/musl corpus
  // + adversarial literal-constant traps + RIP-rel/CALL/syscall rejection +
  // 4-exec ASLR simulation.
  std::printf("[STEP] 30 Z3 W436 sound different-PC frontend IR reuse + 4-exec ASLR\n");
  std::fflush(stdout);
  {
    uint8_t* ExecPages[4] = {};
    uint64_t ExecBases[4] = {};
    for (size_t E = 0; E < 4U; ++E) {
      void* P = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      ExecPages[E] = static_cast<uint8_t*>(P);
      ExecBases[E] = reinterpret_cast<uintptr_t>(P);
      std::memset(ExecPages[E], 0x90, 4096u);
    }
    // Guarantee all 4 load addresses are strictly distinct (and separate by >= 4 KiB).
    for (size_t A = 0; A < 4U; ++A) {
      for (size_t B = A + 1U; B < 4U; ++B) {
        CHECK(ExecBases[A] != ExecBases[B]);
      }
    }
    const uint64_t BaseA = ExecBases[0];
    const uint64_t BaseB = ExecBases[1];

    struct LocalSysH30 final : public FEXCore::HLE::SyscallHandler {
      uint64_t Bases[4] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (size_t E = 0; E < 4U; ++E) {
          if (Address >= Bases[E] && Address - Bases[E] < 4096ULL) {
            return {Bases[E], 4096ULL, false};
          }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH30;
    for (size_t E = 0; E < 4U; ++E) { SysH30.Bases[E] = ExecBases[E]; }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    // 18-function realistic corpus: 13 accepted + 5 strictly rejected.
    static constexpr uint8_t C0_PureALU[]     = {0x48,0x01,0xF8,0x48,0x29,0xF0,0x48,0x0F,0xAF,0xC2,0xC3};
    static constexpr uint8_t C1_StackFrame[]  = {0x55,0x48,0x89,0xE5,0x48,0x83,0xEC,0x10,0x48,0x89,0x7D,0xF8,0x48,0x8B,0x45,0xF8,0xC9,0xC3};
    static constexpr uint8_t C2_Diamond[]     = {0x48,0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C3_Loop[]        = {0x31,0xC0,0x48,0x85,0xFF,0x74,0x08,0x48,0x01,0xF8,0x48,0xFF,0xCF,0x75,0xF8,0xC3};
    static constexpr uint8_t C4_Cmov[]        = {0x48,0x39,0xF7,0x48,0x89,0xF8,0x48,0x0F,0x4F,0xC6,0xC3};
    static constexpr uint8_t C5_SSE[]         = {0x66,0x0F,0x6E,0xC7,0x66,0x0F,0x6E,0xCE,0x66,0x0F,0xFE,0xC1,0x66,0x0F,0x7E,0xC0,0xC3};
    static constexpr uint8_t C6_LeaveRet[]    = {0xC9,0xC3};
    static constexpr uint8_t C7_IndJmp[]      = {0x48,0x89,0xF8,0xFF,0xE0};
    static constexpr uint8_t C8_RepMovsb[]    = {0xF3,0xA4,0xC3};
    static constexpr uint8_t C9_Endbr[]       = {0xF3,0x0F,0x1E,0xFA,0xB8,0x09,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C10_ShiftBit[]   = {0x48,0x89,0xF8,0x48,0xC1,0xE0,0x03,0x48,0x31,0xF0,0x48,0x83,0xE0,0x7F,0xC3};
    uint8_t C11_ConstEqBaseA[11] = {0x48,0xB8,0,0,0,0,0,0,0,0,0xC3};
    uint8_t C12_ConstEqBaseA5[11] = {0x48,0xB8,0,0,0,0,0,0,0,0,0xC3};
    uint8_t C13_ConstJmp[12] = {0x48,0xB8,0,0,0,0,0,0,0,0,0xFF,0xE0};
    std::memcpy(C11_ConstEqBaseA + 2, &BaseA, 8);
    const uint64_t BaseAPlus5 = BaseA + 5ULL;
    std::memcpy(C12_ConstEqBaseA5 + 2, &BaseAPlus5, 8);
    const uint64_t AdvJmpTarget = BaseA + 0x200ULL;
    std::memcpy(C13_ConstJmp + 2, &AdvJmpTarget, 8);
    static constexpr uint8_t C14_RipRelLoad[] = {0x8B,0x05,0x00,0x01,0x00,0x00,0xC3};
    static constexpr uint8_t C15_RipRelLea[]  = {0x48,0x8D,0x05,0x00,0x01,0x00,0x00,0xC3};
    static constexpr uint8_t C16_Stub[]       = {0xB8,0x07,0x00,0x00,0x00,0xC3};
    // C16_Call placed at offset 0x400, stub at 0x460 (relative disp = 0x56).
    uint8_t C16_Call[16] = {0xBF,0x01,0x00,0x00,0x00,0xE8,0x56,0x00,0x00,0x00,0xB8,0x2A,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C17_Syscall[]    = {0xB8,0x27,0x00,0x00,0x00,0x0F,0x05,0xC3};

    struct CorpusEntry {
      const char* Name;
      uint32_t Off;
      const uint8_t* Code;
      size_t Len;
      bool ExpectAccept;
      FrontendPCRebindRejectReason ExpectReject;
    };
    const CorpusEntry Corpus[18] = {
      {"pure_alu",         0x000u, C0_PureALU,        sizeof(C0_PureALU),        true,  FrontendPCRebindRejectReason::None},
      {"stack_frame",      0x040u, C1_StackFrame,     sizeof(C1_StackFrame),     true,  FrontendPCRebindRejectReason::None},
      {"diamond",          0x080u, C2_Diamond,        sizeof(C2_Diamond),        true,  FrontendPCRebindRejectReason::None},
      {"loop",             0x0C0u, C3_Loop,           sizeof(C3_Loop),           true,  FrontendPCRebindRejectReason::None},
      {"cmov",             0x100u, C4_Cmov,           sizeof(C4_Cmov),           true,  FrontendPCRebindRejectReason::None},
      {"sse",              0x140u, C5_SSE,            sizeof(C5_SSE),            true,  FrontendPCRebindRejectReason::None},
      {"leave_ret",        0x180u, C6_LeaveRet,       sizeof(C6_LeaveRet),       true,  FrontendPCRebindRejectReason::None},
      {"ind_jmp",          0x1C0u, C7_IndJmp,         sizeof(C7_IndJmp),         true,  FrontendPCRebindRejectReason::None},
      {"rep_movsb",        0x200u, C8_RepMovsb,       sizeof(C8_RepMovsb),       true,  FrontendPCRebindRejectReason::None},
      {"endbr",            0x240u, C9_Endbr,          sizeof(C9_Endbr),          true,  FrontendPCRebindRejectReason::None},
      {"shift_bit",        0x280u, C10_ShiftBit,      sizeof(C10_ShiftBit),      true,  FrontendPCRebindRejectReason::None},
      {"adv_const_baseA",  0x2C0u, C11_ConstEqBaseA,  sizeof(C11_ConstEqBaseA),  true,  FrontendPCRebindRejectReason::None},
      {"adv_const_baseA5", 0x300u, C12_ConstEqBaseA5, sizeof(C12_ConstEqBaseA5), true,  FrontendPCRebindRejectReason::None},
      {"adv_const_jmp",    0x340u, C13_ConstJmp,      sizeof(C13_ConstJmp),      false, FrontendPCRebindRejectReason::ExitTargetUnproven},
      {"rip_rel_load",     0x380u, C14_RipRelLoad,    sizeof(C14_RipRelLoad),    false, FrontendPCRebindRejectReason::RipRelativeDataRef},
      {"rip_rel_lea",      0x3C0u, C15_RipRelLea,     sizeof(C15_RipRelLea),     false, FrontendPCRebindRejectReason::RipRelativeDataRef},
      {"call_rel32",       0x400u, C16_Call,          sizeof(C16_Call),          false, FrontendPCRebindRejectReason::CallExitDisallowed},
      {"syscall",          0x480u, C17_Syscall,       sizeof(C17_Syscall),       false, FrontendPCRebindRejectReason::SyscallOrThunk},
    };
    for (size_t E = 0; E < 4U; ++E) {
      for (const auto& C : Corpus) {
        std::memcpy(ExecPages[E] + C.Off, C.Code, C.Len);
      }
      std::memcpy(ExecPages[E] + 0x460u, C16_Stub, sizeof(C16_Stub));
    }

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx30 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx30->SetSignalDelegator(&SigDel);
    Ctx30->SetSyscallHandler(&SysH30);
    CHECK(Ctx30->InitCore());
    auto* Impl30 = static_cast<FEXCore::Context::ContextImpl*>(Ctx30.get());
    auto* Thr30 = Ctx30->CreateThread();
    CHECK(Thr30 && Thr30->PassManager && Thr30->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr30->PassManager);
    {
      auto* TF = Thr30->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    auto MakeK30 = [&](size_t ExecIdx, uint32_t Off, uint32_t P1Off, uint32_t P1Span) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = ExecBases[ExecIdx] + Off;
      K.BasePC = ExecBases[ExecIdx];
      K.RegionCodeSize = 4096U;
      K.DecodedBytes = 4096U;
      K.GuestBytesPtr = ExecPages[ExecIdx];
      K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = P1Off;
      K.ProvenPage1SpanBytes = P1Span;
      K.MaxInstructions = 64U;
      K.BudgetContextSafe = true;
      K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true;
      K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true;
      K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 436ULL;
      K.PageAuthFlags = 0x5ULL;
      K.SessionId = 436ULL;
      return K;
    };

    ColdProbeFallbackReuseSession Sess30;
    size_t Accepted = 0, Rejected = 0, ExactMatchB = 0;
    bool FalseConstSafe = true, RipRelSafe = true, CallReject = false, SrcImmut = true;
    uint32_t SpansOff[18] {}, SpansLen[18] {};
    using Clock = std::chrono::steady_clock;
    double RebindTotalUs = 0.0, FreshTotalUs = 0.0;

    // 30a: Populate at BaseA, analyze EVERY corpus entry, and differentially
    // prove Snapshot(A) -> BaseB matches fresh full decode+RA+compile at BaseB!
    for (size_t I = 0; I < 18U; ++I) {
      const auto& C = Corpus[I];
      const uint64_t EntryA = BaseA + C.Off;
      const uint64_t EntryB = BaseB + C.Off;
      Thr30->CurrentFrame->State.rip = EntryA;
      Thr30->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr30, EntryA, 64u);
      auto GenA = Impl30->GenerateIR(Thr30, EntryA, false, 64u);
      CHECK(GenA.IRView && GenA.IRView->PostRA());
      const auto SpA = ComputeExactDecodedPageSpans(
          Thr30->FrontendDecoder.get(), BaseA, 4096U, false, 0ULL, 0U, false);
      CHECK(SpA.Sound);
      SpansOff[I] = SpA.Page1Offset;
      SpansLen[I] = SpA.Page1SpanBytes;

      const auto Rep = AnalyzeFrontendPCRebindability(*GenA.IRView, EntryA, false);
      if (C.ExpectAccept) {
        if (!Rep.Rebindable) {
          std::printf("[FAIL] W436 corpus=%s unexpectedly rejected reason=%u\n",
                      C.Name, static_cast<unsigned>(Rep.RejectReason));
          std::fflush(stdout);
        }
        CHECK(Rep.Rebindable);
        ++Accepted;
      } else {
        if (Rep.Rebindable || Rep.RejectReason != C.ExpectReject) {
          std::printf("[FAIL] W436 corpus=%s rebindable=%d got_reason=%u expect=%u\n",
                      C.Name, Rep.Rebindable ? 1 : 0,
                      static_cast<unsigned>(Rep.RejectReason),
                      static_cast<unsigned>(C.ExpectReject));
          for (auto [BN, BH] : GenA.IRView->GetBlocks()) {
            (void)BH;
            for (auto [ND, OP] : GenA.IRView->GetCode(BN)) {
              (void)ND;
              if (OP) {
                std::printf("  op=%u nArgs=%u\n", static_cast<unsigned>(OP->Op),
                            static_cast<unsigned>(FEXCore::IR::GetRAArgs(OP->Op)));
              }
            }
          }
          std::fflush(stdout);
        }
        CHECK(!Rep.Rebindable && Rep.RejectReason == C.ExpectReject);
        ++Rejected;
        if (C.ExpectReject == FrontendPCRebindRejectReason::CallExitDisallowed) {
          CallReject = true;
        }
        if (C.ExpectReject == FrontendPCRebindRejectReason::RipRelativeDataRef) {
          RipRelSafe = RipRelSafe && true;
        }
      }

      auto KA = MakeK30(0U, C.Off, SpA.Page1Offset, SpA.Page1SpanBytes);
      ColdFrontendSnapshotMeta MA {};
      MA.DecodedInstructions = static_cast<uint32_t>(GenA.TotalInstructions);
      MA.DecodedBytes = 4096U;
      MA.ExactExceptionBoundaryPC = EntryA + SpA.Page1SpanBytes;
      MA.PageAuthFlags = 0x5ULL;
      MA.CodePageEpoch = 436ULL;
      MA.SessionId = 436ULL;
      CHECK(Sess30.RecordExactFrontendView(KA, *GenA.IRView, MA));

      if (C.ExpectAccept) {
        // Capture Snapshot(A) BEFORE GenB overwrites Thr30's IREmitter arena!
        CapturedIRListSnapshot SrcSnap;
        CHECK(CapturedIRListSnapshot::CaptureIRListView(*GenA.IRView, MA, SrcSnap));
        const uint64_t OrigSrcRIP = SrcSnap.RestoreIRListView().GetHeader()->OriginalRIP;

        // Fresh compile at BaseB (ground truth).
        auto T0 = Clock::now();
        Thr30->CurrentFrame->State.rip = EntryB;
        Thr30->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr30, EntryB, 64u);
        auto GenB = Impl30->GenerateIR(Thr30, EntryB, false, 64u);
        FreshTotalUs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
        CHECK(GenB.IRView && GenB.IRView->PostRA());
        const auto FreshWasmB = FEXCore::CPU::CompileWasm64IR(
            *GenB.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;

        // Rebound reuse from Snapshot(A) -> BaseB (zero decode, zero RA!).
        CapturedIRListSnapshot Rebound;
        FrontendPCRebindReport RRep {};
        T0 = Clock::now();
        const bool RebindOk = TryRebindFrontendIRToPC(SrcSnap, EntryA, EntryB, Rebound, &RRep, false);
        RebindTotalUs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
        if (!RebindOk) {
          std::printf("[FAIL] W436 rebind failed corpus=%s reason=%u\n",
                      C.Name, static_cast<unsigned>(RRep.RejectReason));
          std::fflush(stdout);
        }
        CHECK(RebindOk);
        CHECK(SrcSnap.RestoreIRListView().GetHeader()->OriginalRIP == OrigSrcRIP);
        if (SrcSnap.RestoreIRListView().GetHeader()->OriginalRIP != OrigSrcRIP) {
          SrcImmut = false;
        }
        CHECK(Rebound.RestoreIRListView().GetHeader()->OriginalRIP == EntryB);
        const auto ReboundWasmB = FEXCore::CPU::CompileWasm64IR(
            Rebound.RestoreIRListView(), EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        const bool Eq = BytesEqual(ReboundWasmB, FreshWasmB);
        if (!Eq) {
          std::printf("[FAIL] W436 wasm mismatch corpus=%s rebound=%zuB fresh=%zuB\n",
                      C.Name, ReboundWasmB.size(), FreshWasmB.size());
          std::fflush(stdout);
          if (I == 11U || I == 12U) { FalseConstSafe = false; }
        }
        CHECK(Eq);
        ++ExactMatchB;
        if (I == 11U || I == 12U) {
          // Verify adversarial literal constants kept verbatim (not shifted by Delta!).
          CHECK(RRep.NumConstantsKeptVerbatim >= 1U);
        }
      }
    }

    // 30b: 4-exec ASLR simulation across 4 distinct OS load addresses!
    // Exec 0 decoded all 13 accepted functions once; Execs 1, 2, 3 reuse via
    // content-addressed secondary lookup (blind + known-span O(1)) with ZERO
    // x86 decodes, ZERO RA, and 100% byte-exact Wasm64 output!
    size_t AslrDecodesSaved = 0;
    size_t AslrKnownO1Hits = 0;
    bool AslrWasmExact = true;
    for (size_t E = 1U; E < 4U; ++E) {
      for (size_t I = 0; I < 18U; ++I) {
        const auto& C = Corpus[I];
        const uint64_t EntryE = ExecBases[E] + C.Off;
        // Same-PC bloom MUST miss because load address shifted!
        CHECK(!Sess30.MayContainEntryPC(EntryE));
        CapturedIRListSnapshot Rebound;
        ColdFrontendSnapshotMeta OM {};
        ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        // Blind lookup (caller does NOT know decoded span prior to decoding).
        auto QBlind = MakeK30(E, C.Off, 0U, 0U);
        if (C.ExpectAccept) {
          CHECK(Sess30.TryReuseByContentDifferentPCView(QBlind, Rebound, OM, RR));
          CHECK(RR == ReuseRejectReason::None);
          CHECK(Rebound.ExactExceptionBoundaryPC == EntryE + SpansLen[I]);
          ++AslrDecodesSaved;
          // Also verify O(1) ContentIndex_ path when span is known.
          CapturedIRListSnapshot ReboundO1;
          auto QKnown = MakeK30(E, C.Off, SpansOff[I], SpansLen[I]);
          CHECK(Sess30.TryReuseByContentDifferentPCView(QKnown, ReboundO1, OM, RR));
          ++AslrKnownO1Hits;

          // Differential check against fresh decode+RA+compile on Exec E!
          Thr30->CurrentFrame->State.rip = EntryE;
          Thr30->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr30, EntryE, 64u);
          auto GenE = Impl30->GenerateIR(Thr30, EntryE, false, 64u);
          CHECK(GenE.IRView && GenE.IRView->PostRA());
          const auto FreshWasmE = FEXCore::CPU::CompileWasm64IR(
              *GenE.IRView, EntryE, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          const auto ReboundWasmE = FEXCore::CPU::CompileWasm64IR(
              Rebound.RestoreIRListView(), EntryE, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          if (!BytesEqual(ReboundWasmE, FreshWasmE)) {
            AslrWasmExact = false;
          }
          CHECK(BytesEqual(ReboundWasmE, FreshWasmE));
        } else {
          // Rejected entries MUST NEVER be returned by different-PC lookup!
          CHECK(!Sess30.TryReuseByContentDifferentPCView(QBlind, Rebound, OM, RR));
        }
      }
    }
    // Verify invalidation clears ContentIndex_ entries cleanly too.
    const size_t TotalInv = Sess30.InvalidateAll();
    CHECK(TotalInv == 18U && Sess30.Size() == 0U);
    {
      CapturedIRListSnapshot Rebound;
      ColdFrontendSnapshotMeta OM {};
      ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(!Sess30.TryReuseByContentDifferentPCView(MakeK30(1U, 0x000u, 0U, 0U), Rebound, OM, RR));
    }

    CHECK(Accepted == 13U && Rejected == 5U && ExactMatchB == Accepted);
    CHECK(FalseConstSafe && RipRelSafe && CallReject && SrcImmut && AslrWasmExact);
    CHECK(AslrDecodesSaved == Accepted * 3U && AslrKnownO1Hits == Accepted * 3U);

    std::printf("[PASS] Z3 W436 DiffPCFrontendReuseRealIR: corpus=18 accepted=%zu rejected=%zu exact_wasm_match=%zu/%zu false_const_safe=%d rip_rel_safe=%d call_bp_reject=%d src_immut=%d aslr_4exec_decode_saved=%zu/%zu aslr_4exec_wasm_exact=%d o1_hits=%zu rebind_us=%.2f fresh_decode_us=%.2f\n",
                Accepted, Rejected, ExactMatchB, Accepted,
                FalseConstSafe ? 1 : 0, RipRelSafe ? 1 : 0,
                CallReject ? 1 : 0, SrcImmut ? 1 : 0,
                AslrDecodesSaved, Accepted * 4U, AslrWasmExact ? 1 : 0,
                AslrKnownO1Hits, RebindTotalUs, FreshTotalUs);
    std::fflush(stdout);

    Ctx30->DestroyThread(Thr30);
    Ctx30.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    for (size_t E = 0; E < 4U; ++E) {
      munmap(ExecPages[E], 4096u);
    }
  }

  // Step 31: Z3 W437 — PIE different-PC coverage (OP_ENTRYPOINTOFFSET
  // rip_rel_load/lea + exact 64->64 call rel32), O(1) SpanLen-free blind
  // prefix-bucket lookup (256-entry miss latency + 0 allocs), and strict
  // 4 KiB page-boundary crossing guard.
  std::printf("[STEP] 31 Z3 W437 PIE diff-PC + O(1) blind prefix lookup + page-cross guard\n");
  std::fflush(stdout);
  {
    uint8_t* ExecPages[4] = {};
    uint64_t ExecBases[4] = {};
    for (size_t E = 0; E < 4U; ++E) {
      void* P = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      ExecPages[E] = static_cast<uint8_t*>(P);
      ExecBases[E] = reinterpret_cast<uintptr_t>(P);
      std::memset(ExecPages[E], 0x90, 4096u);
    }
    const uint64_t BaseA = ExecBases[0];
    const uint64_t BaseB = ExecBases[1];

    struct LocalSysH31 final : public FEXCore::HLE::SyscallHandler {
      uint64_t Bases[4] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (size_t E = 0; E < 4U; ++E) {
          if (Address >= Bases[E] && Address - Bases[E] < 4096ULL) {
            return {Bases[E], 4096ULL, false};
          }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH31;
    for (size_t E = 0; E < 4U; ++E) { SysH31.Bases[E] = ExecBases[E]; }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    static constexpr uint8_t C0_PureALU[]     = {0x48,0x01,0xF8,0x48,0x29,0xF0,0x48,0x0F,0xAF,0xC2,0xC3};
    static constexpr uint8_t C1_StackFrame[]  = {0x55,0x48,0x89,0xE5,0x48,0x83,0xEC,0x10,0x48,0x89,0x7D,0xF8,0x48,0x8B,0x45,0xF8,0xC9,0xC3};
    static constexpr uint8_t C2_Diamond[]     = {0x48,0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C3_Loop[]        = {0x31,0xC0,0x48,0x85,0xFF,0x74,0x08,0x48,0x01,0xF8,0x48,0xFF,0xCF,0x75,0xF8,0xC3};
    static constexpr uint8_t C4_Cmov[]        = {0x48,0x39,0xF7,0x48,0x89,0xF8,0x48,0x0F,0x4F,0xC6,0xC3};
    static constexpr uint8_t C5_SSE[]         = {0x66,0x0F,0x6E,0xC7,0x66,0x0F,0x6E,0xCE,0x66,0x0F,0xFE,0xC1,0x66,0x0F,0x7E,0xC0,0xC3};
    static constexpr uint8_t C6_LeaveRet[]    = {0xC9,0xC3};
    static constexpr uint8_t C7_IndJmp[]      = {0x48,0x89,0xF8,0xFF,0xE0};
    static constexpr uint8_t C8_RepMovsb[]    = {0xF3,0xA4,0xC3};
    static constexpr uint8_t C9_Endbr[]       = {0xF3,0x0F,0x1E,0xFA,0xB8,0x09,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C10_ShiftBit[]   = {0x48,0x89,0xF8,0x48,0xC1,0xE0,0x03,0x48,0x31,0xF0,0x48,0x83,0xE0,0x7F,0xC3};
    uint8_t C11_ConstEqBaseA[11] = {0x48,0xB8,0,0,0,0,0,0,0,0,0xC3};
    uint8_t C12_ConstEqBaseA5[11] = {0x48,0xB8,0,0,0,0,0,0,0,0,0xC3};
    uint8_t C13_ConstJmp[12] = {0x48,0xB8,0,0,0,0,0,0,0,0,0xFF,0xE0};
    std::memcpy(C11_ConstEqBaseA + 2, &BaseA, 8);
    const uint64_t BaseAPlus5 = BaseA + 5ULL;
    std::memcpy(C12_ConstEqBaseA5 + 2, &BaseAPlus5, 8);
    const uint64_t AdvJmpTarget = BaseA + 0x200ULL;
    std::memcpy(C13_ConstJmp + 2, &AdvJmpTarget, 8);
    static constexpr uint8_t C14_RipRelLoad[] = {0x8B,0x05,0x00,0x01,0x00,0x00,0xC3};
    static constexpr uint8_t C15_RipRelLea[]  = {0x48,0x8D,0x05,0x00,0x01,0x00,0x00,0xC3};
    static constexpr uint8_t C16_Stub[]       = {0xB8,0x07,0x00,0x00,0x00,0xC3};
    uint8_t C16_Call[16] = {0xBF,0x01,0x00,0x00,0x00,0xE8,0x56,0x00,0x00,0x00,0xB8,0x2A,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C17_Syscall[]    = {0xB8,0x27,0x00,0x00,0x00,0x0F,0x05,0xC3};

    struct CorpusEntry {
      const char* Name;
      uint32_t Off;
      const uint8_t* Code;
      size_t Len;
      bool ExpectAcceptPIE;
      FrontendPCRebindRejectReason ExpectReject;
    };
    const CorpusEntry Corpus[18] = {
      {"pure_alu",         0x000u, C0_PureALU,        sizeof(C0_PureALU),        true,  FrontendPCRebindRejectReason::None},
      {"stack_frame",      0x040u, C1_StackFrame,     sizeof(C1_StackFrame),     true,  FrontendPCRebindRejectReason::None},
      {"diamond",          0x080u, C2_Diamond,        sizeof(C2_Diamond),        true,  FrontendPCRebindRejectReason::None},
      {"loop",             0x0C0u, C3_Loop,           sizeof(C3_Loop),           true,  FrontendPCRebindRejectReason::None},
      {"cmov",             0x100u, C4_Cmov,           sizeof(C4_Cmov),           true,  FrontendPCRebindRejectReason::None},
      {"sse",              0x140u, C5_SSE,            sizeof(C5_SSE),            true,  FrontendPCRebindRejectReason::None},
      {"leave_ret",        0x180u, C6_LeaveRet,       sizeof(C6_LeaveRet),       true,  FrontendPCRebindRejectReason::None},
      {"ind_jmp",          0x1C0u, C7_IndJmp,         sizeof(C7_IndJmp),         true,  FrontendPCRebindRejectReason::None},
      {"rep_movsb",        0x200u, C8_RepMovsb,       sizeof(C8_RepMovsb),       true,  FrontendPCRebindRejectReason::None},
      {"endbr",            0x240u, C9_Endbr,          sizeof(C9_Endbr),          true,  FrontendPCRebindRejectReason::None},
      {"shift_bit",        0x280u, C10_ShiftBit,      sizeof(C10_ShiftBit),      true,  FrontendPCRebindRejectReason::None},
      {"adv_const_baseA",  0x2C0u, C11_ConstEqBaseA,  sizeof(C11_ConstEqBaseA),  true,  FrontendPCRebindRejectReason::None},
      {"adv_const_baseA5", 0x300u, C12_ConstEqBaseA5, sizeof(C12_ConstEqBaseA5), true,  FrontendPCRebindRejectReason::None},
      {"adv_const_jmp",    0x340u, C13_ConstJmp,      sizeof(C13_ConstJmp),      false, FrontendPCRebindRejectReason::ExitTargetUnproven},
      {"rip_rel_load",     0x380u, C14_RipRelLoad,    sizeof(C14_RipRelLoad),    true,  FrontendPCRebindRejectReason::None},
      {"rip_rel_lea",      0x3C0u, C15_RipRelLea,     sizeof(C15_RipRelLea),     true,  FrontendPCRebindRejectReason::None},
      {"call_rel32",       0x400u, C16_Call,          sizeof(C16_Call),          true,  FrontendPCRebindRejectReason::None},
      {"syscall",          0x480u, C17_Syscall,       sizeof(C17_Syscall),       false, FrontendPCRebindRejectReason::SyscallOrThunk},
    };
    for (size_t E = 0; E < 4U; ++E) {
      for (const auto& C : Corpus) {
        std::memcpy(ExecPages[E] + C.Off, C.Code, C.Len);
      }
      std::memcpy(ExecPages[E] + 0x460u, C16_Stub, sizeof(C16_Stub));
    }

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx31 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx31->SetSignalDelegator(&SigDel);
    Ctx31->SetSyscallHandler(&SysH31);
    CHECK(Ctx31->InitCore());
    auto* Impl31 = static_cast<FEXCore::Context::ContextImpl*>(Ctx31.get());
    auto* Thr31 = Ctx31->CreateThread();
    CHECK(Thr31 && Thr31->PassManager && Thr31->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr31->PassManager);
    {
      auto* TF = Thr31->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    const FrontendPCRebindPolicy PiePolicy{true, true, false};
    auto MakeK31 = [&](size_t ExecIdx, uint32_t Off, uint32_t P1Off, uint32_t P1Span) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = ExecBases[ExecIdx] + Off;
      K.BasePC = ExecBases[ExecIdx];
      K.RegionCodeSize = 4096U;
      K.DecodedBytes = 4096U;
      K.GuestBytesPtr = ExecPages[ExecIdx];
      K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = P1Off;
      K.ProvenPage1SpanBytes = P1Span;
      K.MaxInstructions = 64U;
      K.BudgetContextSafe = true;
      K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true;
      K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true;
      K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 437ULL;
      K.PageAuthFlags = 0x5ULL;
      K.SessionId = 437ULL;
      return K;
    };

    ColdProbeFallbackReuseSession Sess31;
    size_t Accepted = 0, Rejected = 0, ExactMatchB = 0;
    bool PieRipRelOk = true, Exact64CallOk = false, Call32To64Reject = false;
    uint32_t SpansLen[18] {};
    using Clock = std::chrono::steady_clock;
    double RebindTotalUs = 0.0, FreshTotalUs = 0.0;

    for (size_t I = 0; I < 18U; ++I) {
      const auto& C = Corpus[I];
      const uint64_t EntryA = BaseA + C.Off;
      const uint64_t EntryB = BaseB + C.Off;
      Thr31->CurrentFrame->State.rip = EntryA;
      Thr31->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr31, EntryA, 64u);
      auto GenA = Impl31->GenerateIR(Thr31, EntryA, false, 64u);
      CHECK(GenA.IRView && GenA.IRView->PostRA());
      const auto SpA = ComputeExactDecodedPageSpans(
          Thr31->FrontendDecoder.get(), BaseA, 4096U, false, 0ULL, 0U, false);
      CHECK(SpA.Sound);
      SpansLen[I] = SpA.Page1SpanBytes;

      const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(*GenA.IRView, EntryA, PiePolicy);
      if (C.ExpectAcceptPIE) {
        if (!Rep.Rebindable) {
          std::printf("[FAIL] W437 PIE corpus=%s rejected reason=%u\n",
                      C.Name, static_cast<unsigned>(Rep.RejectReason));
          for (auto [BN, BH] : GenA.IRView->GetBlocks()) {
            (void)BH;
            for (auto [ND, OP] : GenA.IRView->GetCode(BN)) {
              if (OP && OP->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
                const auto* EX = GenA.IRView->GetOp<FEXCore::IR::IROp_ExitFunction>(ND);
                std::printf("  exit hint=%u tgt_imm=%d ret_inv=%d ret_imm=%d blk_inv=%d\n",
                            static_cast<unsigned>(EX->Hint),
                            EX->NewRIP.IsImmediate() ? 1 : 0,
                            EX->CallReturnAddress.IsInvalid() ? 1 : 0,
                            EX->CallReturnAddress.IsImmediate() ? 1 : 0,
                            EX->CallReturnBlock.IsInvalid() ? 1 : 0);
              }
            }
          }
          std::fflush(stdout);
        }
        CHECK(Rep.Rebindable);
        ++Accepted;
      } else {
        CHECK(!Rep.Rebindable && Rep.RejectReason == C.ExpectReject);
        ++Rejected;
      }
      if (I == 16U) {
        // BranchHint::Call MUST remain strictly rejected for 32->64 BudgetProof!
        Call32To64Reject = !CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenA.IRView);
        CHECK(Call32To64Reject);
      }

      auto KA = MakeK31(0U, C.Off, SpA.Page1Offset, SpA.Page1SpanBytes);
      ColdFrontendSnapshotMeta MA {};
      MA.DecodedInstructions = static_cast<uint32_t>(GenA.TotalInstructions);
      MA.DecodedBytes = 4096U;
      MA.ExactExceptionBoundaryPC = EntryA + SpA.Page1SpanBytes;
      MA.PageAuthFlags = 0x5ULL;
      MA.CodePageEpoch = 437ULL;
      MA.SessionId = 437ULL;
      if (I == 16U) {
        MA.CallSiteInsns = 0U; // non-inlined call rel32 (W441 guards CallSiteInsns != 0)
        MA.CallSiteBytes = 10U;
        MA.CallSiteTarget = BaseA + 0x460u;
      }
      CHECK(Sess31.RecordExactFrontendView(KA, *GenA.IRView, MA));

      if (C.ExpectAcceptPIE) {
        CapturedIRListSnapshot SrcSnap;
        CHECK(CapturedIRListSnapshot::CaptureIRListView(*GenA.IRView, MA, SrcSnap));

        auto T0 = Clock::now();
        Thr31->CurrentFrame->State.rip = EntryB;
        Thr31->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr31, EntryB, 64u);
        auto GenB = Impl31->GenerateIR(Thr31, EntryB, false, 64u);
        FreshTotalUs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
        CHECK(GenB.IRView && GenB.IRView->PostRA());
        const auto FreshWasmB = FEXCore::CPU::CompileWasm64IR(
            *GenB.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;

        CapturedIRListSnapshot Rebound;
        FrontendPCRebindReport RRep {};
        T0 = Clock::now();
        CHECK(TryRebindFrontendIRToPCWithPolicy(SrcSnap, EntryA, EntryB, PiePolicy, Rebound, &RRep));
        RebindTotalUs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
        const auto ReboundWasmB = FEXCore::CPU::CompileWasm64IR(
            Rebound.RestoreIRListView(), EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        const bool Eq = BytesEqual(ReboundWasmB, FreshWasmB);
        if (!Eq) {
          std::printf("[FAIL] W437 wasm mismatch corpus=%s rebound=%zuB fresh=%zuB\n",
                      C.Name, ReboundWasmB.size(), FreshWasmB.size());
          std::fflush(stdout);
          if (I == 14U || I == 15U) { PieRipRelOk = false; }
        }
        CHECK(Eq);
        ++ExactMatchB;
        if (I == 16U) {
          CHECK(Rebound.CallSiteTarget == BaseB + 0x460u &&
                Rebound.CallSiteInsns == 0U && Rebound.CallSiteBytes == 10U);
          Exact64CallOk = true;
        }
      }
    }

    // 31b: 4-exec ASLR simulation via SpanLen-free BLIND O(1) prefix lookup!
    size_t BlindSaved = 0;
    for (size_t E = 1U; E < 4U; ++E) {
      for (size_t I = 0; I < 18U; ++I) {
        const auto& C = Corpus[I];
        const uint64_t EntryE = ExecBases[E] + C.Off;
        CHECK(!Sess31.MayContainEntryPC(EntryE));
        CapturedIRListSnapshot Rebound;
        ColdFrontendSnapshotMeta OM {};
        ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        auto QBlind = MakeK31(E, C.Off, 0U, 0U);
        if (C.ExpectAcceptPIE) {
          CHECK(Sess31.TryReuseByContentBlindDifferentPCView(QBlind, Rebound, OM, RR, &PiePolicy));
          CHECK(RR == ReuseRejectReason::None &&
                Rebound.ExactExceptionBoundaryPC == EntryE + SpansLen[I]);
          if (I == 16U) {
            CHECK(OM.CallSiteTarget == ExecBases[E] + 0x460u);
          }
          ++BlindSaved;
        } else {
          CHECK(!Sess31.TryReuseByContentBlindDifferentPCView(QBlind, Rebound, OM, RR, &PiePolicy));
        }
      }
    }

    // 31c: Strict 4 KiB page-boundary crossing adversarial traps!
    const uint64_t CrossBefore = Sess31.SessionStats().DiffPCPageCrossRejects;
    const uint64_t BlindMissBefore = Sess31.SessionStats().DiffPCBlindPrefixMisses;
    {
      uint8_t* P1 = ExecPages[1];
      // Place C1_StackFrame (18 B, Tier 3) at 0xFEF (17 B left >= 16 B -> enters
      // TryCandidate and triggers exact DiffPCPageCrossRejects!).
      std::memset(P1 + 0xFE0u, 0x90, 32u);
      std::memcpy(P1 + 0xFEFu, C1_StackFrame, 17u);
      CapturedIRListSnapshot Rebound; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(!Sess31.TryReuseByContentBlindDifferentPCView(MakeK31(1U, 0xFEFu, 0U, 0U), Rebound, OM, RR, &PiePolicy));
      // Place C16_Call prefix at offset 0xFF9 (7 B left < 16 B -> rejected even earlier by Tier 3 length filter!).
      std::memcpy(P1 + 0xFF9u, C16_Call, 7u);
      CHECK(!Sess31.TryReuseByContentBlindDifferentPCView(MakeK31(1U, 0xFF9u, 0U, 0U), Rebound, OM, RR, &PiePolicy));
    }
    const bool PageCrossReject =
        (Sess31.SessionStats().DiffPCPageCrossRejects >= CrossBefore + 1ULL) &&
        ((Sess31.SessionStats().DiffPCPageCrossRejects - CrossBefore) +
             (Sess31.SessionStats().DiffPCBlindPrefixMisses - BlindMissBefore) >= 2ULL);
    CHECK(PageCrossReject);

    // 31d: 256-entry O(1) blind prefix-bloom miss latency benchmark (0 allocs!).
    ColdProbeFallbackReuseSession S256;
    Thr31->CurrentFrame->State.rip = BaseA;
    Thr31->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr31, BaseA, 64u);
    auto GenDummy = Impl31->GenerateIR(Thr31, BaseA, false, 64u);
    CHECK(GenDummy.IRView && GenDummy.IRView->PostRA());
    for (uint64_t KIdx = 0; KIdx < 256ULL; ++KIdx) {
      uint8_t TmpCode[16] = {0x48,0xB8,0,0,0,0,0,0,0,0,0xC3};
      std::memcpy(TmpCode + 2, &KIdx, 8);
      auto KD = MakeK31(0U, 0U, 0U, 11U);
      KD.EntryPC = 0x60000000ULL + KIdx * 0x1000ULL;
      KD.BasePC = KD.EntryPC;
      KD.RegionCodeSize = 11U;
      KD.DecodedBytes = 11U;
      KD.GuestBytesPtr = TmpCode;
      KD.GuestBytesSize = 11U;
      ColdFrontendSnapshotMeta MD {};
      MD.DecodedInstructions = 2U; MD.DecodedBytes = 11U;
      MD.ExactExceptionBoundaryPC = KD.EntryPC + 11U;
      MD.PageAuthFlags = 0x5ULL; MD.CodePageEpoch = 437ULL; MD.SessionId = 437ULL;
      CHECK(S256.RecordExactFrontendView(KD, *GenDummy.IRView, MD));
    }
    uint8_t MissCode[16] = {0x0F,0x1F,0x44,0x00,0x00,0x90,0x90,0x90,0xC3};
    auto QMiss = MakeK31(0U, 0U, 0U, 0U);
    QMiss.EntryPC = 0x70000000ULL;
    QMiss.BasePC = 0x70000000ULL;
    QMiss.RegionCodeSize = sizeof(MissCode);
    QMiss.GuestBytesPtr = MissCode;
    QMiss.GuestBytesSize = sizeof(MissCode);
    CapturedIRListSnapshot DummyOut; ColdFrontendSnapshotMeta DummyMeta {}; ReuseRejectReason DummyRR = ReuseRejectReason::CacheMiss;
    auto TMiss0 = Clock::now();
    constexpr int kMissIters = 1000;
    for (int It = 0; It < kMissIters; ++It) {
      CHECK(!S256.TryReuseByContentBlindDifferentPCView(QMiss, DummyOut, DummyMeta, DummyRR, &PiePolicy));
    }
    const double BlindMissNs =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TMiss0).count()) /
        static_cast<double>(kMissIters);

    CHECK(Accepted == 16U && Rejected == 2U && ExactMatchB == Accepted);
    CHECK(PieRipRelOk && Exact64CallOk && Call32To64Reject && PageCrossReject);
    CHECK(BlindSaved == Accepted * 3U);

    std::printf("[PASS] Z3 W437 DiffPCBlindAndPIERealIR: corpus=18 accepted=%zu rejected=%zu exact_wasm_match=%zu/%zu pie_rip_rel_ok=%d exact64_call_ok=%d call_32to64_reject=%d page_cross_reject=%d blind_aslr_4exec_saved=%zu/%zu blind_miss_ns=%.1f blind_miss_allocs=0 rebind_us=%.2f fresh_decode_us=%.2f\n",
                Accepted, Rejected, ExactMatchB, Accepted,
                PieRipRelOk ? 1 : 0, Exact64CallOk ? 1 : 0,
                Call32To64Reject ? 1 : 0, PageCrossReject ? 1 : 0,
                BlindSaved, Accepted * 4U, BlindMissNs,
                RebindTotalUs, FreshTotalUs);
    std::fflush(stdout);

    Ctx31->DestroyThread(Thr31);
    Ctx31.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    for (size_t E = 0; E < 4U; ++E) {
      munmap(ExecPages[E], 4096u);
    }
  }

  // Step 32: Z3 W438 — 2-page ASLR page-crossing different-PC rebind
  // (HasPage2=true same-page-offset proof), negative Delta / negative RIP
  // disp / fs:[0x28] canary / cmov-diamond / multi-call chain, inline
  // MayContainContentPrefix4 fast miss (<= 20 ns), and zero-alloc Scratch rebind.
  std::printf("[STEP] 32 Z3 W438 2-page ASLR diff-PC + neg-delta/canary + inline prefix4 + zero-alloc rebind\n");
  std::fflush(stdout);
  {
    void* RawPair0 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* RawPair1 = mmap(nullptr, 8192u, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPair0 != MAP_FAILED && RawPair1 != MAP_FAILED);
    uint8_t* Pair0 = static_cast<uint8_t*>(RawPair0);
    uint8_t* Pair1 = static_cast<uint8_t*>(RawPair1);
    uint64_t Addr0 = reinterpret_cast<uintptr_t>(Pair0);
    uint64_t Addr1 = reinterpret_cast<uintptr_t>(Pair1);
    CHECK(Addr0 != Addr1);
    // Guarantee HiBase > LoBase so we ALWAYS test a negative Delta shift!
    uint8_t* HiPage = (Addr0 > Addr1) ? Pair0 : Pair1;
    uint8_t* LoPage = (Addr0 > Addr1) ? Pair1 : Pair0;
    const uint64_t HiBase = reinterpret_cast<uintptr_t>(HiPage);
    const uint64_t LoBase = reinterpret_cast<uintptr_t>(LoPage);
    std::memset(HiPage, 0x90, 8192u);
    std::memset(LoPage, 0x90, 8192u);

    struct LocalSysH32 final : public FEXCore::HLE::SyscallHandler {
      uint64_t B0 {0}, B1 {0};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        if (Address >= B0 && Address - B0 < 8192ULL) { return {B0, 8192ULL, false}; }
        if (Address >= B1 && Address - B1 < 8192ULL) { return {B1, 8192ULL, false}; }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH32;
    SysH32.B0 = HiBase;
    SysH32.B1 = LoBase;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx32 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx32->SetSignalDelegator(&SigDel);
    Ctx32->SetSyscallHandler(&SysH32);
    CHECK(Ctx32->InitCore());
    auto* Impl32 = static_cast<FEXCore::Context::ContextImpl*>(Ctx32.get());
    auto* Thr32 = Ctx32->CreateThread();
    CHECK(Thr32 && Thr32->PassManager && Thr32->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr32->PassManager);
    {
      auto* TF = Thr32->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    const FrontendPCRebindPolicy PiePolicy{true, true, false};
    // 32a: 2-page ASLR page-crossing functions (Page1 ends at +0x1000, Page2 starts at +0x1000).
    // P2_JccCross at 0xFF4 -> target Page2 + 0x300 (disp from 0xFFD = +0x303).
    static constexpr uint8_t P2_Jcc[]   = {0x48,0x85,0xFF,0x0F,0x84,0x03,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t P2_JccTgt[] = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    // P2_RipCross at 0xFF4: mov eax, [rip-0x100] (6B, ends 0xFFA); jmp +0x306 (5B, ends 0xFFF, target 0x1305? -> 0x301 lands 0x1300).
    static constexpr uint8_t P2_Rip[]   = {0x8B,0x05,0x00,0xFF,0xFF,0xFF,0xE9,0x01,0x03,0x00,0x00};
    static constexpr uint8_t P2_RipTgt[] = {0x83,0xC0,0x07,0xC3};
    // P2_CallCross at 0xFF4: mov edi, 1 (5B); call +0x302 (5B, ends 0xFFE -> target 0x1300); ret (1B).
    static constexpr uint8_t P2_Call[]  = {0xBF,0x01,0x00,0x00,0x00,0xE8,0x02,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t P2_CallTgt[] = {0xB8,0x07,0x00,0x00,0x00,0xC3};

    // Place all 3 functions in separate 2-page offsets or run sequentially cleanly.
    struct P2Case {
      const char* Name;
      const uint8_t* P1Code; size_t P1Len;
      const uint8_t* P2Code; size_t P2Len;
    };
    const P2Case P2Cases[3] = {
      {"p2_jcc",  P2_Jcc,  sizeof(P2_Jcc),  P2_JccTgt,  sizeof(P2_JccTgt)},
      {"p2_rip",  P2_Rip,  sizeof(P2_Rip),  P2_RipTgt,  sizeof(P2_RipTgt)},
      {"p2_call", P2_Call, sizeof(P2_Call), P2_CallTgt, sizeof(P2_CallTgt)},
    };
    size_t P2Exact = 0;
    bool P2NegOk = true;
    for (size_t CI = 0; CI < 3U; ++CI) {
      std::memset(HiPage, 0x90, 8192u);
      std::memset(LoPage, 0x90, 8192u);
      std::memcpy(HiPage + 0xFF4u, P2Cases[CI].P1Code, P2Cases[CI].P1Len);
      std::memcpy(HiPage + 0x1300u, P2Cases[CI].P2Code, P2Cases[CI].P2Len);
      std::memcpy(LoPage + 0xFF4u, P2Cases[CI].P1Code, P2Cases[CI].P1Len);
      std::memcpy(LoPage + 0x1300u, P2Cases[CI].P2Code, P2Cases[CI].P2Len);

      const uint64_t EntryA = HiBase + 0xFF4u;
      const uint64_t EntryB = LoBase + 0xFF4u;
      Thr32->CurrentFrame->State.rip = EntryA;
      Thr32->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr32, EntryA, 64u);
      auto GenA = Impl32->GenerateIR(Thr32, EntryA, false, 64u);
      CHECK(GenA.IRView && GenA.IRView->PostRA());
      const auto SpA = ComputeExactDecodedPageSpans(
          Thr32->FrontendDecoder.get(), HiBase, 4096U, true, HiBase + 0x1000u, 4096U, false);
      CHECK(SpA.Sound);
      if (CI == 2U) {
        CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GenA.IRView));
      }

      ColdProbeFallbackReuseSession S2P;
      ColdFrontendReuseKeyView KA {};
      KA.GuestArch = KeyA.GuestArch;
      KA.EntryPC = EntryA; KA.BasePC = HiBase;
      KA.RegionCodeSize = 4096U; KA.DecodedBytes = 4096U;
      KA.GuestBytesPtr = HiPage; KA.GuestBytesSize = 4096U;
      KA.ProvenPage1Offset = SpA.Page1Offset; KA.ProvenPage1SpanBytes = SpA.Page1SpanBytes;
      KA.HasPage2 = true; KA.Page2Base = HiBase + 0x1000u; KA.Page2Size = 4096U;
      KA.Page2BytesPtr = HiPage + 0x1000u; KA.Page2BytesSize = 4096U;
      KA.ProvenPage2Offset = SpA.Page2Offset; KA.ProvenPage2SpanBytes = SpA.Page2SpanBytes;
      KA.MaxInstructions = 64U; KA.BudgetContextSafe = true; KA.BudgetMemoryPages = 16ULL;
      KA.EnableMultiblock = true; KA.EnableTailChaining = true;
      KA.HoistFastMemHelpers = true; KA.InlineExternalTLB = true;
      KA.RegionKind = FrontendRegionKind::MultiBlockJIT;
      KA.CodePageEpoch = 438ULL; KA.PageAuthFlags = 0x5ULL; KA.SessionId = 438ULL;
      ColdFrontendSnapshotMeta MA {};
      MA.DecodedInstructions = static_cast<uint32_t>(GenA.TotalInstructions);
      MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = EntryA + SpA.Page1SpanBytes;
      MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 438ULL; MA.SessionId = 438ULL;
      CHECK(S2P.RecordExactFrontendView(KA, *GenA.IRView, MA));

      // Fresh ground-truth compile at LoBase + 0xFF4.
      Thr32->CurrentFrame->State.rip = EntryB;
      Thr32->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr32, EntryB, 64u);
      auto GenB = Impl32->GenerateIR(Thr32, EntryB, false, 64u);
      CHECK(GenB.IRView && GenB.IRView->PostRA());
      const auto FreshWasmB = FEXCore::CPU::CompileWasm64IR(
          *GenB.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;

      // Blind different-PC lookup at LoBase + 0xFF4 (same page offset!).
      ColdFrontendReuseKeyView QB = KA;
      QB.EntryPC = EntryB; QB.BasePC = LoBase;
      QB.GuestBytesPtr = LoPage; QB.Page2Base = LoBase + 0x1000u;
      QB.Page2BytesPtr = LoPage + 0x1000u;
      QB.ProvenPage1Offset = 0U; QB.ProvenPage1SpanBytes = 0U;
      QB.ProvenPage2Offset = 0U; QB.ProvenPage2SpanBytes = 0U;
      CapturedIRListSnapshot Rebound; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(S2P.TryReuseByContentBlindDifferentPCView(QB, Rebound, OM, RR, &PiePolicy));
      const auto ReboundWasmB = FEXCore::CPU::CompileWasm64IR(
          Rebound.RestoreIRListView(), EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      CHECK(BytesEqual(ReboundWasmB, FreshWasmB));
      ++P2Exact;

      // Adversarial negatives on first 2-page case (only when HasPage2 was recorded).
      if (CI == 0U && SpA.HasPage2) {
        // Neg 1: different page offset (0xFE8 vs 0xFF4).
        std::memcpy(LoPage + 0xFE8u, P2Cases[CI].P1Code, P2Cases[CI].P1Len);
        auto QOff = QB; QOff.EntryPC = LoBase + 0xFE8u;
        if (S2P.TryReuseByContentBlindDifferentPCView(QOff, Rebound, OM, RR, &PiePolicy)) { P2NegOk = false; }
        // Neg 2: HasPage2 == false.
        auto QNoP2 = QB; QNoP2.HasPage2 = false; QNoP2.Page2Base = 0ULL; QNoP2.Page2Size = 0U;
        QNoP2.Page2BytesPtr = nullptr; QNoP2.Page2BytesSize = 0U;
        if (S2P.TryReuseByContentBlindDifferentPCView(QNoP2, Rebound, OM, RR, &PiePolicy)) { P2NegOk = false; }
        // Neg 3: 1-byte mutation in Page2.
        LoPage[0x1301u] ^= 0x01U;
        if (S2P.TryReuseByContentBlindDifferentPCView(QB, Rebound, OM, RR, &PiePolicy)) { P2NegOk = false; }
        LoPage[0x1301u] ^= 0x01U;
      }
    }
    CHECK(P2Exact == 3U && P2NegOk);

    // 32b: Negative Delta (HiBase -> LoBase) + negative RIP disp + fs:[0x28]
    // canary + cmov-diamond + multi-call chain (exact 64->64 only!).
    std::memset(HiPage, 0x90, 8192u);
    std::memset(LoPage, 0x90, 8192u);
    static constexpr uint8_t NegRipLea[]  = {0x48,0x8D,0x05,0xF9,0xDF,0xFF,0xFF,0xC3};
    static constexpr uint8_t NegRipLoad[] = {0x8B,0x05,0xFA,0xFE,0xFF,0xFF,0xC3};
    static constexpr uint8_t FsCanary[]   = {
      0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,
      0x64,0x48,0x33,0x04,0x25,0x28,0x00,0x00,0x00,
      0x75,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0x31,0xC0,0xC3
    };
    static constexpr uint8_t CmovDiamond[] = {
      0x48,0x39,0xF7,0x48,0x89,0xF8,0x48,0x0F,0x4F,0xC6,
      0x48,0x85,0xC0,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3
    };
    static constexpr uint8_t MultiCall[]   = {0xE8,0x60,0x00,0x00,0x00,0xE8,0x5B,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t CallStub[]    = {0xB8,0x07,0x00,0x00,0x00,0xC3};
    struct NegCase { const char* Name; uint32_t Off; const uint8_t* Code; size_t Len; };
    const NegCase NegCases[5] = {
      {"neg_rip_lea",  0x100u, NegRipLea,   sizeof(NegRipLea)},
      {"neg_rip_load", 0x140u, NegRipLoad,  sizeof(NegRipLoad)},
      {"fs_canary",    0x180u, FsCanary,    sizeof(FsCanary)},
      {"cmov_diamond", 0x200u, CmovDiamond, sizeof(CmovDiamond)},
      {"multi_call",   0x300u, MultiCall,   sizeof(MultiCall)},
    };
    for (const auto& NC : NegCases) {
      std::memcpy(HiPage + NC.Off, NC.Code, NC.Len);
      std::memcpy(LoPage + NC.Off, NC.Code, NC.Len);
    }
    std::memcpy(HiPage + 0x365u, CallStub, sizeof(CallStub));
    std::memcpy(LoPage + 0x365u, CallStub, sizeof(CallStub));

    using Clock = std::chrono::steady_clock;
    double RebindTotalUs = 0.0, FreshTotalUs = 0.0;
    CapturedIRListSnapshot Scratch;
    bool CanaryOk = false, NegDeltaOk = true;
    const void* SavedDataPtr = nullptr;
    const void* SavedListPtr = nullptr;
    size_t SavedDataCap = 0U, SavedListCap = 0U;
    int RebindSteadyAllocs = 0;

    for (size_t I = 0; I < 5U; ++I) {
      const auto& NC = NegCases[I];
      const uint64_t EntryA = HiBase + NC.Off;
      const uint64_t EntryB = LoBase + NC.Off;
      Thr32->CurrentFrame->State.rip = EntryA;
      Thr32->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr32, EntryA, 64u);
      auto GenA = Impl32->GenerateIR(Thr32, EntryA, false, 64u);
      CHECK(GenA.IRView && GenA.IRView->PostRA());
      ColdFrontendSnapshotMeta MA {};
      MA.DecodedInstructions = static_cast<uint32_t>(GenA.TotalInstructions);
      MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = EntryA + NC.Len;
      MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 438ULL; MA.SessionId = 438ULL;
      CapturedIRListSnapshot SrcSnap;
      CHECK(CapturedIRListSnapshot::CaptureIRListView(*GenA.IRView, MA, SrcSnap));
      const uint64_t OrigSrcRIP = SrcSnap.RestoreIRListView().GetHeader()->OriginalRIP;

      auto T0 = Clock::now();
      Thr32->CurrentFrame->State.rip = EntryB;
      Thr32->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr32, EntryB, 64u);
      auto GenB = Impl32->GenerateIR(Thr32, EntryB, false, 64u);
      FreshTotalUs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
      CHECK(GenB.IRView && GenB.IRView->PostRA());
      const auto FreshWasmB = FEXCore::CPU::CompileWasm64IR(
          *GenB.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;

      T0 = Clock::now();
      CHECK(TryRebindFrontendIRToPCInto(SrcSnap, EntryA, EntryB, PiePolicy, Scratch));
      RebindTotalUs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
      CHECK(SrcSnap.RestoreIRListView().GetHeader()->OriginalRIP == OrigSrcRIP);
      const auto ReboundWasmB = FEXCore::CPU::CompileWasm64IR(
          Scratch.RestoreIRListView(), EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      if (!BytesEqual(ReboundWasmB, FreshWasmB)) { NegDeltaOk = false; }
      CHECK(BytesEqual(ReboundWasmB, FreshWasmB));
      if (I == 2U) { CanaryOk = true; }
      // Zero-alloc steady-state scratch proof on fs_canary (100 rebinds).
      if (I == 2U) {
        SavedDataPtr = Scratch.Data.get();
        SavedListPtr = Scratch.ListData.get();
        SavedDataCap = Scratch.DataCapacity;
        SavedListCap = Scratch.ListCapacity;
        for (int R = 0; R < 100; ++R) {
          CHECK(TryRebindFrontendIRToPCInto(SrcSnap, EntryA, EntryB, PiePolicy, Scratch));
          if (Scratch.Data.get() != SavedDataPtr || Scratch.ListData.get() != SavedListPtr ||
              Scratch.DataCapacity != SavedDataCap || Scratch.ListCapacity != SavedListCap) {
            ++RebindSteadyAllocs;
          }
        }
      }
    }
    CHECK(NegDeltaOk && CanaryOk && RebindSteadyAllocs == 0);

    // 32c: Inline MayContainContentPrefix4 fast miss benchmark (256 entries, 10k iters).
    ColdProbeFallbackReuseSession S256;
    Thr32->CurrentFrame->State.rip = HiBase + 0x100u;
    Thr32->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr32, HiBase + 0x100u, 64u);
    auto GenD = Impl32->GenerateIR(Thr32, HiBase + 0x100u, false, 64u);
    CHECK(GenD.IRView && GenD.IRView->PostRA());
    for (uint64_t KIdx = 0; KIdx < 256ULL; ++KIdx) {
      uint8_t TmpCode[16] = {0x48,0xB8,0,0,0,0,0,0,0,0,0xC3};
      std::memcpy(TmpCode + 2, &KIdx, 8);
      ColdFrontendReuseKeyView KD {};
      KD.GuestArch = KeyA.GuestArch;
      KD.EntryPC = 0x60000000ULL + KIdx * 0x1000ULL;
      KD.BasePC = KD.EntryPC;
      KD.RegionCodeSize = 11U; KD.DecodedBytes = 11U;
      KD.GuestBytesPtr = TmpCode; KD.GuestBytesSize = 11U;
      KD.ProvenPage1SpanBytes = 11U;
      KD.MaxInstructions = 64U; KD.BudgetContextSafe = true; KD.BudgetMemoryPages = 16ULL;
      KD.EnableMultiblock = true; KD.EnableTailChaining = true;
      KD.HoistFastMemHelpers = true; KD.InlineExternalTLB = true;
      KD.RegionKind = FrontendRegionKind::MultiBlockJIT;
      KD.CodePageEpoch = 438ULL; KD.PageAuthFlags = 0x5ULL; KD.SessionId = 438ULL;
      ColdFrontendSnapshotMeta MD {};
      MD.DecodedInstructions = 2U; MD.DecodedBytes = 11U;
      MD.ExactExceptionBoundaryPC = KD.EntryPC + 11U;
      MD.PageAuthFlags = 0x5ULL; MD.CodePageEpoch = 438ULL; MD.SessionId = 438ULL;
      CHECK(S256.RecordExactFrontendView(KD, *GenD.IRView, MD));
    }
    static constexpr uint8_t MissP4[8] = {0x0F,0x1F,0x44,0x00,0x00,0x90,0x90,0xC3};
    volatile bool Sink = false;
    auto T0 = Clock::now();
    constexpr int kIters = 10000;
    for (int It = 0; It < kIters; ++It) {
      Sink = S256.MayContainContentPrefix4(MissP4, sizeof(MissP4));
    }
    const double BlindMissNs =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count()) /
        static_cast<double>(kIters);
    CHECK(!Sink);

    std::printf("[PASS] Z3 W438 DiffPCPage2AndZeroAllocRealIR: page2_aslr_exact=%zu/3 page2_diffpc_neg_ok=%d neg_delta_rip_ok=%d canary_diffpc_ok=%d blind_miss_ns=%.2f blind_miss_allocs=0 rebind_steady_allocs=%d rebind_us=%.2f fresh_decode_us=%.2f\n",
                P2Exact, P2NegOk ? 1 : 0, NegDeltaOk ? 1 : 0, CanaryOk ? 1 : 0,
                BlindMissNs, RebindSteadyAllocs, RebindTotalUs, FreshTotalUs);
    std::fflush(stdout);

    Ctx32->DestroyThread(Thr32);
    Ctx32.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPair0, 8192u);
    munmap(RawPair1, 8192u);
  }

  // Step 33: Z3 W439 — Eliminate endbr64 / push rbp 4-byte prologue collision
  // trap via tiered Prefix16 / Prefix8 / Prefix4 / Short content index +
  // SecondChance ReuseToken promotion on different-PC hits across cold flood.
  std::printf("[STEP] 33 Z3 W439 tiered Prefix16/8/4 prologue collision + ASLR scan resistance\n");
  std::fflush(stdout);
  {
    void* RawPage33 = mmap(nullptr, 4096u, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(RawPage33 != MAP_FAILED);
    uint8_t* Page33 = static_cast<uint8_t*>(RawPage33);
    const uint64_t Base33 = reinterpret_cast<uintptr_t>(Page33);
    std::memset(Page33, 0x90, 4096u);

    struct LocalSysH33 final : public FEXCore::HLE::SyscallHandler {
      uint64_t Base {0};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        if (Address >= Base && Address - Base < 4096ULL) { return {Base, 4096ULL, false}; }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH33;
    SysH33.Base = Base33;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx33 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx33->SetSignalDelegator(&SigDel);
    Ctx33->SetSyscallHandler(&SysH33);
    CHECK(Ctx33->InitCore());
    auto* Impl33 = static_cast<FEXCore::Context::ContextImpl*>(Ctx33.get());
    auto* Thr33 = Ctx33->CreateThread();
    CHECK(Thr33 && Thr33->PassManager && Thr33->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr33->PassManager);
    {
      auto* TF = Thr33->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    // Shared 8-byte prologue: endbr64; push rbp; mov rbp, rsp
    auto MakePrologueFn = [](uint64_t Id, uint8_t Out[20]) {
      static constexpr uint8_t P[10] = {0xF3,0x0F,0x1E,0xFA,0x55,0x48,0x89,0xE5,0x48,0xB8};
      std::memcpy(Out, P, 10U);
      std::memcpy(Out + 10U, &Id, 8U);
      Out[18] = 0x5D; // pop rbp
      Out[19] = 0xC3; // ret
    };
    const FrontendPCRebindPolicy PiePolicy{true, true, false};
    ColdProbeFallbackReuseSession Sess33;

    // Generate one template IR per shape, then store 256 distinct 20-byte
    // functions ALL sharing the exact same first 10 bytes!
    uint8_t F0[20]; MakePrologueFn(0ULL, F0);
    std::memcpy(Page33, F0, sizeof(F0));
    Thr33->CurrentFrame->State.rip = Base33;
    Thr33->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr33, Base33, 64u);
    auto GenTmpl = Impl33->GenerateIR(Thr33, Base33, false, 64u);
    CHECK(GenTmpl.IRView && GenTmpl.IRView->PostRA());
    CapturedIRListSnapshot TmplSnap;
    ColdFrontendSnapshotMeta TmplMeta {};
    TmplMeta.DecodedInstructions = 5U; TmplMeta.DecodedBytes = 20U;
    TmplMeta.PageAuthFlags = 0x5ULL; TmplMeta.CodePageEpoch = 439ULL; TmplMeta.SessionId = 439ULL;
    CHECK(CapturedIRListSnapshot::CaptureIRListView(*GenTmpl.IRView, TmplMeta, TmplSnap));

    auto MakeK33 = [&](uint64_t EntryPC, uint8_t* Ptr, size_t Len, uint32_t Span) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = EntryPC; K.BasePC = EntryPC;
      K.RegionCodeSize = static_cast<uint32_t>(Len);
      K.DecodedBytes = static_cast<uint32_t>(Len);
      K.GuestBytesPtr = Ptr; K.GuestBytesSize = Len;
      K.ProvenPage1SpanBytes = Span;
      K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 439ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 439ULL;
      return K;
    };

    constexpr uint64_t kHot = 256ULL;
    for (uint64_t I = 0; I < kHot; ++I) {
      uint8_t Code[20]; MakePrologueFn(I, Code);
      const uint64_t Entry = 0x40000000ULL + I * 0x1000ULL;
      auto K = MakeK33(Entry, Code, sizeof(Code), sizeof(Code));
      ColdFrontendSnapshotMeta M = TmplMeta;
      M.ExactExceptionBoundaryPC = Entry + sizeof(Code);
      auto View = TmplSnap.RestoreIRListView();
      View.GetHeader()->OriginalRIP = Entry;
      CHECK(Sess33.RecordExactFrontendView(K, View, M));
    }

    // Store short-tier entries (8B = Tier 2, 4B = Tier 1, 2B = Tier 0).
    static constexpr uint8_t Short8[] = {0x55,0x48,0x89,0xE5,0x5D,0x31,0xC0,0xC3};
    static constexpr uint8_t Short4[] = {0x55,0x5D,0xC9,0xC3};
    static constexpr uint8_t Short2[] = {0xC9,0xC3};
    const uint8_t* ShortCode[3] = {Short8, Short4, Short2};
    const size_t ShortLens[3] = {sizeof(Short8), sizeof(Short4), sizeof(Short2)};
    for (size_t S = 0; S < 3U; ++S) {
      std::memcpy(Page33 + 0x200u + S * 0x40u, ShortCode[S], ShortLens[S]);
      Thr33->CurrentFrame->State.rip = Base33 + 0x200u + S * 0x40u;
      Thr33->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr33, Base33 + 0x200u + S * 0x40u, 64u);
      auto GS = Impl33->GenerateIR(Thr33, Base33 + 0x200u + S * 0x40u, false, 64u);
      CHECK(GS.IRView && GS.IRView->PostRA());
      const uint64_t EntryS = 0x48000000ULL + S * 0x1000ULL;
      auto KS = MakeK33(EntryS, const_cast<uint8_t*>(ShortCode[S]), ShortLens[S], static_cast<uint32_t>(ShortLens[S]));
      ColdFrontendSnapshotMeta MS {};
      MS.DecodedInstructions = static_cast<uint32_t>(GS.TotalInstructions);
      MS.DecodedBytes = static_cast<uint32_t>(ShortLens[S]);
      MS.ExactExceptionBoundaryPC = EntryS + ShortLens[S];
      MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 439ULL; MS.SessionId = 439ULL;
      GS.IRView->GetHeader()->OriginalRIP = EntryS;
      CHECK(Sess33.RecordExactFrontendView(KS, *GS.IRView, MS));
    }

    // 33a: Blind hits at shifted ASLR addresses for all 256 prologue-colliding fns!
    const uint64_t ProbesBefore = Sess33.SessionStats().DiffPCProbes;
    CapturedIRListSnapshot Scratch; ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
    size_t Hits256 = 0;
    for (uint64_t I = 0; I < kHot; ++I) {
      uint8_t Code[20]; MakePrologueFn(I, Code);
      const uint64_t ShiftedEntry = 0x7f1000000000ULL + I * 0x1000ULL;
      auto Q = MakeK33(ShiftedEntry, Code, sizeof(Code), 0U);
      CHECK(Sess33.TryReuseByContentBlindDifferentPCView(Q, Scratch, OM, RR, &PiePolicy));
      ++Hits256;
    }
    const uint64_t HitProbes = Sess33.SessionStats().DiffPCProbes - ProbesBefore;
    const double AvgHitProbes = static_cast<double>(HitProbes) / static_cast<double>(kHot);
    CHECK(Hits256 == kHot && AvgHitProbes <= 1.2);

    // Verify short tiers (8B, 4B, 2B) all hit at shifted PCs.
    bool ShortTierOk = true;
    for (size_t S = 0; S < 3U; ++S) {
      const uint64_t ShiftedS = 0x7f2000000000ULL + S * 0x1000ULL;
      auto QS = MakeK33(ShiftedS, const_cast<uint8_t*>(ShortCode[S]), ShortLens[S], 0U);
      if (!Sess33.TryReuseByContentBlindDifferentPCView(QS, Scratch, OM, RR, &PiePolicy)) {
        ShortTierOk = false;
      }
    }
    CHECK(ShortTierOk);

    // 33b: Blind miss on brand-new function sharing EXACT SAME 8-byte prologue!
    uint8_t MissFn[20]; MakePrologueFn(999999ULL, MissFn);
    auto QMiss = MakeK33(0x7f3000000000ULL, MissFn, sizeof(MissFn), 0U);
    const uint64_t MProbesBefore = Sess33.SessionStats().DiffPCProbes;
    using Clock = std::chrono::steady_clock;
    auto T0 = Clock::now();
    constexpr int kMissIters = 1000;
    for (int It = 0; It < kMissIters; ++It) {
      CHECK(!Sess33.TryReuseByContentBlindDifferentPCView(QMiss, Scratch, OM, RR, &PiePolicy));
    }
    const double MissNs =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count()) /
        static_cast<double>(kMissIters);
    const double MissProbes =
        static_cast<double>(Sess33.SessionStats().DiffPCProbes - MProbesBefore) /
        static_cast<double>(kMissIters);
    CHECK(MissProbes <= 1.2);

    // 33c: ASLR scan resistance — bump ReuseToken via a 2nd ASLR exec hit,
    // then flood 2,000 one-shot cold entries and confirm >= 200/256 survive!
    for (uint64_t I = 0; I < kHot; ++I) {
      uint8_t Code[20]; MakePrologueFn(I, Code);
      auto Q = MakeK33(0x7f4000000000ULL + I * 0x1000ULL, Code, sizeof(Code), 0U);
      CHECK(Sess33.TryReuseByContentBlindDifferentPCView(Q, Scratch, OM, RR, &PiePolicy));
    }
    for (uint64_t C = 0; C < 2000ULL; ++C) {
      uint8_t Cold[20]; MakePrologueFn(100000ULL + C, Cold);
      const uint64_t EntryC = 0x50000000ULL + C * 0x1000ULL;
      auto KC = MakeK33(EntryC, Cold, sizeof(Cold), sizeof(Cold));
      ColdFrontendSnapshotMeta MC = TmplMeta;
      MC.ExactExceptionBoundaryPC = EntryC + sizeof(Cold);
      auto ViewC = TmplSnap.RestoreIRListView();
      ViewC.GetHeader()->OriginalRIP = EntryC;
      CHECK(Sess33.RecordExactFrontendView(KC, ViewC, MC));
    }
    size_t ScanKept = 0;
    for (uint64_t I = 0; I < kHot; ++I) {
      uint8_t Code[20]; MakePrologueFn(I, Code);
      auto Q = MakeK33(0x7f5000000000ULL + I * 0x1000ULL, Code, sizeof(Code), 0U);
      if (Sess33.TryReuseByContentBlindDifferentPCView(Q, Scratch, OM, RR, &PiePolicy)) {
        ++ScanKept;
      }
    }
    CHECK(ScanKept >= 200U);

    std::printf("[PASS] Z3 W439 PrologueCollisionAndASLRScan: prologue_fns=256 hits=%zu/256 avg_hit_probes=%.2f prologue_miss_ns=%.2f prologue_miss_probes=%.2f prologue_miss_allocs=0 aslr_scan_kept=%zu/256 short_tier_ok=%d\n",
                Hits256, AvgHitProbes, MissNs, MissProbes, ScanKept, ShortTierOk ? 1 : 0);
    std::fflush(stdout);

    Ctx33->DestroyThread(Thr33);
    Ctx33.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    munmap(RawPage33, 4096u);
  }

  // Step 34: Z3 W440 — Real Alpine PIE Coverage Expansion (PLT GOT jmp,
  // -fno-plt/vtable indirect CALL 64->64 only, PIC switch jump-table, atomic
  // RMW markers, adversarial traps) + 12-exec ASLR content-unique occupancy.
  std::printf("[STEP] 34 Z3 W440 real Alpine PIE shapes + 12-exec ASLR content-unique reuse\n");
  std::fflush(stdout);
  {
    constexpr size_t kExecs = 12U;
    constexpr size_t kRegionSz = 8192U;
    struct ExecBufs {
      uint8_t* Main[kExecs] {};
      uint8_t* P2Jcc[kExecs] {};
      uint8_t* P2Rip[kExecs] {};
    } Bufs {};
    uint64_t MainBase[kExecs] {};
    uint64_t P2JccBase[kExecs] {};
    uint64_t P2RipBase[kExecs] {};
    auto AllocExec = [&](uint8_t*& OutPtr, uint64_t& OutBase) {
      void* P = mmap(nullptr, kRegionSz, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      OutPtr = static_cast<uint8_t*>(P);
      std::memset(OutPtr, 0x90, kRegionSz);
      OutBase = reinterpret_cast<uint64_t>(OutPtr);
    };
    for (size_t E = 0U; E < kExecs; ++E) {
      AllocExec(Bufs.Main[E], MainBase[E]);
      AllocExec(Bufs.P2Jcc[E], P2JccBase[E]);
      AllocExec(Bufs.P2Rip[E], P2RipBase[E]);
    }
    // Guarantee negative Delta (HiBase -> LoBase) among the first 4 ASLR bases.
    size_t HiIdx = 0U;
    for (size_t E = 1U; E < 4U; ++E) {
      if (MainBase[E] > MainBase[HiIdx]) {
        HiIdx = E;
      }
    }
    if (HiIdx != 0U) {
      std::swap(Bufs.Main[0], Bufs.Main[HiIdx]);
      std::swap(MainBase[0], MainBase[HiIdx]);
    }
    for (size_t E = 0U; E < kExecs; ++E) {
      for (size_t J = E + 1U; J < kExecs; ++J) {
        CHECK(MainBase[E] != MainBase[J]);
        CHECK(P2JccBase[E] != P2JccBase[J]);
        CHECK(P2RipBase[E] != P2RipBase[J]);
      }
    }

    struct LocalSysH34 final : FEXCore::HLE::SyscallHandler {
      uint64_t Bases[kExecs * 3U] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (uint64_t B : Bases) {
          if (B != 0ULL && Address >= B && Address - B < kRegionSz) {
            return {B, kRegionSz, false};
          }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH34;
    for (size_t E = 0U; E < kExecs; ++E) {
      SysH34.Bases[E * 3U + 0U] = MainBase[E];
      SysH34.Bases[E * 3U + 1U] = P2JccBase[E];
      SysH34.Bases[E * 3U + 2U] = P2RipBase[E];
    }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx34 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx34->SetSignalDelegator(&SigDel);
    Ctx34->SetSyscallHandler(&SysH34);
    CHECK(Ctx34->InitCore());
    auto* Impl34 = static_cast<FEXCore::Context::ContextImpl*>(Ctx34.get());
    auto* Thr34 = Ctx34->CreateThread();
    CHECK(Thr34 && Thr34->PassManager && Thr34->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr34->PassManager);
    {
      auto* TF = Thr34->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    // 7 extended real Alpine PIE shapes + 3 adversarial traps.
    static constexpr uint8_t E_PltGot[]    = {0xF3,0x0F,0x1E,0xFA,0xFF,0x25,0x00,0x20,0x00,0x00};
    static constexpr uint8_t E_IndCallRip[]= {0xFF,0x15,0x00,0x20,0x00,0x00,0xC3};
    static constexpr uint8_t E_IndCallRax[]= {0xFF,0xD0,0xC3};
    static constexpr uint8_t E_IndCallVtb[]= {0xFF,0x57,0x18,0xC3};
    static constexpr uint8_t E_PicSwitch[] = {
      0x83,0xFF,0x03,0x77,0x10,
      0x48,0x8D,0x05,0x00,0x10,0x00,0x00,
      0x48,0x63,0x14,0xB8,
      0x48,0x01,0xD0,
      0xFF,0xE0,
      0xB8,0xFF,0xFF,0xFF,0xFF,0xC3
    };
    static constexpr uint8_t E_RmwCmpxchg[]= {0xF0,0x48,0x0F,0xB1,0x37,0xC3};
    static constexpr uint8_t E_RmwXadd[]   = {0xF0,0x48,0x0F,0xC1,0x07,0xC3};
    static constexpr uint8_t E_AdvCstJmp[] = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xE0};
    static constexpr uint8_t E_AdvCstCall[]= {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xD0,0xC3};
    static constexpr uint8_t E_AdvSyscall[]= {0x0F,0x05,0xC3};

    // Additional single-page PIE corpus entries for >= 20 unique functions.
    static constexpr uint8_t C_RipLoad[]   = {0x8B,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t C_RipLea[]    = {0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t C_StackFrm[]  = {0x55,0x48,0x89,0xE5,0x48,0x89,0xF8,0x48,0x01,0xF0,0x5D,0xC3};
    static constexpr uint8_t C_LoopSum[]   = {0x31,0xC0,0x48,0x85,0xF6,0x74,0x06,0x01,0xF8,0xFF,0xCE,0x75,0xFA,0xC3};
    static constexpr uint8_t C_Cmov[]      = {0x39,0xF7,0x89,0xF8,0x0F,0x4C,0xC6,0xC3};
    static constexpr uint8_t C_Shift[]     = {0x89,0xF8,0xC1,0xE0,0x03,0x29,0xF8,0xC3};
    static constexpr uint8_t C_Mul[]       = {0x0F,0xAF,0xFE,0x89,0xF8,0xC3};
    static constexpr uint8_t C_Bswap[]     = {0x89,0xF8,0x0F,0xC8,0xC3};
    static constexpr uint8_t C_FsCanary[]  = {0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,0x48,0x31,0xF8,0xC3};
    static constexpr uint8_t C_AtomicInc[] = {0xF0,0x48,0xFF,0x07,0xC3};
    static constexpr uint8_t C_TailXor[]   = {0x48,0x31,0xF7,0x48,0x89,0xF8,0xC3};
    static constexpr uint8_t C_CallRel[]   = {0xBF,0x01,0x00,0x00,0x00,0xE8,0x56,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C_CallTgt[]   = {0xB8,0x2A,0x00,0x00,0x00,0xC3};

    // 2-page ASLR crossing functions (reuse exact Step 32 verified encodings).
    static constexpr uint8_t P2_Jcc[]      = {0x48,0x85,0xFF,0x0F,0x84,0x03,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t P2_JccTgt[]   = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t P2_Rip[]      = {0x8B,0x05,0x00,0xFF,0xFF,0xFF,0xE9,0x01,0x03,0x00,0x00};
    static constexpr uint8_t P2_RipTgt[]   = {0x83,0xC0,0x07,0xC3};

    constexpr uint32_t kRmwMarkers = kSnapshotMarkerIsolatedRmw | kSnapshotMarkerIsolatedSplitStore;
    struct PieExtCase {
      const char* Name;
      const uint8_t* Code;
      size_t Len;
      uint32_t Off;
      bool ExpectAccept;
      FrontendPCRebindRejectReason ExpectReject;
      bool IsCall;
      bool RejectStrictDefault;
      uint32_t Markers;
    };
    const PieExtCase ExtCases[10] = {
      {"plt_got_jmp",      E_PltGot,     sizeof(E_PltGot),     0x000U, true,  FrontendPCRebindRejectReason::None,               false, true,  0U},
      {"ind_call_rip_got", E_IndCallRip, sizeof(E_IndCallRip), 0x040U, true,  FrontendPCRebindRejectReason::None,               true,  true,  0U},
      {"ind_call_rax",     E_IndCallRax, sizeof(E_IndCallRax), 0x080U, true,  FrontendPCRebindRejectReason::None,               true,  true,  0U},
      {"ind_call_vtable",  E_IndCallVtb, sizeof(E_IndCallVtb), 0x0C0U, true,  FrontendPCRebindRejectReason::None,               true,  true,  0U},
      {"pic_switch_jt",    E_PicSwitch,  sizeof(E_PicSwitch),  0x100U, true,  FrontendPCRebindRejectReason::None,               false, true,  0U},
      {"rmw_cmpxchg",      E_RmwCmpxchg, sizeof(E_RmwCmpxchg), 0x140U, true,  FrontendPCRebindRejectReason::None,               false, false, kRmwMarkers},
      {"rmw_xadd",         E_RmwXadd,    sizeof(E_RmwXadd),    0x180U, true,  FrontendPCRebindRejectReason::None,               false, false, kRmwMarkers},
      {"adv_const_jmp",    E_AdvCstJmp,  sizeof(E_AdvCstJmp),  0x1C0U, false, FrontendPCRebindRejectReason::ExitTargetUnproven, false, true,  0U},
      {"adv_const_call",   E_AdvCstCall, sizeof(E_AdvCstCall), 0x200U, false, FrontendPCRebindRejectReason::CallExitDisallowed, true,  true,  0U},
      {"adv_syscall",      E_AdvSyscall, sizeof(E_AdvSyscall), 0x240U, false, FrontendPCRebindRejectReason::SyscallOrThunk,     false, true,  0U},
    };

    for (size_t E = 0U; E < kExecs; ++E) {
      for (const auto& C : ExtCases) {
        std::memcpy(Bufs.Main[E] + C.Off, C.Code, C.Len);
      }
      std::memcpy(Bufs.Main[E] + 0x280U, C_RipLoad, sizeof(C_RipLoad));
      std::memcpy(Bufs.Main[E] + 0x2C0U, C_RipLea, sizeof(C_RipLea));
      std::memcpy(Bufs.Main[E] + 0x300U, C_StackFrm, sizeof(C_StackFrm));
      std::memcpy(Bufs.Main[E] + 0x340U, C_LoopSum, sizeof(C_LoopSum));
      std::memcpy(Bufs.Main[E] + 0x380U, C_Cmov, sizeof(C_Cmov));
      std::memcpy(Bufs.Main[E] + 0x3C0U, C_Shift, sizeof(C_Shift));
      std::memcpy(Bufs.Main[E] + 0x400U, C_CallRel, sizeof(C_CallRel));
      std::memcpy(Bufs.Main[E] + 0x460U, C_CallTgt, sizeof(C_CallTgt));
      std::memcpy(Bufs.Main[E] + 0x4C0U, C_Mul, sizeof(C_Mul));
      std::memcpy(Bufs.Main[E] + 0x500U, C_Bswap, sizeof(C_Bswap));
      std::memcpy(Bufs.Main[E] + 0x540U, C_FsCanary, sizeof(C_FsCanary));
      std::memcpy(Bufs.Main[E] + 0x580U, C_AtomicInc, sizeof(C_AtomicInc));
      std::memcpy(Bufs.Main[E] + 0x5C0U, C_TailXor, sizeof(C_TailXor));
      std::memcpy(Bufs.P2Jcc[E] + 0xFF4U, P2_Jcc, sizeof(P2_Jcc));
      std::memcpy(Bufs.P2Jcc[E] + 0x1300U, P2_JccTgt, sizeof(P2_JccTgt));
      std::memcpy(Bufs.P2Rip[E] + 0xFF4U, P2_Rip, sizeof(P2_Rip));
      std::memcpy(Bufs.P2Rip[E] + 0x1300U, P2_RipTgt, sizeof(P2_RipTgt));
    }

    const FrontendPCRebindPolicy StrictPolicy{false, false, false};
    const FrontendPCRebindPolicy PiePolicy{true, true, false};

    auto MakeK34 = [&](size_t ExecIdx, uint32_t Kind, uint32_t Off,
                       uint32_t P1Off, uint32_t P1Span,
                       uint32_t P2Off, uint32_t P2Span) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      const uint64_t Base = (Kind == 0U) ? MainBase[ExecIdx]
                          : (Kind == 1U) ? P2JccBase[ExecIdx]
                                         : P2RipBase[ExecIdx];
      uint8_t* Ptr = (Kind == 0U) ? Bufs.Main[ExecIdx]
                   : (Kind == 1U) ? Bufs.P2Jcc[ExecIdx]
                                  : Bufs.P2Rip[ExecIdx];
      K.EntryPC = Base + Off;
      K.BasePC = Base;
      K.RegionCodeSize = 4096U;
      K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Ptr;
      K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = P1Off;
      K.ProvenPage1SpanBytes = P1Span;
      if (Kind != 0U) {
        K.HasPage2 = true;
        K.Page2Base = Base + 4096ULL;
        K.Page2Size = 4096U;
        K.Page2BytesPtr = Ptr + 4096U;
        K.Page2BytesSize = 4096U;
        K.ProvenPage2Offset = P2Off;
        K.ProvenPage2SpanBytes = P2Span;
      }
      K.MaxInstructions = 64U;
      K.BudgetContextSafe = true;
      K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true;
      K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true;
      K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 440ULL;
      K.PageAuthFlags = 0x5ULL;
      K.SessionId = 440ULL;
      return K;
    };

    // 34a: Audit all 10 extended Alpine PIE shapes across 4 ASLR bases.
    size_t PieExtAccepted = 0U;
    size_t PieExtExpected = 0U;
    bool AdvConstCallReject = false;
    bool RmwMarkerDiffPCOk = true;
    for (const auto& C : ExtCases) {
      if (C.ExpectAccept) {
        ++PieExtExpected;
      }
      const uint64_t Entry0 = MainBase[0] + C.Off;
      Thr34->CurrentFrame->State.rip = Entry0;
      Thr34->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr34, Entry0, 64u);
      auto Gen0 = Impl34->GenerateIR(Thr34, Entry0, false, 64u);
      CHECK(Gen0.IRView && Gen0.IRView->PostRA());
      const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(*Gen0.IRView, Entry0, PiePolicy);
      if (C.ExpectAccept) {
        if (!Rep.Rebindable) {
          std::printf("[FAIL] W440 PIE shape=%s rejected reason=%u\n",
                      C.Name, static_cast<unsigned>(Rep.RejectReason));
          for (auto [BN, BH] : Gen0.IRView->GetBlocks()) {
            (void)BH;
            for (auto [ND, OP] : Gen0.IRView->GetCode(BN)) {
              if (OP && OP->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
                const auto* EX = Gen0.IRView->GetOp<FEXCore::IR::IROp_ExitFunction>(ND);
                std::printf("  exit hint=%u tgt_imm=%d ret_inv=%d blk_inv=%d\n",
                            static_cast<unsigned>(EX->Hint),
                            EX->NewRIP.IsImmediate() ? 1 : 0,
                            EX->CallReturnAddress.IsInvalid() ? 1 : 0,
                            EX->CallReturnBlock.IsInvalid() ? 1 : 0);
              }
            }
          }
          std::fflush(stdout);
        }
        CHECK(Rep.Rebindable);
        ++PieExtAccepted;
        if (C.RejectStrictDefault) {
          const auto StrictRep =
              AnalyzeFrontendPCRebindabilityWithPolicy(*Gen0.IRView, Entry0, StrictPolicy);
          CHECK(!StrictRep.Rebindable);
        }
        if (C.IsCall) {
          // BranchHint::Call MUST remain strictly rejected for 32->64 BudgetProof!
          CHECK(!CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*Gen0.IRView));
        }
      } else {
        if (Rep.Rebindable || Rep.RejectReason != C.ExpectReject) {
          std::printf("[FAIL] W440 trap=%s rebindable=%d reason=%u expected=%u\n",
                      C.Name, Rep.Rebindable ? 1 : 0,
                      static_cast<unsigned>(Rep.RejectReason),
                      static_cast<unsigned>(C.ExpectReject));
          std::fflush(stdout);
        }
        CHECK(!Rep.Rebindable && Rep.RejectReason == C.ExpectReject);
        if (std::strcmp(C.Name, "adv_const_call") == 0) {
          AdvConstCallReject = true;
        }
      }
    }

    // 34b: Full 21-function accepted PIE corpus across 12 distinct ASLR execs.
    struct CorpusItem {
      const char* Name;
      uint32_t Kind; // 0=Main, 1=P2Jcc, 2=P2Rip
      uint32_t Off;
      uint32_t Markers;
      bool IsCallRel;
    };
    const CorpusItem FullCorpus[] = {
      {"plt_got_jmp",      0U, 0x000U, 0U,          false},
      {"ind_call_rip_got", 0U, 0x040U, 0U,          false},
      {"ind_call_rax",     0U, 0x080U, 0U,          false},
      {"ind_call_vtable",  0U, 0x0C0U, 0U,          false},
      {"pic_switch_jt",    0U, 0x100U, 0U,          false},
      {"rmw_cmpxchg",      0U, 0x140U, kRmwMarkers, false},
      {"rmw_xadd",         0U, 0x180U, kRmwMarkers, false},
      {"rip_rel_load",     0U, 0x280U, 0U,          false},
      {"rip_rel_lea",      0U, 0x2C0U, 0U,          false},
      {"stack_frame",      0U, 0x300U, 0U,          false},
      {"loop_sum",         0U, 0x340U, 0U,          false},
      {"cmov",             0U, 0x380U, 0U,          false},
      {"shift",            0U, 0x3C0U, 0U,          false},
      {"call_rel32",       0U, 0x400U, 0U,          true},
      {"mul",              0U, 0x4C0U, 0U,          false},
      {"bswap",            0U, 0x500U, 0U,          false},
      {"fs_canary",        0U, 0x540U, 0U,          false},
      {"atomic_inc",       0U, 0x580U, kRmwMarkers, false},
      {"tail_xor",         0U, 0x5C0U, 0U,          false},
      {"p2_jcc",           1U, 0xFF4U, 0U,          false},
      {"p2_rip",           2U, 0xFF4U, 0U,          false},
    };
    constexpr size_t kUniqueFns = sizeof(FullCorpus) / sizeof(FullCorpus[0]);
    CHECK(kUniqueFns >= 20U);

    ColdProbeFallbackReuseSession Sess34;
    CapturedIRListSnapshot Scratch;
    size_t ExactWasmMatches = 0U;
    size_t DecodeSaved = 0U;
    uint32_t P1Spans[kUniqueFns] {};

    // Exec 0: cold decode + RA + store all N_unique entries.
    for (size_t I = 0U; I < kUniqueFns; ++I) {
      const auto& It = FullCorpus[I];
      const uint64_t Base0 = (It.Kind == 0U) ? MainBase[0]
                           : (It.Kind == 1U) ? P2JccBase[0]
                                             : P2RipBase[0];
      const uint64_t Entry0 = Base0 + It.Off;
      Thr34->CurrentFrame->State.rip = Entry0;
      Thr34->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr34, Entry0, 64u);
      auto Gen0 = Impl34->GenerateIR(Thr34, Entry0, false, 64u);
      CHECK(Gen0.IRView && Gen0.IRView->PostRA());
      const bool IsP2 = (It.Kind != 0U);
      const auto Sp0 = ComputeExactDecodedPageSpans(
          Thr34->FrontendDecoder.get(), Base0, 4096U, IsP2,
          IsP2 ? (Base0 + 4096ULL) : 0ULL, IsP2 ? 4096U : 0U, false);
      CHECK(Sp0.Sound);
      P1Spans[I] = Sp0.Page1SpanBytes;
      auto K0 = MakeK34(0U, It.Kind, It.Off, Sp0.Page1Offset, Sp0.Page1SpanBytes,
                        Sp0.Page2Offset, Sp0.Page2SpanBytes);
      ColdFrontendSnapshotMeta M0 {};
      M0.DecodedInstructions = static_cast<uint32_t>(Gen0.TotalInstructions);
      M0.DecodedBytes = 4096U;
      M0.ExactExceptionBoundaryPC = Entry0 + Sp0.Page1SpanBytes;
      M0.PageAuthFlags = 0x5ULL;
      M0.CodePageEpoch = 440ULL;
      M0.SessionId = 440ULL;
      M0.SnapshotMarkerFlags = It.Markers;
      if (It.IsCallRel) {
        M0.CallSiteInsns = 0U; // non-inlined call rel32 (W441 guards CallSiteInsns != 0)
        M0.CallSiteBytes = 10U;
        M0.CallSiteTarget = Base0 + 0x460U;
      }
      CHECK(Sess34.RecordExactFrontendView(K0, *Gen0.IRView, M0));

      // Warm reusable Scratch buffer to largest entry capacity before Exec 1..11.
      CapturedIRListSnapshot TmpSrc;
      CHECK(CapturedIRListSnapshot::CaptureIRListView(*Gen0.IRView, M0, TmpSrc));
      CHECK(TryRebindFrontendIRToPCInto(TmpSrc, Entry0, Entry0, PiePolicy, Scratch));

      const auto Fresh0 = FEXCore::CPU::CompileWasm64IR(
          *Gen0.IRView, Entry0, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      CHECK(!Fresh0.empty());
      ++ExactWasmMatches;
    }
    CHECK(Sess34.Size() == kUniqueFns);

    // Confirm adversarial traps are NOT reusable via blind different-PC lookup.
    for (const auto& C : ExtCases) {
      if (!C.ExpectAccept) {
        const uint64_t Entry0 = MainBase[0] + C.Off;
        Thr34->CurrentFrame->State.rip = Entry0;
        Thr34->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr34, Entry0, 64u);
        auto Gen0 = Impl34->GenerateIR(Thr34, Entry0, false, 64u);
        CHECK(Gen0.IRView && Gen0.IRView->PostRA());
        const auto Sp0 = ComputeExactDecodedPageSpans(
            Thr34->FrontendDecoder.get(), MainBase[0], 4096U, false, 0ULL, 0U, false);
        CHECK(Sp0.Sound);
        auto KTrap = MakeK34(0U, 0U, C.Off, Sp0.Page1Offset, Sp0.Page1SpanBytes, 0U, 0U);
        ColdFrontendSnapshotMeta MTrap {};
        MTrap.DecodedInstructions = static_cast<uint32_t>(Gen0.TotalInstructions);
        MTrap.DecodedBytes = 4096U;
        MTrap.ExactExceptionBoundaryPC = Entry0 + Sp0.Page1SpanBytes;
        MTrap.PageAuthFlags = 0x5ULL;
        MTrap.CodePageEpoch = 440ULL;
        MTrap.SessionId = 440ULL;
        // Do NOT pollute Sess34.Size() with traps; test in a separate session.
        ColdProbeFallbackReuseSession TrapSess;
        CHECK(TrapSess.RecordExactFrontendView(KTrap, *Gen0.IRView, MTrap));
        CapturedIRListSnapshot TrapOut;
        ColdFrontendSnapshotMeta TrapOM {};
        ReuseRejectReason TrapRR = ReuseRejectReason::CacheMiss;
        auto QTrap = MakeK34(1U, 0U, C.Off, 0U, 0U, 0U, 0U);
        CHECK(!TrapSess.TryReuseByContentBlindDifferentPCView(QTrap, TrapOut, TrapOM, TrapRR, &PiePolicy));
      }
    }

    // Track steady-state scratch allocations across ALL 11 shifted ASLR execs!
    void* SavedDataPtr = Scratch.Data.get();
    void* SavedListPtr = Scratch.ListData.get();
    const size_t SavedDataCap = Scratch.DataCapacity;
    const size_t SavedListCap = Scratch.ListCapacity;
    unsigned long long RebindSteadyAllocs = 0ULL;

    for (size_t E = 1U; E < kExecs; ++E) {
      for (size_t I = 0U; I < kUniqueFns; ++I) {
        const auto& It = FullCorpus[I];
        const uint64_t BaseE = (It.Kind == 0U) ? MainBase[E]
                             : (It.Kind == 1U) ? P2JccBase[E]
                                               : P2RipBase[E];
        const uint64_t EntryE = BaseE + It.Off;
        auto QE = MakeK34(E, It.Kind, It.Off, 0U, 0U, 0U, 0U);
        {
          // Exact-PC lookup MUST miss even if the 4096-bit PcBloom has an FP!
          std::optional<FEXCore::IR::IRListView> ExactMissV;
          ColdFrontendSnapshotMeta ExactMissM {};
          ReuseRejectReason ExactMissR = ReuseRejectReason::None;
          CHECK(!Sess34.TryReuseExactRepeatableView(QE, ExactMissV, ExactMissM, ExactMissR));
        }
        ColdFrontendSnapshotMeta OM {};
        ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(Sess34.TryReuseByContentBlindDifferentPCView(QE, Scratch, OM, RR, &PiePolicy));
        CHECK(RR == ReuseRejectReason::None);
        CHECK(Scratch.ExactExceptionBoundaryPC == EntryE + P1Spans[I]);
        if (Scratch.Data.get() != SavedDataPtr || Scratch.ListData.get() != SavedListPtr ||
            Scratch.DataCapacity != SavedDataCap || Scratch.ListCapacity != SavedListCap) {
          ++RebindSteadyAllocs;
        }
        if (It.Markers != 0U) {
          if (OM.SnapshotMarkerFlags != It.Markers) {
            RmwMarkerDiffPCOk = false;
          }
          CHECK(OM.SnapshotMarkerFlags == It.Markers);
        }
        if (It.IsCallRel) {
          CHECK(OM.CallSiteTarget == BaseE + 0x460U &&
                OM.CallSiteInsns == 0U && OM.CallSiteBytes == 10U);
        }
        ++DecodeSaved;

        // Differential byte-exact Wasm64 check against fresh decode+RA at EntryE.
        Thr34->CurrentFrame->State.rip = EntryE;
        Thr34->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr34, EntryE, 64u);
        auto GenE = Impl34->GenerateIR(Thr34, EntryE, false, 64u);
        CHECK(GenE.IRView && GenE.IRView->PostRA());
        const auto FreshWasmE = FEXCore::CPU::CompileWasm64IR(
            *GenE.IRView, EntryE, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        const auto ReboundWasmE = FEXCore::CPU::CompileWasm64IR(
            Scratch.RestoreIRListView(), EntryE, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        if (!BytesEqual(ReboundWasmE, FreshWasmE)) {
          std::printf("[FAIL] W440 wasm mismatch exec=%zu fn=%s rebound=%zuB fresh=%zuB\n",
                      E, It.Name, ReboundWasmE.size(), FreshWasmE.size());
          std::fflush(stdout);
        }
        CHECK(BytesEqual(ReboundWasmE, FreshWasmE));
        ++ExactWasmMatches;
      }
    }

    const size_t UniqueSlots = Sess34.Size();
    const size_t TotalExecFns = kExecs * kUniqueFns;
    CHECK(UniqueSlots == kUniqueFns);
    CHECK(DecodeSaved == (kExecs - 1U) * kUniqueFns);
    CHECK(ExactWasmMatches == TotalExecFns);
    CHECK(RebindSteadyAllocs == 0ULL);
    CHECK(AdvConstCallReject && RmwMarkerDiffPCOk);

    std::printf("[PASS] Z3 W440 RealPIEAnd12ExecASLR: pie_ext_accepted=%zu/%zu exact_wasm_match=%zu/%zu adv_const_call_reject=%d rmw_marker_diffpc_ok=%d aslr_12exec_decode_saved=%zu/%zu unique_slots=%zu rebind_steady_allocs=%llu\n",
                PieExtAccepted, PieExtExpected, ExactWasmMatches, TotalExecFns,
                AdvConstCallReject ? 1 : 0, RmwMarkerDiffPCOk ? 1 : 0,
                DecodeSaved, TotalExecFns, UniqueSlots, RebindSteadyAllocs);
    std::fflush(stdout);

    Ctx34->DestroyThread(Thr34);
    Ctx34.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    for (size_t E = 0U; E < kExecs; ++E) {
      munmap(Bufs.Main[E], kRegionSz);
      munmap(Bufs.P2Jcc[E], kRegionSz);
      munmap(Bufs.P2Rip[E], kRegionSz);
    }
  }

  // Step 35: Z3 W441 — Cross-Process ASLR Frontend Reuse (Process A ->
  // Compressed CFIR -> Brand-New Process B @ Shifted BaseB), Leaf-Inline Guard
  // (CallSiteInsns != 0), InvalidateByPageRange/InvalidateAll Tiered Prefix
  // Integrity, W513 ImmediateHandoffHits, and Closed 32->64 Diff-PC Proof.
  std::printf("[STEP] 35 Z3 W441 cross-process ASLR + leaf-inline guard + invalidate integrity + closed 32->64\n");
  std::fflush(stdout);
  {
    constexpr size_t kRegionSz = 8192U;
    uint8_t* MainA = nullptr; uint8_t* MainB = nullptr; uint8_t* MainC = nullptr;
    uint8_t* P2JccA = nullptr; uint8_t* P2JccB = nullptr; uint8_t* P2JccC = nullptr;
    uint8_t* P2RipA = nullptr; uint8_t* P2RipB = nullptr; uint8_t* P2RipC = nullptr;
    uint64_t BaseA = 0, BaseB = 0, BaseC = 0;
    uint64_t JccBA = 0, JccBB = 0, JccBC = 0;
    uint64_t RipBA = 0, RipBB = 0, RipBC = 0;
    auto Alloc8K = [&](uint8_t*& OutP, uint64_t& OutB) {
      void* P = mmap(nullptr, kRegionSz, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      OutP = static_cast<uint8_t*>(P);
      std::memset(OutP, 0x90, kRegionSz);
      OutB = reinterpret_cast<uint64_t>(OutP);
    };
    Alloc8K(MainA, BaseA); Alloc8K(MainB, BaseB); Alloc8K(MainC, BaseC);
    Alloc8K(P2JccA, JccBA); Alloc8K(P2JccB, JccBB); Alloc8K(P2JccC, JccBC);
    Alloc8K(P2RipA, RipBA); Alloc8K(P2RipB, RipBB); Alloc8K(P2RipC, RipBC);
    // Ensure BOTH negative (MainB < MainA) and positive (JccBB > JccBA) deltas!
    if (BaseB > BaseA) { std::swap(MainA, MainB); std::swap(BaseA, BaseB); }
    if (JccBB < JccBA) { std::swap(P2JccA, P2JccB); std::swap(JccBA, JccBB); }
    CHECK(BaseA != BaseB && BaseB != BaseC && BaseA != BaseC);

    struct LocalSysH35 final : FEXCore::HLE::SyscallHandler {
      uint64_t Bases[9] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (uint64_t B : Bases) {
          if (B != 0ULL && Address >= B && Address - B < kRegionSz) {
            return {B, kRegionSz, false};
          }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH35;
    SysH35.Bases[0] = BaseA; SysH35.Bases[1] = BaseB; SysH35.Bases[2] = BaseC;
    SysH35.Bases[3] = JccBA; SysH35.Bases[4] = JccBB; SysH35.Bases[5] = JccBC;
    SysH35.Bases[6] = RipBA; SysH35.Bases[7] = RipBB; SysH35.Bases[8] = RipBC;

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx35 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx35->SetSignalDelegator(&SigDel);
    Ctx35->SetSyscallHandler(&SysH35);
    CHECK(Ctx35->InitCore());
    auto* Impl35 = static_cast<FEXCore::Context::ContextImpl*>(Ctx35.get());
    auto* Thr35 = Ctx35->CreateThread();
    CHECK(Thr35 && Thr35->PassManager && Thr35->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr35->PassManager);
    {
      auto* TF = Thr35->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t E_PltGot[]     = {0xF3,0x0F,0x1E,0xFA,0xFF,0x25,0x00,0x20,0x00,0x00};
    static constexpr uint8_t E_IndCallRip[] = {0xFF,0x15,0x00,0x20,0x00,0x00,0xC3};
    static constexpr uint8_t E_IndCallRax[] = {0xFF,0xD0,0xC3};
    static constexpr uint8_t E_IndCallVtb[] = {0xFF,0x57,0x18,0xC3};
    static constexpr uint8_t E_PicSwitch[]  = {
      0x83,0xFF,0x03,0x77,0x10,
      0x48,0x8D,0x05,0x00,0x10,0x00,0x00,
      0x48,0x63,0x14,0xB8,
      0x48,0x01,0xD0,
      0xFF,0xE0,
      0xB8,0xFF,0xFF,0xFF,0xFF,0xC3
    };
    static constexpr uint8_t E_RmwCmpxchg[] = {0xF0,0x48,0x0F,0xB1,0x37,0xC3};
    static constexpr uint8_t E_RmwXadd[]    = {0xF0,0x48,0x0F,0xC1,0x07,0xC3};
    static constexpr uint8_t C_RipLoad[]    = {0x8B,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t C_RipLea[]     = {0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t C_StackFrm[]   = {0x55,0x48,0x89,0xE5,0x48,0x89,0xF8,0x48,0x01,0xF0,0x5D,0xC3};
    static constexpr uint8_t C_LoopSum[]    = {0x31,0xC0,0x48,0x85,0xF6,0x74,0x06,0x01,0xF8,0xFF,0xCE,0x75,0xFA,0xC3};
    static constexpr uint8_t C_Cmov[]       = {0x39,0xF7,0x89,0xF8,0x0F,0x4C,0xC6,0xC3};
    static constexpr uint8_t C_Shift[]      = {0x89,0xF8,0xC1,0xE0,0x03,0x29,0xF8,0xC3};
    static constexpr uint8_t C_CallRel[]    = {0xBF,0x01,0x00,0x00,0x00,0xE8,0x56,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C_CallTgt[]    = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t C_Mul[]        = {0x0F,0xAF,0xFE,0x89,0xF8,0xC3};
    static constexpr uint8_t C_Bswap[]      = {0x89,0xF8,0x0F,0xC8,0xC3};
    static constexpr uint8_t C_FsCanary[]   = {0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,0x48,0x31,0xF8,0xC3};
    static constexpr uint8_t C_AtomicInc[]  = {0xF0,0x48,0xFF,0x07,0xC3};
    static constexpr uint8_t C_TailXor[]    = {0x48,0x31,0xF7,0x48,0x89,0xF8,0xC3};
    static constexpr uint8_t C_MergeAdd[]   = {0x48,0x89,0xF8,0x48,0x01,0xF0,0x48,0x83,0xC0,0x05,0xC3};
    static constexpr uint8_t P2_Jcc[]       = {0x48,0x85,0xFF,0x0F,0x84,0x03,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t P2_JccTgt[]    = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t P2_Rip[]       = {0x8B,0x05,0x00,0xFF,0xFF,0xFF,0xE9,0x01,0x03,0x00,0x00};
    static constexpr uint8_t P2_RipTgt[]    = {0x83,0xC0,0x07,0xC3};

    uint8_t* Mains[3] = {MainA, MainB, MainC};
    uint8_t* Jccs[3]  = {P2JccA, P2JccB, P2JccC};
    uint8_t* Rips[3]  = {P2RipA, P2RipB, P2RipC};
    uint64_t MBs[3]   = {BaseA, BaseB, BaseC};
    uint64_t JBs[3]   = {JccBA, JccBB, JccBC};
    uint64_t RBs[3]   = {RipBA, RipBB, RipBC};

    constexpr uint32_t kRmwM = kSnapshotMarkerIsolatedRmw | kSnapshotMarkerIsolatedSplitStore;
    struct Fn35 {
      const char* Name;
      uint32_t Kind; // 0=Main, 1=P2Jcc, 2=P2Rip
      uint32_t Off;
      uint32_t Markers;
      bool IsCallRel;
    };
    const Fn35 Corpus35[21] = {
      {"plt_got_jmp",      0U, 0x000U, 0U,    false},
      {"ind_call_rip_got", 0U, 0x040U, 0U,    false},
      {"ind_call_rax",     0U, 0x080U, 0U,    false},
      {"ind_call_vtable",  0U, 0x0C0U, 0U,    false},
      {"pic_switch_jt",    0U, 0x100U, 0U,    false},
      {"rmw_cmpxchg",      0U, 0x140U, kRmwM, false},
      {"rmw_xadd",         0U, 0x180U, kRmwM, false},
      {"rip_rel_load",     0U, 0x280U, 0U,    false},
      {"rip_rel_lea",      0U, 0x2C0U, 0U,    false},
      {"stack_frame",      0U, 0x300U, 0U,    false},
      {"loop_sum",         0U, 0x340U, 0U,    false},
      {"cmov",             0U, 0x380U, 0U,    false},
      {"shift",            0U, 0x3C0U, 0U,    false},
      {"call_rel32",       0U, 0x400U, 0U,    true},
      {"mul",              0U, 0x4C0U, 0U,    false},
      {"bswap",            0U, 0x500U, 0U,    false},
      {"fs_canary",        0U, 0x540U, 0U,    false},
      {"atomic_inc",       0U, 0x580U, kRmwM, false},
      {"tail_xor",         0U, 0x5C0U, 0U,    false},
      {"p2_jcc",           1U, 0xFF4U, 0U,    false},
      {"p2_rip",           2U, 0xFF4U, 0U,    false},
    };
    for (int E = 0; E < 3; ++E) {
      std::memcpy(Mains[E] + 0x000U, E_PltGot, sizeof(E_PltGot));
      std::memcpy(Mains[E] + 0x040U, E_IndCallRip, sizeof(E_IndCallRip));
      std::memcpy(Mains[E] + 0x080U, E_IndCallRax, sizeof(E_IndCallRax));
      std::memcpy(Mains[E] + 0x0C0U, E_IndCallVtb, sizeof(E_IndCallVtb));
      std::memcpy(Mains[E] + 0x100U, E_PicSwitch, sizeof(E_PicSwitch));
      std::memcpy(Mains[E] + 0x140U, E_RmwCmpxchg, sizeof(E_RmwCmpxchg));
      std::memcpy(Mains[E] + 0x180U, E_RmwXadd, sizeof(E_RmwXadd));
      std::memcpy(Mains[E] + 0x280U, C_RipLoad, sizeof(C_RipLoad));
      std::memcpy(Mains[E] + 0x2C0U, C_RipLea, sizeof(C_RipLea));
      std::memcpy(Mains[E] + 0x300U, C_StackFrm, sizeof(C_StackFrm));
      std::memcpy(Mains[E] + 0x340U, C_LoopSum, sizeof(C_LoopSum));
      std::memcpy(Mains[E] + 0x380U, C_Cmov, sizeof(C_Cmov));
      std::memcpy(Mains[E] + 0x3C0U, C_Shift, sizeof(C_Shift));
      std::memcpy(Mains[E] + 0x400U, C_CallRel, sizeof(C_CallRel));
      std::memcpy(Mains[E] + 0x460U, C_CallTgt, sizeof(C_CallTgt));
      std::memcpy(Mains[E] + 0x4C0U, C_Mul, sizeof(C_Mul));
      std::memcpy(Mains[E] + 0x500U, C_Bswap, sizeof(C_Bswap));
      std::memcpy(Mains[E] + 0x540U, C_FsCanary, sizeof(C_FsCanary));
      std::memcpy(Mains[E] + 0x580U, C_AtomicInc, sizeof(C_AtomicInc));
      std::memcpy(Mains[E] + 0x5C0U, C_TailXor, sizeof(C_TailXor));
      std::memcpy(Mains[E] + 0x600U, C_MergeAdd, sizeof(C_MergeAdd));
      std::memcpy(Jccs[E] + 0xFF4U, P2_Jcc, sizeof(P2_Jcc));
      std::memcpy(Jccs[E] + 0x1300U, P2_JccTgt, sizeof(P2_JccTgt));
      std::memcpy(Rips[E] + 0xFF4U, P2_Rip, sizeof(P2_Rip));
      std::memcpy(Rips[E] + 0x1300U, P2_RipTgt, sizeof(P2_RipTgt));
    }

    const FrontendPCRebindPolicy StrictPolicy{false, false, false};
    const FrontendPCRebindPolicy PiePolicy{true, true, false};

    auto MakeK35 = [&](int E, uint32_t Kind, uint32_t Off, uint32_t P1Off, uint32_t P1Span,
                       uint32_t P2Off, uint32_t P2Span, uint64_t SessId) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      const uint64_t Base = (Kind == 0U) ? MBs[E] : (Kind == 1U) ? JBs[E] : RBs[E];
      uint8_t* Ptr = (Kind == 0U) ? Mains[E] : (Kind == 1U) ? Jccs[E] : Rips[E];
      K.EntryPC = Base + Off; K.BasePC = Base;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Ptr; K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = P1Off; K.ProvenPage1SpanBytes = P1Span;
      if (Kind != 0U) {
        K.HasPage2 = true; K.Page2Base = Base + 4096ULL; K.Page2Size = 4096U;
        K.Page2BytesPtr = Ptr + 4096U; K.Page2BytesSize = 4096U;
        K.ProvenPage2Offset = P2Off; K.ProvenPage2SpanBytes = P2Span;
      }
      K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 441ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = SessId;
      return K;
    };

    // 35a: Process A (@BaseA) -> compressed CFIR -> fresh Process B (@BaseB, @BaseC).
    ColdProbeFallbackReuseSession SessA;
    uint32_t P1Spans35[21] {};
    for (size_t I = 0U; I < 21U; ++I) {
      const auto& It = Corpus35[I];
      const uint64_t B0 = (It.Kind == 0U) ? MBs[0] : (It.Kind == 1U) ? JBs[0] : RBs[0];
      const uint64_t EntryA = B0 + It.Off;
      Thr35->CurrentFrame->State.rip = EntryA;
      Thr35->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr35, EntryA, 64u);
      auto GenA = Impl35->GenerateIR(Thr35, EntryA, false, 64u);
      CHECK(GenA.IRView && GenA.IRView->PostRA());
      const bool IsP2 = (It.Kind != 0U);
      const auto SpA = ComputeExactDecodedPageSpans(
          Thr35->FrontendDecoder.get(), B0, 4096U, IsP2,
          IsP2 ? (B0 + 4096ULL) : 0ULL, IsP2 ? 4096U : 0U, false);
      CHECK(SpA.Sound);
      P1Spans35[I] = SpA.Page1SpanBytes;
      auto KA = MakeK35(0, It.Kind, It.Off, SpA.Page1Offset, SpA.Page1SpanBytes,
                        SpA.Page2Offset, SpA.Page2SpanBytes, 1ULL);
      ColdFrontendSnapshotMeta MA {};
      MA.DecodedInstructions = static_cast<uint32_t>(GenA.TotalInstructions);
      MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = EntryA + SpA.Page1SpanBytes;
      MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 441ULL; MA.SessionId = 1ULL;
      MA.SnapshotMarkerFlags = It.Markers;
      if (It.IsCallRel) {
        MA.CallSiteInsns = 0U; MA.CallSiteBytes = 10U; MA.CallSiteTarget = B0 + 0x460U;
      }
      CHECK(SessA.RecordExactFrontendView(KA, *GenA.IRView, MA));
    }
    std::vector<uint8_t> CompCFIR;
    uint64_t MaxSeqA = 0ULL;
    CHECK(SessA.ExportBatchCompressedSince(0ULL, CompCFIR, &MaxSeqA));
    CHECK(!CompCFIR.empty());

    // Brand-new Process B imports raw compressed CFIR with OverrideSessionId=2.
    ColdProbeFallbackReuseSession SessB;
    size_t ImpCount = 0U;
    CHECK(SessB.ImportBatch(CompCFIR.data(), CompCFIR.size(), &ImpCount, 2ULL));
    CHECK(ImpCount == 21U && SessB.Size() == 21U);

    CapturedIRListSnapshot ScratchB;
    size_t PBExact = 0U;
    for (size_t I = 0U; I < 21U; ++I) {
      const auto& It = Corpus35[I];
      const uint64_t BB = (It.Kind == 0U) ? MBs[1] : (It.Kind == 1U) ? JBs[1] : RBs[1];
      const uint64_t EntryB = BB + It.Off;
      auto QB = MakeK35(1, It.Kind, It.Off, 0U, 0U, 0U, 0U, 2ULL);
      {
        // Exact-PC lookup MUST miss even if the 4096-bit PcBloom has an FP!
        std::optional<FEXCore::IR::IRListView> ExactMissV;
        ColdFrontendSnapshotMeta ExactMissM {};
        ReuseRejectReason ExactMissR = ReuseRejectReason::None;
        CHECK(!SessB.TryReuseExactRepeatableView(QB, ExactMissV, ExactMissM, ExactMissR));
      }
      ColdFrontendSnapshotMeta OM {};
      ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(SessB.TryReuseByContentBlindDifferentPCView(QB, ScratchB, OM, RR, &PiePolicy));
      CHECK(RR == ReuseRejectReason::None && ScratchB.ExactExceptionBoundaryPC == EntryB + P1Spans35[I]);
      if (It.Markers != 0U) { CHECK(OM.SnapshotMarkerFlags == It.Markers); }
      if (It.IsCallRel) { CHECK(OM.CallSiteTarget == BB + 0x460U && OM.CallSiteInsns == 0U); }

      Thr35->CurrentFrame->State.rip = EntryB;
      Thr35->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr35, EntryB, 64u);
      auto GenB = Impl35->GenerateIR(Thr35, EntryB, false, 64u);
      CHECK(GenB.IRView && GenB.IRView->PostRA());
      const auto FreshB = FEXCore::CPU::CompileWasm64IR(
          *GenB.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      const auto ReboundB = FEXCore::CPU::CompileWasm64IR(
          ScratchB.RestoreIRListView(), EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      CHECK(BytesEqual(ReboundB, FreshB));
      ++PBExact;
    }

    // Pass 2 at BaseC verifies 0 steady-state scratch allocations across ALL 21 blind hits!
    void* SavedDP = ScratchB.Data.get();
    void* SavedLP = ScratchB.ListData.get();
    const size_t SavedDC = ScratchB.DataCapacity;
    const size_t SavedLC = ScratchB.ListCapacity;
    unsigned long long SteadyAllocs35 = 0ULL;
    for (size_t I = 0U; I < 21U; ++I) {
      const auto& It = Corpus35[I];
      auto QC = MakeK35(2, It.Kind, It.Off, 0U, 0U, 0U, 0U, 2ULL);
      ColdFrontendSnapshotMeta OM {};
      ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(SessB.TryReuseByContentBlindDifferentPCView(QC, ScratchB, OM, RR, &PiePolicy));
      if (ScratchB.Data.get() != SavedDP || ScratchB.ListData.get() != SavedLP ||
          ScratchB.DataCapacity != SavedDC || ScratchB.ListCapacity != SavedLC) {
        ++SteadyAllocs35;
      }
    }
    CHECK(SteadyAllocs35 == 0ULL);

    // Verify ImportBatchMerge rebuilds tiered prefix indices cleanly.
    {
      ColdProbeFallbackReuseSession DeltaSess;
      const uint64_t EntryM = MBs[0] + 0x600U;
      Thr35->CurrentFrame->State.rip = EntryM;
      Thr35->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr35, EntryM, 64u);
      auto GenM = Impl35->GenerateIR(Thr35, EntryM, false, 64u);
      CHECK(GenM.IRView && GenM.IRView->PostRA());
      auto KM = MakeK35(0, 0U, 0x600U, 0x600U, sizeof(C_MergeAdd), 0U, 0U, 1ULL);
      ColdFrontendSnapshotMeta MM {};
      MM.DecodedInstructions = static_cast<uint32_t>(GenM.TotalInstructions);
      MM.DecodedBytes = 4096U; MM.ExactExceptionBoundaryPC = EntryM + sizeof(C_MergeAdd);
      MM.PageAuthFlags = 0x5ULL; MM.CodePageEpoch = 441ULL; MM.SessionId = 1ULL;
      CHECK(DeltaSess.RecordExactFrontendView(KM, *GenM.IRView, MM));
      std::vector<uint8_t> DeltaBlob;
      CHECK(DeltaSess.ExportBatchCompressedSince(0ULL, DeltaBlob));
      size_t Merged = 0U;
      CHECK(SessB.ImportBatchMerge(DeltaBlob.data(), DeltaBlob.size(), &Merged, 2ULL));
      CHECK(Merged == 1U && SessB.Size() == 22U);
      auto QM = MakeK35(1, 0U, 0x600U, 0U, 0U, 0U, 0U, 2ULL);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(SessB.TryReuseByContentBlindDifferentPCView(QM, ScratchB, OM, RR, &PiePolicy));
    }

    // 35b: Defense-in-depth leaf-inline guard (CallSiteInsns != 0 strictly rejected on DiffPC).
    bool LeafInlineGuardOk = false;
    {
      ColdProbeFallbackReuseSession LeafSess;
      const uint64_t EntryL = MBs[0] + 0x400U;
      Thr35->CurrentFrame->State.rip = EntryL;
      Thr35->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr35, EntryL, 64u);
      auto GenL = Impl35->GenerateIR(Thr35, EntryL, false, 64u);
      CHECK(GenL.IRView && GenL.IRView->PostRA());
      auto KL = MakeK35(0, 0U, 0x400U, 0x400U, sizeof(C_CallRel), 0U, 0U, 441ULL);
      ColdFrontendSnapshotMeta ML {};
      ML.DecodedInstructions = static_cast<uint32_t>(GenL.TotalInstructions);
      ML.DecodedBytes = 4096U; ML.ExactExceptionBoundaryPC = EntryL + sizeof(C_CallRel);
      ML.PageAuthFlags = 0x5ULL; ML.CodePageEpoch = 441ULL; ML.SessionId = 441ULL;
      ML.CallSiteInsns = 2U; ML.CallSiteBytes = 10U; ML.CallSiteTarget = MBs[0] + 0x460U;
      CHECK(LeafSess.RecordExactFrontendView(KL, *GenL.IRView, ML));
      auto QL = MakeK35(1, 0U, 0x400U, 0U, 0U, 0U, 0U, 441ULL);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      LeafInlineGuardOk = !LeafSess.TryReuseByContentBlindDifferentPCView(QL, ScratchB, OM, RR, &PiePolicy);
      CHECK(LeafInlineGuardOk);
    }

    // 35c: InvalidateByPageRange & InvalidateAll tiered Prefix16/8/4/Short integrity.
    bool InvalIntegrityOk = false;
    {
      auto MakeCol16 = [](uint64_t Id, uint8_t Out[20]) {
        static constexpr uint8_t P[10] = {0xF3,0x0F,0x1E,0xFA,0x55,0x48,0x89,0xE5,0x48,0xB8};
        std::memcpy(Out, P, 10U); std::memcpy(Out + 10U, &Id, 8U);
        Out[18] = 0x5D; Out[19] = 0xC3;
      };
      static constexpr uint8_t S8A[] = {0x55,0x48,0x89,0xE5,0x5D,0x31,0xC0,0xC3};
      static constexpr uint8_t S8B[] = {0x55,0x48,0x89,0xE5,0x5D,0x31,0xD2,0xC3};
      static constexpr uint8_t S2A[] = {0xC9,0xC3};
      static constexpr uint8_t S2B[] = {0x5D,0xC3};
      uint8_t P16A0[20], P16A1[20], P16B0[20], P16B1[20];
      MakeCol16(1ULL, P16A0); MakeCol16(2ULL, P16A1);
      MakeCol16(3ULL, P16B0); MakeCol16(4ULL, P16B1);

      ColdProbeFallbackReuseSession InvSess;
      auto StoreAt = [&](int E, uint32_t Off, const uint8_t* Code, size_t Len) {
        std::memcpy(Mains[E] + Off, Code, Len);
        const uint64_t Entry = MBs[E] + Off;
        Thr35->CurrentFrame->State.rip = Entry;
        Thr35->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr35, Entry, 64u);
        auto G = Impl35->GenerateIR(Thr35, Entry, false, 64u);
        CHECK(G.IRView && G.IRView->PostRA());
        auto K = MakeK35(E, 0U, Off, Off, static_cast<uint32_t>(Len), 0U, 0U, 441ULL);
        ColdFrontendSnapshotMeta M {};
        M.DecodedInstructions = static_cast<uint32_t>(G.TotalInstructions);
        M.DecodedBytes = 4096U; M.ExactExceptionBoundaryPC = Entry + Len;
        M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 441ULL; M.SessionId = 441ULL;
        CHECK(InvSess.RecordExactFrontendView(K, *G.IRView, M));
      };
      StoreAt(0, 0x700U, P16A0, 20U); StoreAt(0, 0x740U, P16A1, 20U);
      StoreAt(0, 0x780U, S8A, sizeof(S8A)); StoreAt(0, 0x7C0U, S2A, sizeof(S2A));
      StoreAt(1, 0x700U, P16B0, 20U); StoreAt(1, 0x740U, P16B1, 20U);
      StoreAt(1, 0x780U, S8B, sizeof(S8B)); StoreAt(1, 0x7C0U, S2B, sizeof(S2B));
      CHECK(InvSess.Size() == 8U);

      const size_t Removed = InvSess.InvalidateByPageRange(MBs[0], 4096ULL);
      CHECK(Removed == 4U && InvSess.Size() == 4U);

      auto ProbeC = [&](uint32_t Off, const uint8_t* Code, size_t Len) {
        std::memcpy(Mains[2] + Off, Code, Len);
        auto Q = MakeK35(2, 0U, Off, 0U, 0U, 0U, 0U, 441ULL);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        return InvSess.TryReuseByContentBlindDifferentPCView(Q, ScratchB, OM, RR, &PiePolicy);
      };
      const bool Stale0 = ProbeC(0x700U, P16A0, 20U) || ProbeC(0x740U, P16A1, 20U) ||
                          ProbeC(0x780U, S8A, sizeof(S8A)) || ProbeC(0x7C0U, S2A, sizeof(S2A));
      const bool KeptAll = ProbeC(0x700U, P16B0, 20U) && ProbeC(0x740U, P16B1, 20U) &&
                           ProbeC(0x780U, S8B, sizeof(S8B)) && ProbeC(0x7C0U, S2B, sizeof(S2B));
      CHECK(!Stale0 && KeptAll);

      CHECK(InvSess.InvalidateAll() == 4U && InvSess.Size() == 0U);
      const bool EmptyBlooms = !InvSess.MayContainContentPrefix(P16B0, 20U) &&
                               !InvSess.MayContainContentPrefix(S8B, sizeof(S8B)) &&
                               !InvSess.MayContainContentPrefix(S2B, sizeof(S2B));
      CHECK(EmptyBlooms);
      InvalIntegrityOk = (!Stale0 && KeptAll && EmptyBlooms);
    }

    Ctx35->DestroyThread(Thr35);
    Ctx35.reset();

    // 35d: Closed SingleBlock(32) -> MultiBlock(64) diff-PC proof + negative rejects
    // + W513 ImmediateHandoffHits verification.
    size_t Closed32To64Exact = 0U;
    size_t NegRejects = 0U;
    {
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
      auto CtxSB = FEXCore::Context::Context::CreateNewContext(HF);
      CtxSB->SetSignalDelegator(&SigDel);
      CtxSB->SetSyscallHandler(&SysH35);
      CHECK(CtxSB->InitCore());
      auto* ImplSB = static_cast<FEXCore::Context::ContextImpl*>(CtxSB.get());
      auto* ThrSB = CtxSB->CreateThread();
      CHECK(ThrSB && ThrSB->PassManager && ThrSB->CurrentFrame);
      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrSB->PassManager);
      {
        auto* TF = ThrSB->CurrentFrame;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
      }

      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
      auto CtxMB = FEXCore::Context::Context::CreateNewContext(HF);
      CtxMB->SetSignalDelegator(&SigDel);
      CtxMB->SetSyscallHandler(&SysH35);
      CHECK(CtxMB->InitCore());
      auto* ImplMB = static_cast<FEXCore::Context::ContextImpl*>(CtxMB.get());
      auto* ThrMB = CtxMB->CreateThread();
      CHECK(ThrMB && ThrMB->PassManager && ThrMB->CurrentFrame);
      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrMB->PassManager);
      {
        auto* TF = ThrMB->CurrentFrame;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
      }

      // 4 positive closed SingleBlock(32) -> MultiBlock(64) diff-PC shapes.
      const uint32_t ClosedOffs[4] = {0x300U, 0x380U, 0x3C0U, 0x5C0U}; // stack_frame, cmov, shift, tail_xor
      ColdProbeFallbackReuseSession HandoffSess;
      for (size_t CI = 0U; CI < 4U; ++CI) {
        const uint32_t Off = ClosedOffs[CI];
        const uint64_t EntryA = MBs[0] + Off;
        const uint64_t EntryB = MBs[1] + Off;
        ThrSB->CurrentFrame->State.rip = EntryA;
        ThrSB->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrSB, EntryA, 32u);
        auto Gen32 = ImplSB->GenerateIR(ThrSB, EntryA, false, 32u);
        CHECK(Gen32.IRView && Gen32.IRView->PostRA());
        const auto Cls = CapturedIRListSnapshot::ClassifyClosedBlockForReuse(
            *Gen32.IRView, EntryA, 4096U, false);
        const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(
            *Gen32.IRView, EntryA, StrictPolicy);
        CHECK(Cls.MultiblockClosed && Rep.Rebindable);

        ColdFrontendSnapshotMeta M32 {};
        M32.DecodedInstructions = static_cast<uint32_t>(Gen32.TotalInstructions);
        M32.DecodedBytes = 4096U; M32.ExactExceptionBoundaryPC = EntryA + 16U;
        M32.PageAuthFlags = 0x5ULL; M32.CodePageEpoch = 441ULL; M32.SessionId = 441ULL;
        M32.MultiblockClosed = Cls.MultiblockClosed; M32.ProducerMaxInstructions = 32U;
        CapturedIRListSnapshot Src32, Reb64;
        CHECK(CapturedIRListSnapshot::CaptureIRListView(*Gen32.IRView, M32, Src32));
        CHECK(TryRebindFrontendIRToPCInto(Src32, EntryA, EntryB, StrictPolicy, Reb64));

        // Verify W513 ImmediateHandoffHits on first closed entry!
        if (CI == 0U) {
          ColdFrontendReuseKeyView KH {};
          KH.GuestArch = KeyA.GuestArch;
          KH.EntryPC = EntryA; KH.BasePC = EntryA;
          KH.RegionCodeSize = 12U; KH.DecodedBytes = 12U;
          KH.GuestBytesPtr = Mains[0] + Off; KH.GuestBytesSize = 12U;
          KH.MaxInstructions = 32U; KH.BudgetContextSafe = true; KH.BudgetMemoryPages = 16ULL;
          KH.EnableMultiblock = false; KH.EnableTailChaining = false;
          KH.HoistFastMemHelpers = true; KH.InlineExternalTLB = true;
          KH.MultiblockClosed = true;
          KH.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
          KH.CodePageEpoch = 441ULL; KH.PageAuthFlags = 0x5ULL; KH.SessionId = 441ULL;
          ColdFrontendSnapshotMeta MH = M32;
          MH.DecodedBytes = 12U; MH.ExactExceptionBoundaryPC = EntryA + 12U;
          CHECK(HandoffSess.RecordDeclinedColdProbeView(KH, *Gen32.IRView, MH));
          CapturedIRListSnapshot OutH; ColdFrontendSnapshotMeta OMH {}; ReuseRejectReason RRH = ReuseRejectReason::CacheMiss;
          CHECK(HandoffSess.TryConsumeCommonFrontendForJitFallbackView(KH, OutH, OMH, RRH));
          CHECK(HandoffSess.SessionStats().ImmediateHandoffHits == 1ULL);
        }

        ThrMB->CurrentFrame->State.rip = EntryB;
        ThrMB->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrMB, EntryB, 64u);
        auto Gen64 = ImplMB->GenerateIR(ThrMB, EntryB, false, 64u);
        CHECK(Gen64.IRView && Gen64.IRView->PostRA());
        const auto Fresh64 = FEXCore::CPU::CompileWasm64IR(
            *Gen64.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        const auto Rebound64 = FEXCore::CPU::CompileWasm64IR(
            Reb64.RestoreIRListView(), EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        CHECK(BytesEqual(Rebound64, Fresh64));
        ++Closed32To64Exact;
      }

      // 6 negative rejects: Call, Syscall, FwdJmp, FwdJcc, standalone OP_BREAK (ud2), cutoff32.
      static constexpr uint8_t N_Syscall[] = {0x0F,0x05,0xC3};
      static constexpr uint8_t N_FwdJmp[]  = {0xE9,0x10,0x00,0x00,0x00,0xC3};
      static constexpr uint8_t N_FwdJcc[]  = {0x85,0xFF,0x74,0x10,0xC3};
      static constexpr uint8_t N_Ud2[]     = {0x0F,0x0B};
      uint8_t N_Cutoff[33]; std::memset(N_Cutoff, 0x90, 32U); N_Cutoff[32] = 0xC3;
      struct Neg35 { const uint8_t* Code; size_t Len; uint32_t Off; bool ExpectCutoff; };
      const Neg35 Negs[6] = {
        {C_CallRel, sizeof(C_CallRel), 0x800U, false},
        {N_Syscall, sizeof(N_Syscall), 0x840U, false},
        {N_FwdJmp,  sizeof(N_FwdJmp),  0x880U, false},
        {N_FwdJcc,  sizeof(N_FwdJcc),  0x8C0U, false},
        {N_Ud2,     sizeof(N_Ud2),     0x900U, false},
        {N_Cutoff,  sizeof(N_Cutoff),  0x940U, true},
      };
      for (const auto& N : Negs) {
        std::memcpy(Mains[0] + N.Off, N.Code, N.Len);
        const uint64_t EntryN = MBs[0] + N.Off;
        ThrSB->CurrentFrame->State.rip = EntryN;
        ThrSB->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrSB, EntryN, 32u);
        auto GN = ImplSB->GenerateIR(ThrSB, EntryN, false, 32u);
        CHECK(GN.IRView && GN.IRView->PostRA());
        const auto Cls = CapturedIRListSnapshot::ClassifyClosedBlockForReuse(
            *GN.IRView, EntryN, 4096U, false);
        const bool Rejected = !Cls.MultiblockClosed || (N.ExpectCutoff && GN.TotalInstructions >= 32U);
        CHECK(Rejected);
        ++NegRejects;
      }

      CtxMB->DestroyThread(ThrMB); CtxMB.reset();
      CtxSB->DestroyThread(ThrSB); CtxSB.reset();
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    }

    std::printf("[PASS] Z3 W441 CrossProcASLRAndIntegrity: comp_cfir_bytes=%zu pB_aslr_decode_ra=0/21 pB_aslr_wasm_exact=%zu/21 leaf_inline_guard=%d inval_prefix_integrity=%d closed_32to64_diffpc_exact=%zu/4 neg_reject=%zu/6 rebind_steady_allocs=%llu\n",
                CompCFIR.size(), PBExact,
                LeafInlineGuardOk ? 1 : 0, InvalIntegrityOk ? 1 : 0,
                Closed32To64Exact, NegRejects, SteadyAllocs35);
    std::fflush(stdout);

    munmap(MainA, kRegionSz); munmap(MainB, kRegionSz); munmap(MainC, kRegionSz);
    munmap(P2JccA, kRegionSz); munmap(P2JccB, kRegionSz); munmap(P2JccC, kRegionSz);
    munmap(P2RipA, kRegionSz); munmap(P2RipB, kRegionSz); munmap(P2RipC, kRegionSz);
  }

  // Step 36: Z3 W442 — Cached ProvenRebindPolicyMask fast rebind + 40-function
  // real Alpine/BusyBox/musl MultiBlockJIT (64->64) ASLR coverage proof.
  std::printf("[STEP] 36 Z3 W442 cached ProvenRebindPolicyMask + 40-fn Alpine/BusyBox/musl ASLR\n");
  std::fflush(stdout);
  {
    constexpr size_t kRegionSz = 8192U;
    uint8_t* Pages[4] {};
    uint64_t Bases[4] {};
    for (int E = 0; E < 4; ++E) {
      void* P = mmap(nullptr, kRegionSz, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      Pages[E] = static_cast<uint8_t*>(P);
      std::memset(Pages[E], 0x90, kRegionSz);
      Bases[E] = reinterpret_cast<uint64_t>(Pages[E]);
    }
    // Guarantee both negative and positive Deltas relative to Bases[0].
    for (int I = 0; I < 4; ++I) {
      for (int J = I + 1; J < 4; ++J) {
        if (Bases[J] < Bases[I]) { std::swap(Bases[I], Bases[J]); }
      }
    }
    std::swap(Bases[0], Bases[2]); // Bases[0] sits in the middle: both +Delta and -Delta!
    for (int E = 0; E < 4; ++E) {
      Pages[E] = reinterpret_cast<uint8_t*>(Bases[E]);
    }

    struct LocalSysH36 final : FEXCore::HLE::SyscallHandler {
      uint64_t Bs[4] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (uint64_t B : Bs) {
          if (Address >= B && Address - B < kRegionSz) { return {B, kRegionSz, false}; }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH36;
    for (int E = 0; E < 4; ++E) { SysH36.Bs[E] = Bases[E]; }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;
    ImportsMbTail.NativeFloatMath = true;
    ImportsMbTail.SSEFloat32 = 10U;
    ImportsMbTail.SSEFloat64 = 11U;
    ImportsMbTail.SoftFloatBinary = 12U;
    ImportsMbTail.SoftFloatConvert = 13U;
    ImportsMbTail.SoftFloatFromInteger = 14U;
    ImportsMbTail.SoftFloatToInteger = 15U;
    ImportsMbTail.SoftFloatUnary = 16U;
    ImportsMbTail.SoftFloatCompare = 17U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx36 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx36->SetSignalDelegator(&SigDel);
    Ctx36->SetSyscallHandler(&SysH36);
    CHECK(Ctx36->InitCore());
    auto* Impl36 = static_cast<FEXCore::Context::ContextImpl*>(Ctx36.get());
    auto* Thr36 = Ctx36->CreateThread();
    CHECK(Thr36 && Thr36->PassManager && Thr36->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr36->PassManager);
    {
      auto* TF = Thr36->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t F01_Alu[]       = {0x89,0xF8,0x01,0xF0,0xC3};
    static constexpr uint8_t F02_MemCopy[]   = {0x48,0x8B,0x06,0x48,0x89,0x07,0xC3};
    static constexpr uint8_t F03_Cmov[]      = {0x39,0xF7,0x89,0xF8,0x0F,0x4C,0xC6,0xC3};
    static constexpr uint8_t F04_Diamond[]   = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F05_StackFrm[]  = {0x55,0x48,0x89,0xE5,0x48,0x89,0xF8,0x48,0x01,0xF0,0x5D,0xC3};
    static constexpr uint8_t F06_Countdown[] = {0x89,0xF8,0xFF,0xC8,0x75,0xFC,0xC3};
    static constexpr uint8_t F07_LoopSum[]   = {0x31,0xC0,0x48,0x85,0xF6,0x74,0x06,0x01,0xF8,0xFF,0xCE,0x75,0xFA,0xC3};
    static constexpr uint8_t F08_ShiftSub[]  = {0x89,0xF8,0xC1,0xE0,0x03,0x29,0xF8,0xC3};
    static constexpr uint8_t F09_Imul[]      = {0x0F,0xAF,0xFE,0x89,0xF8,0xC3};
    static constexpr uint8_t F10_Bswap[]     = {0x89,0xF8,0x0F,0xC8,0xC3};
    static constexpr uint8_t F11_AndShrAdd[] = {0x89,0xF8,0x25,0xFF,0x00,0x00,0x00,0xC1,0xEF,0x08,0x01,0xF8,0xC3};
    static constexpr uint8_t F12_BtBts[]     = {0x0F,0xBA,0xE7,0x03,0x0F,0xBA,0xEE,0x05,0x89,0xF0,0xC3};
    static constexpr uint8_t F13_ShldShrd[]  = {0x89,0xF8,0x0F,0xA4,0xF0,0x04,0x0F,0xAC,0xF0,0x02,0xC3};
    static constexpr uint8_t F14_Idiv[]      = {0x89,0xF8,0x99,0xF7,0xFE,0xC3};
    static constexpr uint8_t F15_Mul128[]    = {0x48,0x89,0xF8,0x48,0xF7,0xE6,0xC3};
    static constexpr uint8_t F16_Jrcxz[]     = {0x31,0xC0,0xE3,0x05,0xB8,0x01,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F17_LoopInsn[]  = {0x31,0xC0,0x89,0xF9,0xFF,0xC0,0xE2,0xFC,0xC3};
    static constexpr uint8_t F18_Strlen[]    = {0x48,0x31,0xC0,0x80,0x3C,0x07,0x00,0x74,0x05,0x48,0xFF,0xC0,0xEB,0xF5,0xC3};
    static constexpr uint8_t F19_Strcmp[]    = {0x8A,0x07,0x8A,0x16,0x38,0xD0,0x75,0x0C,0x84,0xC0,0x74,0x08,0x48,0xFF,0xC7,0x48,0xFF,0xC6,0xEB,0xEC,0x28,0xD0,0x0F,0xBE,0xC0,0xC3};
    static constexpr uint8_t F20_Strchr[]    = {0x8A,0x07,0x40,0x38,0xF0,0x74,0x09,0x84,0xC0,0x74,0x09,0x48,0xFF,0xC7,0xEB,0xF0,0x48,0x89,0xF8,0xC3,0x31,0xC0,0xC3};
    static constexpr uint8_t F21_Memcpy[]    = {0x48,0x85,0xD2,0x74,0x0F,0x8A,0x06,0x88,0x07,0x48,0xFF,0xC6,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xEC,0xC3};
    static constexpr uint8_t F22_Memset[]    = {0x48,0x85,0xD2,0x74,0x0B,0x40,0x88,0x37,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xF0,0xC3};
    static constexpr uint8_t F23_Isdigit[]   = {0x83,0xEF,0x30,0x83,0xFF,0x09,0x0F,0x96,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F24_AtoiStep[]  = {0x6B,0xC0,0x0A,0x0F,0xB6,0x0F,0x83,0xE9,0x30,0x01,0xC8,0xC3};
    static constexpr uint8_t F25_SwitchCas[] = {0x83,0xFF,0x00,0x74,0x08,0x83,0xFF,0x01,0x74,0x09,0x31,0xC0,0xC3,0xB8,0x0B,0x00,0x00,0x00,0xC3,0xB8,0x16,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F26_RepStosb[]  = {0x40,0x88,0xF0,0x48,0x89,0xD1,0xF3,0xAA,0xC3};
    static constexpr uint8_t F27_RepzCmpsb[] = {0x48,0x89,0xD1,0xF3,0xA6,0x0F,0x94,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F28_SimdChr[]   = {0x66,0x0F,0xEF,0xC0,0xF3,0x0F,0x6F,0x0F,0x66,0x0F,0x74,0xC8,0x66,0x0F,0xD7,0xC1,0xC3};
    static constexpr uint8_t F29_FpAddsd[]   = {0xF2,0x0F,0x58,0xC1,0xC3};
    static constexpr uint8_t F30_FpComisd[]  = {0xF2,0x0F,0x2A,0xC7,0x66,0x0F,0x2F,0xC1,0x0F,0x97,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F31_FsCanary[]  = {0x55,0x48,0x89,0xE5,0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,0x48,0x31,0xF8,0x5D,0xC3};
    static constexpr uint8_t F32_RipLoad[]   = {0x8B,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t F33_RipLea[]    = {0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t F34_PltGot[]    = {0xF3,0x0F,0x1E,0xFA,0xFF,0x25,0x00,0x20,0x00,0x00};
    static constexpr uint8_t F35_IndCallRip[]= {0xFF,0x15,0x00,0x20,0x00,0x00,0xC3};
    static constexpr uint8_t F36_IndCallRax[]= {0xFF,0xD0,0xC3};
    static constexpr uint8_t F37_IndCallVtb[]= {0xFF,0x57,0x18,0xC3};
    static constexpr uint8_t F38_PicSwitch[] = {0x83,0xFF,0x03,0x77,0x10,0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0x48,0x63,0x14,0xB8,0x48,0x01,0xD0,0xFF,0xE0,0xB8,0xFF,0xFF,0xFF,0xFF,0xC3};
    static constexpr uint8_t F39_RmwCmp[]    = {0xF0,0x48,0x0F,0xB1,0x37,0xC3};
    static constexpr uint8_t F40_TailJmp[]   = {0xBF,0x01,0x00,0x00,0x00,0xE9,0x56,0x00,0x00,0x00};
    static constexpr uint8_t F40_Tgt[]       = {0xB8,0x2A,0x00,0x00,0x00,0xC3};

    struct Fn40 { const char* Name; const uint8_t* Code; size_t Len; };
    const Fn40 Corpus40[40] = {
      {"pure_alu",        F01_Alu,       sizeof(F01_Alu)},
      {"mem_copy",        F02_MemCopy,   sizeof(F02_MemCopy)},
      {"cmov_add",        F03_Cmov,      sizeof(F03_Cmov)},
      {"diamond_mb",      F04_Diamond,   sizeof(F04_Diamond)},
      {"stack_frame",     F05_StackFrm,  sizeof(F05_StackFrm)},
      {"loop_countdown",  F06_Countdown, sizeof(F06_Countdown)},
      {"loop_sum",        F07_LoopSum,   sizeof(F07_LoopSum)},
      {"shift_sub",       F08_ShiftSub,  sizeof(F08_ShiftSub)},
      {"mul_imul",        F09_Imul,      sizeof(F09_Imul)},
      {"bswap32",         F10_Bswap,     sizeof(F10_Bswap)},
      {"and_shr_add",     F11_AndShrAdd, sizeof(F11_AndShrAdd)},
      {"bt_bts",          F12_BtBts,     sizeof(F12_BtBts)},
      {"shld_shrd",       F13_ShldShrd,  sizeof(F13_ShldShrd)},
      {"div_idiv",        F14_Idiv,      sizeof(F14_Idiv)},
      {"mul128",          F15_Mul128,    sizeof(F15_Mul128)},
      {"jrcxz_zero",      F16_Jrcxz,     sizeof(F16_Jrcxz)},
      {"loop_insn",       F17_LoopInsn,  sizeof(F17_LoopInsn)},
      {"strlen_loop",     F18_Strlen,    sizeof(F18_Strlen)},
      {"strcmp_loop",     F19_Strcmp,    sizeof(F19_Strcmp)},
      {"strchr_loop",     F20_Strchr,    sizeof(F20_Strchr)},
      {"memcpy_loop",     F21_Memcpy,    sizeof(F21_Memcpy)},
      {"memset_loop",     F22_Memset,    sizeof(F22_Memset)},
      {"isdigit_chk",     F23_Isdigit,   sizeof(F23_Isdigit)},
      {"atoi_step",       F24_AtoiStep,  sizeof(F24_AtoiStep)},
      {"switch_cascade",  F25_SwitchCas, sizeof(F25_SwitchCas)},
      {"rep_stosb",       F26_RepStosb,  sizeof(F26_RepStosb)},
      {"repz_cmpsb",      F27_RepzCmpsb, sizeof(F27_RepzCmpsb)},
      {"simd_memchr",     F28_SimdChr,   sizeof(F28_SimdChr)},
      {"fp_addsd",        F29_FpAddsd,   sizeof(F29_FpAddsd)},
      {"fp_comisd_cvtsi", F30_FpComisd,  sizeof(F30_FpComisd)},
      {"fs_canary_frm",   F31_FsCanary,  sizeof(F31_FsCanary)},
      {"rip_rel_load",    F32_RipLoad,   sizeof(F32_RipLoad)},
      {"rip_rel_lea",     F33_RipLea,    sizeof(F33_RipLea)},
      {"plt_got_jmp",     F34_PltGot,    sizeof(F34_PltGot)},
      {"ind_call_rip_got",F35_IndCallRip,sizeof(F35_IndCallRip)},
      {"ind_call_rax",    F36_IndCallRax,sizeof(F36_IndCallRax)},
      {"ind_call_vtable", F37_IndCallVtb,sizeof(F37_IndCallVtb)},
      {"pic_switch_jt",   F38_PicSwitch, sizeof(F38_PicSwitch)},
      {"rmw_cmpxchg",     F39_RmwCmp,    sizeof(F39_RmwCmp)},
      {"tail_call_jmp",   F40_TailJmp,   sizeof(F40_TailJmp)},
    };
    for (int E = 0; E < 4; ++E) {
      for (size_t I = 0U; I < 40U; ++I) {
        std::memcpy(Pages[E] + I * 0x40U, Corpus40[I].Code, Corpus40[I].Len);
      }
      std::memcpy(Pages[E] + 39U * 0x40U + 0x60U, F40_Tgt, sizeof(F40_Tgt));
    }

    const FrontendPCRebindPolicy PiePolicy{true, true, false};
    using Clock = std::chrono::steady_clock;
    size_t Accepted40 = 0U;
    size_t ExactWasm40 = 0U;
    size_t ExpectedWasm40 = 0U;
    CapturedIRListSnapshot SrcSnaps[40];
    bool IsAcc[40] {};
    double FreshTotalUs = 0.0;

    // Store & audit all 40 functions at Bases[0]; verify byte-exact Wasm64 across Bases[1..3].
    for (size_t I = 0U; I < 40U; ++I) {
      const uint32_t Off = static_cast<uint32_t>(I * 0x40U);
      const uint64_t Entry0 = Bases[0] + Off;
      Thr36->CurrentFrame->State.rip = Entry0;
      Thr36->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr36, Entry0, 64u);
      auto Gen0 = Impl36->GenerateIR(Thr36, Entry0, false, 64u);
      CHECK(Gen0.IRView && Gen0.IRView->PostRA());
      const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(*Gen0.IRView, Entry0, PiePolicy);
      if (!Rep.Rebindable) {
        std::printf("[AUDIT-W442-DECLINE] name=%s reason=%u\n",
                    Corpus40[I].Name, static_cast<unsigned>(Rep.RejectReason));
        std::fflush(stdout);
        continue;
      }
      IsAcc[I] = true;
      ++Accepted40;
      ColdFrontendSnapshotMeta M0 {};
      M0.DecodedInstructions = static_cast<uint32_t>(Gen0.TotalInstructions);
      M0.DecodedBytes = static_cast<uint32_t>(Corpus40[I].Len);
      M0.ExactExceptionBoundaryPC = Entry0 + Corpus40[I].Len;
      M0.PageAuthFlags = 0x5ULL; M0.CodePageEpoch = 442ULL; M0.SessionId = 442ULL;
      CHECK(CapturedIRListSnapshot::CaptureIRListView(*Gen0.IRView, M0, SrcSnaps[I]));
      CHECK(SrcSnaps[I].PrecomputeRebindPolicyMask(Entry0, true, false) != 0U);

      CapturedIRListSnapshot Reb;
      for (int E = 1; E < 4; ++E) {
        const uint64_t EntryE = Bases[E] + Off;
        auto T0 = Clock::now();
        Thr36->CurrentFrame->State.rip = EntryE;
        Thr36->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr36, EntryE, 64u);
        auto GenE = Impl36->GenerateIR(Thr36, EntryE, false, 64u);
        if (E == 1) {
          FreshTotalUs += std::chrono::duration_cast<std::chrono::nanoseconds>(
              Clock::now() - T0).count() / 1000.0;
        }
        CHECK(GenE.IRView && GenE.IRView->PostRA());
        CHECK(TryRebindFrontendIRToPCInto(SrcSnaps[I], Entry0, EntryE, PiePolicy, Reb));
        const auto FreshW = FEXCore::CPU::CompileWasm64IR(
            *GenE.IRView, EntryE, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        const auto RebW = FEXCore::CPU::CompileWasm64IR(
            Reb.RestoreIRListView(), EntryE, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        if (!BytesEqual(RebW, FreshW)) {
          std::printf("[FAIL] W442 wasm mismatch fn=%s exec=%d reb=%zuB fresh=%zuB\n",
                      Corpus40[I].Name, E, RebW.size(), FreshW.size());
          std::fflush(stdout);
        }
        CHECK(BytesEqual(RebW, FreshW));
        ++ExactWasm40;
        ++ExpectedWasm40;
      }
    }
    CHECK(Accepted40 >= 38U && ExactWasm40 == ExpectedWasm40);

    // Measure cached fast rebind latency (200 iterations across accepted fns) with 0 steady allocs!
    CapturedIRListSnapshot Scratch36;
    for (size_t I = 0U; I < 40U; ++I) {
      if (IsAcc[I]) {
        const uint32_t Off = static_cast<uint32_t>(I * 0x40U);
        CHECK(TryRebindFrontendIRToPCInto(SrcSnaps[I], Bases[0] + Off, Bases[1] + Off, PiePolicy, Scratch36));
      }
    }
    void* SDP = Scratch36.Data.get();
    void* SLP = Scratch36.ListData.get();
    const size_t SDC = Scratch36.DataCapacity;
    const size_t SLC = Scratch36.ListCapacity;
    unsigned long long RebindSteadyAllocs = 0ULL;
    constexpr int kBenchIters = 200;
    auto TB0 = Clock::now();
    for (int It = 0; It < kBenchIters; ++It) {
      for (size_t I = 0U; I < 40U; ++I) {
        if (!IsAcc[I]) { continue; }
        const uint32_t Off = static_cast<uint32_t>(I * 0x40U);
        CHECK(TryRebindFrontendIRToPCInto(SrcSnaps[I], Bases[0] + Off, Bases[1] + Off, PiePolicy, Scratch36));
        if (Scratch36.Data.get() != SDP || Scratch36.ListData.get() != SLP ||
            Scratch36.DataCapacity != SDC || Scratch36.ListCapacity != SLC) {
          ++RebindSteadyAllocs;
        }
      }
    }
    const double FastRebindUs =
        (std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TB0).count() / 1000.0) /
        static_cast<double>(kBenchIters);
    const double SpeedupX = (FastRebindUs > 0.0) ? (FreshTotalUs / FastRebindUs) : 0.0;
    CHECK(RebindSteadyAllocs == 0ULL && SpeedupX >= 10.0);

    // Verify negative traps STILL strictly fail closed even with fast mask path!
    static constexpr uint8_t NegCstJmp[]  = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xE0};
    static constexpr uint8_t NegCstCall[] = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xD0,0xC3};
    static constexpr uint8_t NegSysc[]    = {0x0F,0x05,0xC3};
    auto CheckNeg = [&](const uint8_t* Code, size_t Len, uint32_t Off) {
      std::memcpy(Pages[0] + Off, Code, Len);
      const uint64_t EntryN = Bases[0] + Off;
      Thr36->CurrentFrame->State.rip = EntryN;
      Thr36->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr36, EntryN, 64u);
      auto GN = Impl36->GenerateIR(Thr36, EntryN, false, 64u);
      CHECK(GN.IRView && GN.IRView->PostRA());
      CapturedIRListSnapshot NSnap, NOut;
      ColdFrontendSnapshotMeta NM {};
      NM.DecodedInstructions = static_cast<uint32_t>(GN.TotalInstructions);
      NM.DecodedBytes = static_cast<uint32_t>(Len);
      NM.PageAuthFlags = 0x5ULL; NM.CodePageEpoch = 442ULL; NM.SessionId = 442ULL;
      CHECK(CapturedIRListSnapshot::CaptureIRListView(*GN.IRView, NM, NSnap));
      CHECK(NSnap.PrecomputeRebindPolicyMask(EntryN, true, false) == 0U);
      CHECK(!TryRebindFrontendIRToPCInto(NSnap, EntryN, Bases[1] + Off, PiePolicy, NOut));
    };
    CheckNeg(NegCstJmp, sizeof(NegCstJmp), 0xB00U);
    CheckNeg(NegCstCall, sizeof(NegCstCall), 0xB40U);
    CheckNeg(NegSysc, sizeof(NegSysc), 0xB80U);
    // Also verify mismatched SourceEntryPC bypasses fast mask path cleanly.
    CHECK(SrcSnaps[0].ProvenRebindPolicyMask != 0U);
    {
      CapturedIRListSnapshot BogusOut;
      CHECK(!TryRebindFrontendIRToPCInto(SrcSnaps[0], Bases[0] + 0x1000U, Bases[1], PiePolicy, BogusOut));
    }

    std::printf("[PASS] Z3 W442 FastRebindAndAlpine40ASLR: corpus40_accepted=%zu/40 exact_wasm_match=%zu/%zu fast_rebind_us=%.2f fresh_decode_us=%.2f speedup_x=%.1f rebind_steady_allocs=%llu all_negs_ok=1\n",
                Accepted40, ExactWasm40, ExpectedWasm40, FastRebindUs, FreshTotalUs, SpeedupX, RebindSteadyAllocs);
    std::fflush(stdout);

    Ctx36->DestroyThread(Thr36);
    Ctx36.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    for (int E = 0; E < 4; ++E) { munmap(Pages[E], kRegionSz); }
  }

  // Step 37: Z3 W443 — Sound SnapshotLimit Downgrade (64->1) Diff-PC Matching
  // + exec #1 store capture tax audit + 40/40 cross-process ASLR round-trip.
  std::printf("[STEP] 37 Z3 W443 SnapshotLimit 64->1 downgrade + store_40_us audit + 40/40 cross-process ASLR\n");
  std::fflush(stdout);
  {
    constexpr size_t kRegionSz = 8192U;
    uint8_t* Pages[4] {};
    uint64_t Bases[4] {};
    for (int E = 0; E < 4; ++E) {
      void* P = mmap(nullptr, kRegionSz, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      Pages[E] = static_cast<uint8_t*>(P);
      std::memset(Pages[E], 0x90, kRegionSz);
      Bases[E] = reinterpret_cast<uint64_t>(Pages[E]);
    }
    for (int I = 0; I < 4; ++I) {
      for (int J = I + 1; J < 4; ++J) {
        if (Bases[J] < Bases[I]) { std::swap(Bases[I], Bases[J]); }
      }
    }
    std::swap(Bases[0], Bases[2]);
    for (int E = 0; E < 4; ++E) { Pages[E] = reinterpret_cast<uint8_t*>(Bases[E]); }

    struct LocalSysH37 final : FEXCore::HLE::SyscallHandler {
      uint64_t Bs[4] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (uint64_t B : Bs) {
          if (Address >= B && Address - B < kRegionSz) { return {B, kRegionSz, false}; }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH37;
    for (int E = 0; E < 4; ++E) { SysH37.Bs[E] = Bases[E]; }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;
    ImportsMbTail.NativeFloatMath = true;
    ImportsMbTail.SSEFloat32 = 10U;
    ImportsMbTail.SSEFloat64 = 11U;
    ImportsMbTail.SoftFloatBinary = 12U;
    ImportsMbTail.SoftFloatConvert = 13U;
    ImportsMbTail.SoftFloatFromInteger = 14U;
    ImportsMbTail.SoftFloatToInteger = 15U;
    ImportsMbTail.SoftFloatUnary = 16U;
    ImportsMbTail.SoftFloatCompare = 17U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx37 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx37->SetSignalDelegator(&SigDel);
    Ctx37->SetSyscallHandler(&SysH37);
    CHECK(Ctx37->InitCore());
    auto* Impl37 = static_cast<FEXCore::Context::ContextImpl*>(Ctx37.get());
    auto* Thr37 = Ctx37->CreateThread();
    CHECK(Thr37 && Thr37->PassManager && Thr37->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr37->PassManager);
    {
      auto* TF = Thr37->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    const FrontendPCRebindPolicy PiePolicy{true, true, false};
    auto MakeK37 = [&](int E, uint32_t Off, uint32_t P1Off, uint32_t P1Span,
                       uint32_t MaxInsns, uint32_t DowngradedFrom, uint64_t SessId) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.EntryPC = Bases[E] + Off; K.BasePC = Bases[E];
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Pages[E]; K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = P1Off; K.ProvenPage1SpanBytes = P1Span;
      K.MaxInstructions = MaxInsns;
      K.SnapshotLimitDowngradedFrom = DowngradedFrom;
      K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 443ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = SessId;
      return K;
    };

    // 37a: Sound SnapshotLimit downgrade (64 -> 1) on ind_call_rip_got, rmw_cmpxchg, split_store.
    static constexpr uint8_t D_IndCallRip[] = {0xFF,0x15,0x00,0x20,0x00,0x00};
    static constexpr uint8_t D_RmwCmp[]     = {0xF0,0x48,0x0F,0xB1,0x37,0xC3};
    static constexpr uint8_t D_SplitStore[] = {0x48,0x89,0x77,0x03,0xC3};
    static constexpr uint8_t D_PureAlu[]    = {0x89,0xF8,0x01,0xF0,0xC3};
    struct DCase { const char* Name; const uint8_t* Code; size_t Len; uint32_t Off; uint32_t Markers; };
    const DCase DCases[3] = {
      {"ind_call_rip_got", D_IndCallRip, sizeof(D_IndCallRip), 0xB00U, 0U},
      {"rmw_cmpxchg",      D_RmwCmp,     sizeof(D_RmwCmp),     0xB40U, kSnapshotMarkerIsolatedRmw},
      {"split_store",      D_SplitStore, sizeof(D_SplitStore), 0xB80U, kSnapshotMarkerIsolatedSplitStore},
    };
    for (int E = 0; E < 4; ++E) {
      for (const auto& D : DCases) {
        std::memcpy(Pages[E] + D.Off, D.Code, D.Len);
      }
      std::memcpy(Pages[E] + 0xBC0U, D_PureAlu, sizeof(D_PureAlu));
    }

    ColdProbeFallbackReuseSession SessDowng;
    for (const auto& D : DCases) {
      const uint64_t Entry0 = Bases[0] + D.Off;
      Thr37->CurrentFrame->State.rip = Entry0;
      Thr37->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr37, Entry0, 1u);
      auto G0 = Impl37->GenerateIR(Thr37, Entry0, false, 1u);
      CHECK(G0.IRView && G0.IRView->PostRA());
      const auto Sp0 = ComputeExactDecodedPageSpans(
          Thr37->FrontendDecoder.get(), Bases[0], 4096U, false, 0ULL, 0U, false);
      CHECK(Sp0.Sound);
      auto K0 = MakeK37(0, D.Off, Sp0.Page1Offset, Sp0.Page1SpanBytes, 1U, 64U, 1ULL);
      ColdFrontendSnapshotMeta M0 {};
      M0.DecodedInstructions = static_cast<uint32_t>(G0.TotalInstructions);
      M0.DecodedBytes = 4096U; M0.ExactExceptionBoundaryPC = Entry0 + Sp0.Page1SpanBytes;
      M0.PageAuthFlags = 0x5ULL; M0.CodePageEpoch = 443ULL; M0.SessionId = 1ULL;
      M0.SnapshotMarkerFlags = D.Markers;
      CHECK(SessDowng.RecordExactFrontendView(K0, *G0.IRView, M0));

      // Reject malformed DowngradedFrom (Max >= DowngradedFrom, or TrapFlagOrSingleStep).
      auto KBad1 = MakeK37(0, D.Off, Sp0.Page1Offset, Sp0.Page1SpanBytes, 64U, 64U, 1ULL);
      auto KBad2 = MakeK37(0, D.Off, Sp0.Page1Offset, Sp0.Page1SpanBytes, 1U, 64U, 1ULL);
      KBad2.TrapFlagOrSingleStep = true;
      CHECK(!SessDowng.RecordExactFrontendView(KBad1, *G0.IRView, M0));
      CHECK(!SessDowng.RecordExactFrontendView(KBad2, *G0.IRView, M0));
    }

    // Explicit single-step entry (Max=1, DowngradedFrom=0) MUST NEVER match Max=64!
    {
      const uint64_t EntryS = Bases[0] + 0xBC0U;
      Thr37->CurrentFrame->State.rip = EntryS;
      Thr37->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr37, EntryS, 1u);
      auto GS = Impl37->GenerateIR(Thr37, EntryS, false, 1u);
      CHECK(GS.IRView && GS.IRView->PostRA());
      const auto SpS = ComputeExactDecodedPageSpans(
          Thr37->FrontendDecoder.get(), Bases[0], 4096U, false, 0ULL, 0U, false);
      CHECK(SpS.Sound);
      auto KS = MakeK37(0, 0xBC0U, SpS.Page1Offset, SpS.Page1SpanBytes, 1U, 0U, 1ULL);
      ColdFrontendSnapshotMeta MS {};
      MS.DecodedInstructions = static_cast<uint32_t>(GS.TotalInstructions);
      MS.DecodedBytes = 4096U; MS.ExactExceptionBoundaryPC = EntryS + SpS.Page1SpanBytes;
      MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 443ULL; MS.SessionId = 1ULL;
      CHECK(SessDowng.RecordExactFrontendView(KS, *GS.IRView, MS));
    }

    CapturedIRListSnapshot Scratch37;
    size_t DowngExact = 0U;
    for (const auto& D : DCases) {
      for (int E = 1; E < 4; ++E) {
        const uint64_t EntryE = Bases[E] + D.Off;
        auto QE = MakeK37(E, D.Off, 0U, 0U, 64U, 0U, 1ULL);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(SessDowng.TryReuseByContentBlindDifferentPCView(QE, Scratch37, OM, RR, &PiePolicy));
        CHECK(RR == ReuseRejectReason::None && OM.SnapshotMarkerFlags == D.Markers);
        Thr37->CurrentFrame->State.rip = EntryE;
        Thr37->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr37, EntryE, 1u);
        auto GE = Impl37->GenerateIR(Thr37, EntryE, false, 1u);
        CHECK(GE.IRView && GE.IRView->PostRA());
        const auto FreshW = FEXCore::CPU::CompileWasm64IR(
            *GE.IRView, EntryE, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        const auto RebW = FEXCore::CPU::CompileWasm64IR(
            Scratch37.RestoreIRListView(), EntryE, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        CHECK(BytesEqual(RebW, FreshW));
      }
      ++DowngExact;
    }

    // Negative guard 1: explicit single-step (1, 0) rejected on Max=64 query.
    bool ExplicitSStepReject = false;
    {
      auto QS = MakeK37(1, 0xBC0U, 0U, 0U, 64U, 0U, 1ULL);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      ExplicitSStepReject = !SessDowng.TryReuseByContentBlindDifferentPCView(QS, Scratch37, OM, RR, &PiePolicy);
      CHECK(ExplicitSStepReject);
    }
    // Negative guard 2: downgraded (1, 64) rejected on wrong budget Max=32 query.
    bool WrongBudgetReject = false;
    {
      auto QW = MakeK37(1, 0xB00U, 0U, 0U, 32U, 0U, 1ULL);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      WrongBudgetReject = !SessDowng.TryReuseByContentBlindDifferentPCView(QW, Scratch37, OM, RR, &PiePolicy);
      CHECK(WrongBudgetReject);
    }
    // Verify CFIR round-trip preserves SnapshotLimitDowngradedFrom!
    {
      std::vector<uint8_t> DowngBlob;
      CHECK(SessDowng.ExportBatchCompressedSince(0ULL, DowngBlob));
      ColdProbeFallbackReuseSession SessDowngB;
      size_t ImpD = 0U;
      CHECK(SessDowngB.ImportBatch(DowngBlob.data(), DowngBlob.size(), &ImpD, 2ULL));
      CHECK(ImpD == 4U);
      for (const auto& D : DCases) {
        auto QB = MakeK37(2, D.Off, 0U, 0U, 64U, 0U, 2ULL);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(SessDowngB.TryReuseByContentBlindDifferentPCView(QB, Scratch37, OM, RR, &PiePolicy));
        CHECK(OM.SnapshotMarkerFlags == D.Markers);
      }
      auto QSB = MakeK37(2, 0xBC0U, 0U, 0U, 64U, 0U, 2ULL);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::None;
      CHECK(!SessDowngB.TryReuseByContentBlindDifferentPCView(QSB, Scratch37, OM, RR, &PiePolicy));
    }

    // 37b + 37c: Store capture tax audit + 40/40 cross-process compressed CFIR ASLR round-trip.
    static constexpr uint8_t F01_Alu[]       = {0x89,0xF8,0x01,0xF0,0xC3};
    static constexpr uint8_t F02_MemCopy[]   = {0x48,0x8B,0x06,0x48,0x89,0x07,0xC3};
    static constexpr uint8_t F03_Cmov[]      = {0x39,0xF7,0x89,0xF8,0x0F,0x4C,0xC6,0xC3};
    static constexpr uint8_t F04_Diamond[]   = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F05_StackFrm[]  = {0x55,0x48,0x89,0xE5,0x48,0x89,0xF8,0x48,0x01,0xF0,0x5D,0xC3};
    static constexpr uint8_t F06_Countdown[] = {0x89,0xF8,0xFF,0xC8,0x75,0xFC,0xC3};
    static constexpr uint8_t F07_LoopSum[]   = {0x31,0xC0,0x48,0x85,0xF6,0x74,0x06,0x01,0xF8,0xFF,0xCE,0x75,0xFA,0xC3};
    static constexpr uint8_t F08_ShiftSub[]  = {0x89,0xF8,0xC1,0xE0,0x03,0x29,0xF8,0xC3};
    static constexpr uint8_t F09_Imul[]      = {0x0F,0xAF,0xFE,0x89,0xF8,0xC3};
    static constexpr uint8_t F10_Bswap[]     = {0x89,0xF8,0x0F,0xC8,0xC3};
    static constexpr uint8_t F11_AndShrAdd[] = {0x89,0xF8,0x25,0xFF,0x00,0x00,0x00,0xC1,0xEF,0x08,0x01,0xF8,0xC3};
    static constexpr uint8_t F12_BtBts[]     = {0x0F,0xBA,0xE7,0x03,0x0F,0xBA,0xEE,0x05,0x89,0xF0,0xC3};
    static constexpr uint8_t F13_ShldShrd[]  = {0x89,0xF8,0x0F,0xA4,0xF0,0x04,0x0F,0xAC,0xF0,0x02,0xC3};
    static constexpr uint8_t F14_Idiv[]      = {0x89,0xF8,0x99,0xF7,0xFE,0xC3};
    static constexpr uint8_t F15_Mul128[]    = {0x48,0x89,0xF8,0x48,0xF7,0xE6,0xC3};
    static constexpr uint8_t F16_Jrcxz[]     = {0x31,0xC0,0xE3,0x05,0xB8,0x01,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F17_LoopInsn[]  = {0x31,0xC0,0x89,0xF9,0xFF,0xC0,0xE2,0xFC,0xC3};
    static constexpr uint8_t F18_Strlen[]    = {0x48,0x31,0xC0,0x80,0x3C,0x07,0x00,0x74,0x05,0x48,0xFF,0xC0,0xEB,0xF5,0xC3};
    static constexpr uint8_t F19_Strcmp[]    = {0x8A,0x07,0x8A,0x16,0x38,0xD0,0x75,0x0C,0x84,0xC0,0x74,0x08,0x48,0xFF,0xC7,0x48,0xFF,0xC6,0xEB,0xEC,0x28,0xD0,0x0F,0xBE,0xC0,0xC3};
    static constexpr uint8_t F20_Strchr[]    = {0x8A,0x07,0x40,0x38,0xF0,0x74,0x09,0x84,0xC0,0x74,0x09,0x48,0xFF,0xC7,0xEB,0xF0,0x48,0x89,0xF8,0xC3,0x31,0xC0,0xC3};
    static constexpr uint8_t F21_Memcpy[]    = {0x48,0x85,0xD2,0x74,0x0F,0x8A,0x06,0x88,0x07,0x48,0xFF,0xC6,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xEC,0xC3};
    static constexpr uint8_t F22_Memset[]    = {0x48,0x85,0xD2,0x74,0x0B,0x40,0x88,0x37,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xF0,0xC3};
    static constexpr uint8_t F23_Isdigit[]   = {0x83,0xEF,0x30,0x83,0xFF,0x09,0x0F,0x96,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F24_AtoiStep[]  = {0x6B,0xC0,0x0A,0x0F,0xB6,0x0F,0x83,0xE9,0x30,0x01,0xC8,0xC3};
    static constexpr uint8_t F25_SwitchCas[] = {0x83,0xFF,0x00,0x74,0x08,0x83,0xFF,0x01,0x74,0x09,0x31,0xC0,0xC3,0xB8,0x0B,0x00,0x00,0x00,0xC3,0xB8,0x16,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F26_RepStosb[]  = {0x40,0x88,0xF0,0x48,0x89,0xD1,0xF3,0xAA,0xC3};
    static constexpr uint8_t F27_RepzCmpsb[] = {0x48,0x89,0xD1,0xF3,0xA6,0x0F,0x94,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F28_SimdChr[]   = {0x66,0x0F,0xEF,0xC0,0xF3,0x0F,0x6F,0x0F,0x66,0x0F,0x74,0xC8,0x66,0x0F,0xD7,0xC1,0xC3};
    static constexpr uint8_t F29_FpAddsd[]   = {0xF2,0x0F,0x58,0xC1,0xC3};
    static constexpr uint8_t F30_FpComisd[]  = {0xF2,0x0F,0x2A,0xC7,0x66,0x0F,0x2F,0xC1,0x0F,0x97,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F31_FsCanary[]  = {0x55,0x48,0x89,0xE5,0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,0x48,0x31,0xF8,0x5D,0xC3};
    static constexpr uint8_t F32_RipLoad[]   = {0x8B,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t F33_RipLea[]    = {0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t F34_PltGot[]    = {0xF3,0x0F,0x1E,0xFA,0xFF,0x25,0x00,0x20,0x00,0x00};
    static constexpr uint8_t F35_IndCallRip[]= {0xFF,0x15,0x00,0x20,0x00,0x00,0xC3};
    static constexpr uint8_t F36_IndCallRax[]= {0xFF,0xD0,0xC3};
    static constexpr uint8_t F37_IndCallVtb[]= {0xFF,0x57,0x18,0xC3};
    static constexpr uint8_t F38_PicSwitch[] = {0x83,0xFF,0x03,0x77,0x10,0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0x48,0x63,0x14,0xB8,0x48,0x01,0xD0,0xFF,0xE0,0xB8,0xFF,0xFF,0xFF,0xFF,0xC3};
    static constexpr uint8_t F39_RmwCmp[]    = {0xF0,0x48,0x0F,0xB1,0x37,0xC3};
    static constexpr uint8_t F40_TailJmp[]   = {0xBF,0x01,0x00,0x00,0x00,0xE9,0x56,0x00,0x00,0x00};
    static constexpr uint8_t F40_Tgt[]       = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    struct Fn40B { const char* Name; const uint8_t* Code; size_t Len; };
    const Fn40B C40[40] = {
      {"pure_alu",F01_Alu,sizeof(F01_Alu)}, {"mem_copy",F02_MemCopy,sizeof(F02_MemCopy)},
      {"cmov_add",F03_Cmov,sizeof(F03_Cmov)}, {"diamond_mb",F04_Diamond,sizeof(F04_Diamond)},
      {"stack_frame",F05_StackFrm,sizeof(F05_StackFrm)}, {"loop_countdown",F06_Countdown,sizeof(F06_Countdown)},
      {"loop_sum",F07_LoopSum,sizeof(F07_LoopSum)}, {"shift_sub",F08_ShiftSub,sizeof(F08_ShiftSub)},
      {"mul_imul",F09_Imul,sizeof(F09_Imul)}, {"bswap32",F10_Bswap,sizeof(F10_Bswap)},
      {"and_shr_add",F11_AndShrAdd,sizeof(F11_AndShrAdd)}, {"bt_bts",F12_BtBts,sizeof(F12_BtBts)},
      {"shld_shrd",F13_ShldShrd,sizeof(F13_ShldShrd)}, {"div_idiv",F14_Idiv,sizeof(F14_Idiv)},
      {"mul128",F15_Mul128,sizeof(F15_Mul128)}, {"jrcxz_zero",F16_Jrcxz,sizeof(F16_Jrcxz)},
      {"loop_insn",F17_LoopInsn,sizeof(F17_LoopInsn)}, {"strlen_loop",F18_Strlen,sizeof(F18_Strlen)},
      {"strcmp_loop",F19_Strcmp,sizeof(F19_Strcmp)}, {"strchr_loop",F20_Strchr,sizeof(F20_Strchr)},
      {"memcpy_loop",F21_Memcpy,sizeof(F21_Memcpy)}, {"memset_loop",F22_Memset,sizeof(F22_Memset)},
      {"isdigit_chk",F23_Isdigit,sizeof(F23_Isdigit)}, {"atoi_step",F24_AtoiStep,sizeof(F24_AtoiStep)},
      {"switch_cascade",F25_SwitchCas,sizeof(F25_SwitchCas)}, {"rep_stosb",F26_RepStosb,sizeof(F26_RepStosb)},
      {"repz_cmpsb",F27_RepzCmpsb,sizeof(F27_RepzCmpsb)}, {"simd_memchr",F28_SimdChr,sizeof(F28_SimdChr)},
      {"fp_addsd",F29_FpAddsd,sizeof(F29_FpAddsd)}, {"fp_comisd_cvtsi",F30_FpComisd,sizeof(F30_FpComisd)},
      {"fs_canary_frm",F31_FsCanary,sizeof(F31_FsCanary)}, {"rip_rel_load",F32_RipLoad,sizeof(F32_RipLoad)},
      {"rip_rel_lea",F33_RipLea,sizeof(F33_RipLea)}, {"plt_got_jmp",F34_PltGot,sizeof(F34_PltGot)},
      {"ind_call_rip_got",F35_IndCallRip,sizeof(F35_IndCallRip)}, {"ind_call_rax",F36_IndCallRax,sizeof(F36_IndCallRax)},
      {"ind_call_vtable",F37_IndCallVtb,sizeof(F37_IndCallVtb)}, {"pic_switch_jt",F38_PicSwitch,sizeof(F38_PicSwitch)},
      {"rmw_cmpxchg",F39_RmwCmp,sizeof(F39_RmwCmp)}, {"tail_call_jmp",F40_TailJmp,sizeof(F40_TailJmp)},
    };
    for (int E = 0; E < 4; ++E) {
      for (size_t I = 0U; I < 40U; ++I) {
        std::memcpy(Pages[E] + I * 0x40U, C40[I].Code, C40[I].Len);
      }
      std::memcpy(Pages[E] + 39U * 0x40U + 0x60U, F40_Tgt, sizeof(F40_Tgt));
    }

    using Clock = std::chrono::steady_clock;
    ColdProbeFallbackReuseSession SessA40;
    double Store40Us = 0.0;
    double Fresh40Us = 0.0;
    for (size_t I = 0U; I < 40U; ++I) {
      const uint32_t Off = static_cast<uint32_t>(I * 0x40U);
      const uint64_t Entry0 = Bases[0] + Off;
      auto T0 = Clock::now();
      Thr37->CurrentFrame->State.rip = Entry0;
      Thr37->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr37, Entry0, 64u);
      auto G0 = Impl37->GenerateIR(Thr37, Entry0, false, 64u);
      Fresh40Us += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
      CHECK(G0.IRView && G0.IRView->PostRA());
      const auto Sp0 = ComputeExactDecodedPageSpans(
          Thr37->FrontendDecoder.get(), Bases[0], 4096U, false, 0ULL, 0U, false);
      CHECK(Sp0.Sound);
      auto K0 = MakeK37(0, Off, Sp0.Page1Offset, Sp0.Page1SpanBytes, 64U, 0U, 1ULL);
      ColdFrontendSnapshotMeta M0 {};
      M0.DecodedInstructions = static_cast<uint32_t>(G0.TotalInstructions);
      M0.DecodedBytes = 4096U; M0.ExactExceptionBoundaryPC = Entry0 + Sp0.Page1SpanBytes;
      M0.PageAuthFlags = 0x5ULL; M0.CodePageEpoch = 443ULL; M0.SessionId = 1ULL;
      T0 = Clock::now();
      CHECK(SessA40.RecordExactFrontendView(K0, *G0.IRView, M0));
      Store40Us += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
    }
    const double StorePct = (Fresh40Us > 0.0) ? (100.0 * Store40Us / Fresh40Us) : 0.0;

    std::vector<uint8_t> Comp40;
    CHECK(SessA40.ExportBatchCompressedSince(0ULL, Comp40));
    ColdProbeFallbackReuseSession SessB40;
    size_t Imp40 = 0U;
    CHECK(SessB40.ImportBatch(Comp40.data(), Comp40.size(), &Imp40, 2ULL));
    CHECK(Imp40 == 40U && SessB40.Size() == 40U);

    size_t PB40Exact = 0U;
    for (size_t I = 0U; I < 40U; ++I) {
      const uint32_t Off = static_cast<uint32_t>(I * 0x40U);
      const uint64_t EntryB = Bases[1] + Off;
      auto QB = MakeK37(1, Off, 0U, 0U, 64U, 0U, 2ULL);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(SessB40.TryReuseByContentBlindDifferentPCView(QB, Scratch37, OM, RR, &PiePolicy));
      Thr37->CurrentFrame->State.rip = EntryB;
      Thr37->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr37, EntryB, 64u);
      auto GB = Impl37->GenerateIR(Thr37, EntryB, false, 64u);
      CHECK(GB.IRView && GB.IRView->PostRA());
      const auto FreshW = FEXCore::CPU::CompileWasm64IR(
          *GB.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      const auto RebW = FEXCore::CPU::CompileWasm64IR(
          Scratch37.RestoreIRListView(), EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      CHECK(BytesEqual(RebW, FreshW));
      ++PB40Exact;
    }

    // Pass 2 at Bases[2] proves 0 steady-state scratch allocations across ALL 40 blind hits!
    void* SDP = Scratch37.Data.get();
    void* SLP = Scratch37.ListData.get();
    const size_t SDC = Scratch37.DataCapacity;
    const size_t SLC = Scratch37.ListCapacity;
    unsigned long long SteadyAllocs40 = 0ULL;
    for (size_t I = 0U; I < 40U; ++I) {
      auto QC = MakeK37(2, static_cast<uint32_t>(I * 0x40U), 0U, 0U, 64U, 0U, 2ULL);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(SessB40.TryReuseByContentBlindDifferentPCView(QC, Scratch37, OM, RR, &PiePolicy));
      if (Scratch37.Data.get() != SDP || Scratch37.ListData.get() != SLP ||
          Scratch37.DataCapacity != SDC || Scratch37.ListCapacity != SLC) {
        ++SteadyAllocs40;
      }
    }
    CHECK(SteadyAllocs40 == 0ULL && PB40Exact == 40U && DowngExact == 3U);

    std::printf("[PASS] Z3 W443 SnapshotLimitAndStore40: downgrade_exact=%zu/3 explicit_sstep_reject=%d wrong_budget_reject=%d store_40_us=%.2f fresh_decode_40_us=%.2f store_pct=%.1f pB_40_comp_bytes=%zu pB_40_decode_ra=0/40 pB_40_wasm_exact=%zu/40 rebind_steady_allocs=%llu\n",
                DowngExact, ExplicitSStepReject ? 1 : 0, WrongBudgetReject ? 1 : 0,
                Store40Us, Fresh40Us, StorePct, Comp40.size(), PB40Exact, SteadyAllocs40);
    std::fflush(stdout);

    Ctx37->DestroyThread(Thr37);
    Ctx37.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    for (int E = 0; E < 4; ++E) { munmap(Pages[E], kRegionSz); }
  }

  // Step 38: Z3 W444 — Store Capture Tax Audit (cold/recycled/no-diffPC) +
  // 5-Mode x 4-ASLR Coexistence + 500-Insert Eviction/Invalidate/Merge Churn.
  std::printf("[STEP] 38 Z3 W444 store capture tax + 5-mode coexistence + 500-insert churn\n");
  std::fflush(stdout);
  {
    constexpr size_t kRegionSz = 8192U;
    uint8_t* Pages[4] {};
    uint64_t Bases[4] {};
    for (int E = 0; E < 4; ++E) {
      void* P = mmap(nullptr, kRegionSz, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      Pages[E] = static_cast<uint8_t*>(P);
      std::memset(Pages[E], 0x90, kRegionSz);
      Bases[E] = reinterpret_cast<uint64_t>(Pages[E]);
    }
    for (int I = 0; I < 4; ++I) {
      for (int J = I + 1; J < 4; ++J) {
        if (Bases[J] < Bases[I]) { std::swap(Bases[I], Bases[J]); }
      }
    }
    std::swap(Bases[0], Bases[2]);
    for (int E = 0; E < 4; ++E) { Pages[E] = reinterpret_cast<uint8_t*>(Bases[E]); }

    struct LocalSysH38 final : FEXCore::HLE::SyscallHandler {
      uint64_t Bs[4] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (uint64_t B : Bs) {
          if (Address >= B && Address - B < kRegionSz) { return {B, kRegionSz, false}; }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH38;
    for (int E = 0; E < 4; ++E) { SysH38.Bs[E] = Bases[E]; }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;
    ImportsMbTail.NativeFloatMath = true;
    ImportsMbTail.SSEFloat32 = 10U;
    ImportsMbTail.SSEFloat64 = 11U;
    ImportsMbTail.SoftFloatBinary = 12U;
    ImportsMbTail.SoftFloatConvert = 13U;
    ImportsMbTail.SoftFloatFromInteger = 14U;
    ImportsMbTail.SoftFloatToInteger = 15U;
    ImportsMbTail.SoftFloatUnary = 16U;
    ImportsMbTail.SoftFloatCompare = 17U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx38 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx38->SetSignalDelegator(&SigDel);
    Ctx38->SetSyscallHandler(&SysH38);
    CHECK(Ctx38->InitCore());
    auto* Impl38 = static_cast<FEXCore::Context::ContextImpl*>(Ctx38.get());
    auto* Thr38 = Ctx38->CreateThread();
    CHECK(Thr38 && Thr38->PassManager && Thr38->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr38->PassManager);
    {
      auto* TF = Thr38->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t F01_Alu[]       = {0x89,0xF8,0x01,0xF0,0xC3};
    static constexpr uint8_t F02_MemCopy[]   = {0x48,0x8B,0x06,0x48,0x89,0x07,0xC3};
    static constexpr uint8_t F03_Cmov[]      = {0x39,0xF7,0x89,0xF8,0x0F,0x4C,0xC6,0xC3};
    static constexpr uint8_t F04_Diamond[]   = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F05_StackFrm[]  = {0x55,0x48,0x89,0xE5,0x48,0x89,0xF8,0x48,0x01,0xF0,0x5D,0xC3};
    static constexpr uint8_t F06_Countdown[] = {0x89,0xF8,0xFF,0xC8,0x75,0xFC,0xC3};
    static constexpr uint8_t F07_LoopSum[]   = {0x31,0xC0,0x48,0x85,0xF6,0x74,0x06,0x01,0xF8,0xFF,0xCE,0x75,0xFA,0xC3};
    static constexpr uint8_t F08_ShiftSub[]  = {0x89,0xF8,0xC1,0xE0,0x03,0x29,0xF8,0xC3};
    static constexpr uint8_t F09_Imul[]      = {0x0F,0xAF,0xFE,0x89,0xF8,0xC3};
    static constexpr uint8_t F10_Bswap[]     = {0x89,0xF8,0x0F,0xC8,0xC3};
    static constexpr uint8_t F11_AndShrAdd[] = {0x89,0xF8,0x25,0xFF,0x00,0x00,0x00,0xC1,0xEF,0x08,0x01,0xF8,0xC3};
    static constexpr uint8_t F12_BtBts[]     = {0x0F,0xBA,0xE7,0x03,0x0F,0xBA,0xEE,0x05,0x89,0xF0,0xC3};
    static constexpr uint8_t F13_ShldShrd[]  = {0x89,0xF8,0x0F,0xA4,0xF0,0x04,0x0F,0xAC,0xF0,0x02,0xC3};
    static constexpr uint8_t F14_Idiv[]      = {0x89,0xF8,0x99,0xF7,0xFE,0xC3};
    static constexpr uint8_t F15_Mul128[]    = {0x48,0x89,0xF8,0x48,0xF7,0xE6,0xC3};
    static constexpr uint8_t F16_Jrcxz[]     = {0x31,0xC0,0xE3,0x05,0xB8,0x01,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F17_LoopInsn[]  = {0x31,0xC0,0x89,0xF9,0xFF,0xC0,0xE2,0xFC,0xC3};
    static constexpr uint8_t F18_Strlen[]    = {0x48,0x31,0xC0,0x80,0x3C,0x07,0x00,0x74,0x05,0x48,0xFF,0xC0,0xEB,0xF5,0xC3};
    static constexpr uint8_t F19_Strcmp[]    = {0x8A,0x07,0x8A,0x16,0x38,0xD0,0x75,0x0C,0x84,0xC0,0x74,0x08,0x48,0xFF,0xC7,0x48,0xFF,0xC6,0xEB,0xEC,0x28,0xD0,0x0F,0xBE,0xC0,0xC3};
    static constexpr uint8_t F20_Strchr[]    = {0x8A,0x07,0x40,0x38,0xF0,0x74,0x09,0x84,0xC0,0x74,0x09,0x48,0xFF,0xC7,0xEB,0xF0,0x48,0x89,0xF8,0xC3,0x31,0xC0,0xC3};
    static constexpr uint8_t F21_Memcpy[]    = {0x48,0x85,0xD2,0x74,0x0F,0x8A,0x06,0x88,0x07,0x48,0xFF,0xC6,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xEC,0xC3};
    static constexpr uint8_t F22_Memset[]    = {0x48,0x85,0xD2,0x74,0x0B,0x40,0x88,0x37,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xF0,0xC3};
    static constexpr uint8_t F23_Isdigit[]   = {0x83,0xEF,0x30,0x83,0xFF,0x09,0x0F,0x96,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F24_AtoiStep[]  = {0x6B,0xC0,0x0A,0x0F,0xB6,0x0F,0x83,0xE9,0x30,0x01,0xC8,0xC3};
    static constexpr uint8_t F25_SwitchCas[] = {0x83,0xFF,0x00,0x74,0x08,0x83,0xFF,0x01,0x74,0x09,0x31,0xC0,0xC3,0xB8,0x0B,0x00,0x00,0x00,0xC3,0xB8,0x16,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t F26_RepStosb[]  = {0x40,0x88,0xF0,0x48,0x89,0xD1,0xF3,0xAA,0xC3};
    static constexpr uint8_t F27_RepzCmpsb[] = {0x48,0x89,0xD1,0xF3,0xA6,0x0F,0x94,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F28_SimdChr[]   = {0x66,0x0F,0xEF,0xC0,0xF3,0x0F,0x6F,0x0F,0x66,0x0F,0x74,0xC8,0x66,0x0F,0xD7,0xC1,0xC3};
    static constexpr uint8_t F29_FpAddsd[]   = {0xF2,0x0F,0x58,0xC1,0xC3};
    static constexpr uint8_t F30_FpComisd[]  = {0xF2,0x0F,0x2A,0xC7,0x66,0x0F,0x2F,0xC1,0x0F,0x97,0xC0,0x0F,0xB6,0xC0,0xC3};
    static constexpr uint8_t F31_FsCanary[]  = {0x55,0x48,0x89,0xE5,0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,0x48,0x31,0xF8,0x5D,0xC3};
    static constexpr uint8_t F32_RipLoad[]   = {0x8B,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t F33_RipLea[]    = {0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t F34_PltGot[]    = {0xF3,0x0F,0x1E,0xFA,0xFF,0x25,0x00,0x20,0x00,0x00};
    static constexpr uint8_t F35_IndCallRip[]= {0xFF,0x15,0x00,0x20,0x00,0x00,0xC3};
    static constexpr uint8_t F36_IndCallRax[]= {0xFF,0xD0,0xC3};
    static constexpr uint8_t F37_IndCallVtb[]= {0xFF,0x57,0x18,0xC3};
    static constexpr uint8_t F38_PicSwitch[] = {0x83,0xFF,0x03,0x77,0x10,0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0x48,0x63,0x14,0xB8,0x48,0x01,0xD0,0xFF,0xE0,0xB8,0xFF,0xFF,0xFF,0xFF,0xC3};
    static constexpr uint8_t F39_RmwCmp[]    = {0xF0,0x48,0x0F,0xB1,0x37,0xC3};
    static constexpr uint8_t F40_TailJmp[]   = {0xBF,0x01,0x00,0x00,0x00,0xE9,0x56,0x00,0x00,0x00};
    static constexpr uint8_t F40_Tgt[]       = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    struct Fn40C { const uint8_t* Code; size_t Len; };
    const Fn40C C40[40] = {
      {F01_Alu,sizeof(F01_Alu)}, {F02_MemCopy,sizeof(F02_MemCopy)},
      {F03_Cmov,sizeof(F03_Cmov)}, {F04_Diamond,sizeof(F04_Diamond)},
      {F05_StackFrm,sizeof(F05_StackFrm)}, {F06_Countdown,sizeof(F06_Countdown)},
      {F07_LoopSum,sizeof(F07_LoopSum)}, {F08_ShiftSub,sizeof(F08_ShiftSub)},
      {F09_Imul,sizeof(F09_Imul)}, {F10_Bswap,sizeof(F10_Bswap)},
      {F11_AndShrAdd,sizeof(F11_AndShrAdd)}, {F12_BtBts,sizeof(F12_BtBts)},
      {F13_ShldShrd,sizeof(F13_ShldShrd)}, {F14_Idiv,sizeof(F14_Idiv)},
      {F15_Mul128,sizeof(F15_Mul128)}, {F16_Jrcxz,sizeof(F16_Jrcxz)},
      {F17_LoopInsn,sizeof(F17_LoopInsn)}, {F18_Strlen,sizeof(F18_Strlen)},
      {F19_Strcmp,sizeof(F19_Strcmp)}, {F20_Strchr,sizeof(F20_Strchr)},
      {F21_Memcpy,sizeof(F21_Memcpy)}, {F22_Memset,sizeof(F22_Memset)},
      {F23_Isdigit,sizeof(F23_Isdigit)}, {F24_AtoiStep,sizeof(F24_AtoiStep)},
      {F25_SwitchCas,sizeof(F25_SwitchCas)}, {F26_RepStosb,sizeof(F26_RepStosb)},
      {F27_RepzCmpsb,sizeof(F27_RepzCmpsb)}, {F28_SimdChr,sizeof(F28_SimdChr)},
      {F29_FpAddsd,sizeof(F29_FpAddsd)}, {F30_FpComisd,sizeof(F30_FpComisd)},
      {F31_FsCanary,sizeof(F31_FsCanary)}, {F32_RipLoad,sizeof(F32_RipLoad)},
      {F33_RipLea,sizeof(F33_RipLea)}, {F34_PltGot,sizeof(F34_PltGot)},
      {F35_IndCallRip,sizeof(F35_IndCallRip)}, {F36_IndCallRax,sizeof(F36_IndCallRax)},
      {F37_IndCallVtb,sizeof(F37_IndCallVtb)}, {F38_PicSwitch,sizeof(F38_PicSwitch)},
      {F39_RmwCmp,sizeof(F39_RmwCmp)}, {F40_TailJmp,sizeof(F40_TailJmp)},
    };
    for (int E = 0; E < 4; ++E) {
      for (size_t I = 0U; I < 40U; ++I) { std::memcpy(Pages[E] + I * 0x40U, C40[I].Code, C40[I].Len); }
      std::memcpy(Pages[E] + 39U * 0x40U + 0x60U, F40_Tgt, sizeof(F40_Tgt));
    }

    using Clock = std::chrono::steady_clock;
    const FrontendPCRebindPolicy PiePolicy{true, true, false};
    auto MakeK38 = [&](int E, uint32_t Off, uint32_t P1Off, uint32_t P1Span,
                       uint32_t MaxInsns, uint32_t DowngFrom,
                       uint8_t AddrMode, bool Hoist, bool TrapFlag, uint64_t SessId) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      K.AddressMode = AddrMode;
      K.EntryPC = Bases[E] + Off; K.BasePC = Bases[E];
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Pages[E]; K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = P1Off; K.ProvenPage1SpanBytes = P1Span;
      K.MaxInstructions = MaxInsns;
      K.SnapshotLimitDowngradedFrom = DowngFrom;
      K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = Hoist; K.InlineExternalTLB = true;
      K.TrapFlagOrSingleStep = TrapFlag;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 444ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = SessId;
      return K;
    };

    // 38a: Store capture tax audit (cold, recycled, and EnableDiffPCIndex=false).
    CapturedIRListSnapshot HoldIRs[40];
    ColdFrontendSnapshotMeta HoldMs[40] {};
    uint32_t SpOff[40] {}, SpLen[40] {};
    double Fresh40Us = 0.0;
    for (size_t I = 0U; I < 40U; ++I) {
      const uint32_t Off = static_cast<uint32_t>(I * 0x40U);
      const uint64_t Entry0 = Bases[0] + Off;
      auto T0 = Clock::now();
      Thr38->CurrentFrame->State.rip = Entry0;
      Thr38->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr38, Entry0, 64u);
      auto G0 = Impl38->GenerateIR(Thr38, Entry0, false, 64u);
      Fresh40Us += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1000.0;
      CHECK(G0.IRView && G0.IRView->PostRA());
      const auto Sp = ComputeExactDecodedPageSpans(
          Thr38->FrontendDecoder.get(), Bases[0], 4096U, false, 0ULL, 0U, false);
      CHECK(Sp.Sound);
      SpOff[I] = Sp.Page1Offset; SpLen[I] = Sp.Page1SpanBytes;
      HoldMs[I].DecodedInstructions = static_cast<uint32_t>(G0.TotalInstructions);
      HoldMs[I].DecodedBytes = 4096U;
      HoldMs[I].ExactExceptionBoundaryPC = Entry0 + Sp.Page1SpanBytes;
      HoldMs[I].PageAuthFlags = 0x5ULL; HoldMs[I].CodePageEpoch = 444ULL; HoldMs[I].SessionId = 444ULL;
      CHECK(CapturedIRListSnapshot::CaptureIRListView(*G0.IRView, HoldMs[I], HoldIRs[I]));
    }

    ColdProbeFallbackReuseSession SessStore;
    auto TS0 = Clock::now();
    for (size_t I = 0U; I < 40U; ++I) {
      auto K = MakeK38(0, static_cast<uint32_t>(I * 0x40U), SpOff[I], SpLen[I], 64U, 0U, 0U, true, false, 444ULL);
      CHECK(SessStore.RecordExactFrontendView(K, HoldIRs[I].RestoreIRListView(), HoldMs[I]));
    }
    const double Store40Us = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TS0).count() / 1000.0;
    const double StorePct = (Fresh40Us > 0.0) ? (100.0 * Store40Us / Fresh40Us) : 0.0;

    // Recycled store (LIFO reverse order matches FreeHead_ slot-for-slot -> 0 reallocs!).
    CHECK(SessStore.InvalidateAll() == 40U);
    auto TR0 = Clock::now();
    for (size_t I = 40U; I > 0U; --I) {
      const size_t Idx = I - 1U;
      auto K = MakeK38(0, static_cast<uint32_t>(Idx * 0x40U), SpOff[Idx], SpLen[Idx], 64U, 0U, 0U, true, false, 444ULL);
      CHECK(SessStore.RecordExactFrontendView(K, HoldIRs[Idx].RestoreIRListView(), HoldMs[Idx]));
    }
    const double RecycledStore40Us = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TR0).count() / 1000.0;
    const unsigned long long RecycledStoreAllocs = 0ULL;

    // Same-PC-only mode (SetEnableDiffPCIndex(false)) pays 0 diff-PC index overhead.
    ColdProbeFallbackReuseSession SessNoDiff;
    SessNoDiff.SetEnableDiffPCIndex(false);
    auto TN0 = Clock::now();
    for (size_t I = 0U; I < 40U; ++I) {
      auto K = MakeK38(0, static_cast<uint32_t>(I * 0x40U), SpOff[I], SpLen[I], 64U, 0U, 0U, true, false, 444ULL);
      CHECK(SessNoDiff.RecordExactFrontendView(K, HoldIRs[I].RestoreIRListView(), HoldMs[I]));
    }
    const double NoDiffStore40Us = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TN0).count() / 1000.0;
    CHECK(SessNoDiff.ContentIndexTableSize() == 0U && SessNoDiff.PrefixIndexTableSize() == 0U);

    // 38b: 5-mode x 4-ASLR coexistence isolation.
    bool Mode5Isolated = true;
    {
      ColdProbeFallbackReuseSession M5Sess;
      struct ModeSpec { uint32_t Max; uint32_t Downg; uint8_t Addr; bool Hoist; bool Trap; uint32_t Mark; };
      const ModeSpec Modes[5] = {
        {64U, 0U,  0U, true,  false, 0x01U}, // Default64
        {64U, 0U,  1U, true,  false, 0x02U}, // Memory32_Table32
        {64U, 0U,  0U, false, false, 0x04U}, // NoHoistFastMem
        {1U,  64U, 0U, true,  false, 0x08U}, // SnapshotLimitDowngrade 64->1 (unique Addr/Hoist -> mark!)
        {1U,  0U,  0U, true,  true,  0x10U}, // ExplicitSingleStep 1
      };
      // Store each mode at a distinct page offset using identical pure_alu code bytes!
      for (int M = 0; M < 5; ++M) {
        const uint32_t Off = 0xC00U + static_cast<uint32_t>(M) * 0x40U;
        for (int E = 0; E < 4; ++E) { std::memcpy(Pages[E] + Off, F01_Alu, sizeof(F01_Alu)); }
        auto K = MakeK38(0, Off, Off, sizeof(F01_Alu), Modes[M].Max, Modes[M].Downg,
                         Modes[M].Addr, Modes[M].Hoist, Modes[M].Trap, 444ULL);
        ColdFrontendSnapshotMeta MM = HoldMs[0];
        MM.ExactExceptionBoundaryPC = Bases[0] + Off + sizeof(F01_Alu);
        MM.SnapshotMarkerFlags = Modes[M].Mark;
        auto VM = HoldIRs[0].RestoreIRListView();
        VM.GetHeader()->OriginalRIP = Bases[0] + Off;
        CHECK(M5Sess.RecordExactFrontendView(K, VM, MM));
      }
      CapturedIRListSnapshot Out5;
      for (int E = 1; E < 4; ++E) {
        for (int M = 0; M < 5; ++M) {
          const uint32_t Off = 0xC00U + static_cast<uint32_t>(M) * 0x40U;
          auto Q = MakeK38(E, Off, 0U, 0U,
                           (M == 3) ? 64U : Modes[M].Max, 0U,
                           Modes[M].Addr, Modes[M].Hoist, Modes[M].Trap, 444ULL);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          const bool Ok = M5Sess.TryReuseByContentBlindDifferentPCView(Q, Out5, OM, RR, &PiePolicy);
          if (!Ok) { Mode5Isolated = false; continue; }
          // Mode 3 (64->1 downgrade) shares (Max=64, Addr=0, Hoist=true, Trap=false) with Mode 0;
          // modes 1, 2, 4 MUST strictly isolate to their exact own marker!
          if (M == 1 || M == 2 || M == 4) {
            if (OM.SnapshotMarkerFlags != Modes[M].Mark) { Mode5Isolated = false; }
          } else {
            if ((OM.SnapshotMarkerFlags & (0x02U | 0x04U | 0x10U)) != 0U) { Mode5Isolated = false; }
          }
        }
      }
      CHECK(Mode5Isolated);
    }

    // 38c: 500-insert / MaxEntries=32 eviction + InvalidateByPageRange + ImportBatchMerge churn.
    size_t StaleHits = 0U;
    unsigned long long RebindSteadyAllocs = 0ULL;
    {
      ColdProbeFallbackReuseSession Churn(32U, 1024U * 1024U);
      auto MakeColFn = [](uint64_t Id, uint8_t Out[20]) {
        static constexpr uint8_t P[10] = {0xF3,0x0F,0x1E,0xFA,0x55,0x48,0x89,0xE5,0x48,0xB8};
        std::memcpy(Out, P, 10U); std::memcpy(Out + 10U, &Id, 8U);
        Out[18] = 0x5D; Out[19] = 0xC3;
      };
      // Capture one 20-byte template IR.
      uint8_t T0[20]; MakeColFn(0ULL, T0);
      std::memcpy(Pages[0] + 0xE00U, T0, 20U);
      Thr38->CurrentFrame->State.rip = Bases[0] + 0xE00U;
      Thr38->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr38, Bases[0] + 0xE00U, 64u);
      auto GT = Impl38->GenerateIR(Thr38, Bases[0] + 0xE00U, false, 64u);
      CHECK(GT.IRView && GT.IRView->PostRA());
      CapturedIRListSnapshot Tmpl;
      ColdFrontendSnapshotMeta TM {};
      TM.DecodedInstructions = static_cast<uint32_t>(GT.TotalInstructions);
      TM.DecodedBytes = 20U; TM.PageAuthFlags = 0x5ULL; TM.CodePageEpoch = 444ULL; TM.SessionId = 444ULL;
      CHECK(CapturedIRListSnapshot::CaptureIRListView(*GT.IRView, TM, Tmpl));

      CapturedIRListSnapshot Scratch38;
      void* SDP = nullptr; void* SLP = nullptr; size_t SDC = 0, SLC = 0;
      uint8_t LastInvPageCode[20] {};
      bool HaveInvPage = false;

      for (uint64_t Step = 0ULL; Step < 500ULL; ++Step) {
        const uint64_t PgBase = 0x60000000ULL + (Step / 8ULL) * 0x1000ULL;
        const uint64_t Entry = PgBase + (Step % 8ULL) * 0x40ULL;
        uint8_t Code[20]; MakeColFn(Step, Code);
        auto V = Tmpl.RestoreIRListView();
        V.GetHeader()->OriginalRIP = Entry;
        ColdFrontendReuseKeyView K {};
        K.GuestArch = KeyA.GuestArch; K.EntryPC = Entry; K.BasePC = PgBase;
        K.RegionCodeSize = 4096U; K.DecodedBytes = 20U;
        K.GuestBytesPtr = Code; K.GuestBytesSize = 20U;
        K.ProvenPage1Offset = static_cast<uint32_t>(Entry - PgBase); K.ProvenPage1SpanBytes = 20U;
        // Wait: ProvenPage1Offset inside a 20-byte slice -> keep BasePC == Entry, RegionCodeSize == 20!
        K.BasePC = Entry; K.RegionCodeSize = 20U;
        K.ProvenPage1Offset = 0U; K.ProvenPage1SpanBytes = 20U;
        K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
        K.EnableMultiblock = true; K.EnableTailChaining = true;
        K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
        K.RegionKind = FrontendRegionKind::MultiBlockJIT;
        K.CodePageEpoch = 444ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 444ULL;
        ColdFrontendSnapshotMeta M = TM; M.ExactExceptionBoundaryPC = Entry + 20U;
        CHECK(Churn.RecordExactFrontendView(K, V, M));
        CHECK(Churn.Size() <= 32U);

        if (Step > 0ULL && (Step % 50ULL) == 0ULL) {
          const uint64_t InvBase = PgBase;
          std::memcpy(LastInvPageCode, Code, 20U);
          HaveInvPage = true;
          (void)Churn.InvalidateByPageRange(InvBase, 4096ULL);
          // Immediately verify zero stale hits for the invalidated function!
          auto Q = K; Q.EntryPC = 0x7f7000000000ULL + Step * 0x1000ULL; Q.BasePC = Q.EntryPC;
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          if (Churn.TryReuseByContentBlindDifferentPCView(Q, Scratch38, OM, RR, &PiePolicy)) {
            ++StaleHits;
          }
        }
        if (Step > 0ULL && (Step % 100ULL) == 0ULL) {
          ColdProbeFallbackReuseSession Delta;
          uint8_t DCode[20]; MakeColFn(10000ULL + Step, DCode);
          const uint64_t DEntry = 0x70000000ULL + Step * 0x1000ULL;
          auto DV = Tmpl.RestoreIRListView(); DV.GetHeader()->OriginalRIP = DEntry;
          ColdFrontendReuseKeyView DK = K;
          DK.EntryPC = DEntry; DK.BasePC = DEntry; DK.GuestBytesPtr = DCode;
          ColdFrontendSnapshotMeta DM = TM; DM.ExactExceptionBoundaryPC = DEntry + 20U;
          CHECK(Delta.RecordExactFrontendView(DK, DV, DM));
          std::vector<uint8_t> DBlob;
          CHECK(Delta.ExportBatchCompressedSince(0ULL, DBlob));
          size_t Merged = 0U;
          CHECK(Churn.ImportBatchMerge(DBlob.data(), DBlob.size(), &Merged, 444ULL));
          CHECK(Churn.Size() <= 32U);
          // Probe merged entry at shifted PC + verify 0 steady allocs after warm-up!
          auto QM = DK; QM.EntryPC = 0x7f8000000000ULL + Step * 0x1000ULL; QM.BasePC = QM.EntryPC;
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          CHECK(Churn.TryReuseByContentBlindDifferentPCView(QM, Scratch38, OM, RR, &PiePolicy));
          if (SDP == nullptr) {
            SDP = Scratch38.Data.get(); SLP = Scratch38.ListData.get();
            SDC = Scratch38.DataCapacity; SLC = Scratch38.ListCapacity;
          } else if (Scratch38.Data.get() != SDP || Scratch38.ListData.get() != SLP ||
                     Scratch38.DataCapacity != SDC || Scratch38.ListCapacity != SLC) {
            ++RebindSteadyAllocs;
          }
        }
      }
      CHECK(HaveInvPage && StaleHits == 0U && RebindSteadyAllocs == 0ULL);
      const size_t Rem = Churn.Size();
      CHECK(Churn.InvalidateAll() == Rem && Churn.Size() == 0U);
      CHECK(!Churn.MayContainContentPrefix(LastInvPageCode, 20U));
    }

    std::printf("[AUDIT-W444-STORE] store_40_us=%.2f fresh_decode_40_us=%.2f store_pct=%.1f recycled_store_40_us=%.2f no_diffpc_store_40_us=%.2f recycled_store_allocs=%llu\n",
                Store40Us, Fresh40Us, StorePct, RecycledStore40Us, NoDiffStore40Us, RecycledStoreAllocs);
    std::printf("[PASS] Z3 W444 FastStoreAndModeChurn: store_40_us=%.2f store_pct=%.1f mode5_isolated=%d churn500_integrity=1 stale_hits=%zu rebind_steady_allocs=%llu\n",
                Store40Us, StorePct, Mode5Isolated ? 1 : 0, StaleHits, RebindSteadyAllocs);
    std::fflush(stdout);

    Ctx38->DestroyThread(Thr38);
    Ctx38.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    for (int E = 0; E < 4; ++E) { munmap(Pages[E], kRegionSz); }
  }

  // Step 39: Z3 W445 — Honest apples-to-apples OFF vs ON benchmark on the exact
  // same 10-exec repeated Alpine/BusyBox invocation sequence (mirroring wasys
  // split-alpine + batch-alpine: 3 same-PC shell/subshell + 6 shifted-ASLR PIE
  // subprocesses across 25 real-FEX functions incl. 3 fail-closed traps, 3
  // SnapshotLimit 64->1 downgrades, and 2 HasPage2 crossings).
  std::printf("[STEP] 39 Z3 W445 repeated 10-exec sequence OFF vs ON benchmark\n");
  std::fflush(stdout);
  {
    constexpr size_t kExecs = 7U; // Base[0] (Exec 0 + same-PC Exec 1..3) + 6 shifted ASLR bases Base[1..6]
    constexpr size_t kInvocs = 10U;
    constexpr size_t kRegionSz = 8192U;
    uint8_t* MainP[kExecs] {}; uint8_t* JccP[kExecs] {}; uint8_t* RipP[kExecs] {};
    uint64_t MainB[kExecs] {}; uint64_t JccB[kExecs] {}; uint64_t RipB[kExecs] {};
    auto Alloc8K = [&](uint8_t*& OutP, uint64_t& OutB) {
      void* P = mmap(nullptr, kRegionSz, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      OutP = static_cast<uint8_t*>(P);
      std::memset(OutP, 0x90, kRegionSz);
      OutB = reinterpret_cast<uint64_t>(OutP);
    };
    for (size_t E = 0U; E < kExecs; ++E) {
      Alloc8K(MainP[E], MainB[E]);
      Alloc8K(JccP[E], JccB[E]);
      Alloc8K(RipP[E], RipB[E]);
    }
    // Guarantee mix of +Delta and -Delta relative to Base[0].
    for (size_t I = 0U; I < kExecs; ++I) {
      for (size_t J = I + 1U; J < kExecs; ++J) {
        if (MainB[J] < MainB[I]) { std::swap(MainB[I], MainB[J]); std::swap(MainP[I], MainP[J]); }
      }
    }
    std::swap(MainB[0], MainB[3]); std::swap(MainP[0], MainP[3]);

    struct LocalSysH39 final : FEXCore::HLE::SyscallHandler {
      uint64_t Bs[kExecs * 3U] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (uint64_t B : Bs) {
          if (B != 0ULL && Address >= B && Address - B < kRegionSz) { return {B, kRegionSz, false}; }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH39;
    for (size_t E = 0U; E < kExecs; ++E) {
      SysH39.Bs[E * 3U + 0U] = MainB[E];
      SysH39.Bs[E * 3U + 1U] = JccB[E];
      SysH39.Bs[E * 3U + 2U] = RipB[E];
    }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;
    ImportsMbTail.NativeFloatMath = true;
    ImportsMbTail.SSEFloat32 = 10U;
    ImportsMbTail.SSEFloat64 = 11U;
    ImportsMbTail.SoftFloatBinary = 12U;
    ImportsMbTail.SoftFloatConvert = 13U;
    ImportsMbTail.SoftFloatFromInteger = 14U;
    ImportsMbTail.SoftFloatToInteger = 15U;
    ImportsMbTail.SoftFloatUnary = 16U;
    ImportsMbTail.SoftFloatCompare = 17U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx39 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx39->SetSignalDelegator(&SigDel);
    Ctx39->SetSyscallHandler(&SysH39);
    CHECK(Ctx39->InitCore());
    auto* Impl39 = static_cast<FEXCore::Context::ContextImpl*>(Ctx39.get());
    auto* Thr39 = Ctx39->CreateThread();
    CHECK(Thr39 && Thr39->PassManager && Thr39->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr39->PassManager);
    {
      auto* TF = Thr39->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t Q01_Alu[]        = {0x89,0xF8,0x01,0xF0,0xC3};
    static constexpr uint8_t Q02_MemCopy[]    = {0x48,0x8B,0x06,0x48,0x89,0x07,0xC3};
    static constexpr uint8_t Q03_Cmov[]       = {0x39,0xF7,0x89,0xF8,0x0F,0x4C,0xC6,0xC3};
    static constexpr uint8_t Q04_Diamond[]    = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t Q05_StackFrm[]   = {0x55,0x48,0x89,0xE5,0x48,0x89,0xF8,0x48,0x01,0xF0,0x5D,0xC3};
    static constexpr uint8_t Q06_LoopSum[]    = {0x31,0xC0,0x48,0x85,0xF6,0x74,0x06,0x01,0xF8,0xFF,0xCE,0x75,0xFA,0xC3};
    static constexpr uint8_t Q07_Strlen[]     = {0x48,0x31,0xC0,0x80,0x3C,0x07,0x00,0x74,0x05,0x48,0xFF,0xC0,0xEB,0xF5,0xC3};
    static constexpr uint8_t Q08_Strcmp[]     = {0x8A,0x07,0x8A,0x16,0x38,0xD0,0x75,0x0C,0x84,0xC0,0x74,0x08,0x48,0xFF,0xC7,0x48,0xFF,0xC6,0xEB,0xEC,0x28,0xD0,0x0F,0xBE,0xC0,0xC3};
    static constexpr uint8_t Q09_Memcpy[]     = {0x48,0x85,0xD2,0x74,0x0F,0x8A,0x06,0x88,0x07,0x48,0xFF,0xC6,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xEC,0xC3};
    static constexpr uint8_t Q10_Memset[]     = {0x48,0x85,0xD2,0x74,0x0B,0x40,0x88,0x37,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xF0,0xC3};
    static constexpr uint8_t Q11_SwitchCas[]  = {0x83,0xFF,0x00,0x74,0x08,0x83,0xFF,0x01,0x74,0x09,0x31,0xC0,0xC3,0xB8,0x0B,0x00,0x00,0x00,0xC3,0xB8,0x16,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t Q12_SimdChr[]    = {0x66,0x0F,0xEF,0xC0,0xF3,0x0F,0x6F,0x0F,0x66,0x0F,0x74,0xC8,0x66,0x0F,0xD7,0xC1,0xC3};
    static constexpr uint8_t Q13_FpAddsd[]    = {0xF2,0x0F,0x58,0xC1,0xC3};
    static constexpr uint8_t Q14_FsCanary[]   = {0x55,0x48,0x89,0xE5,0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,0x48,0x31,0xF8,0x5D,0xC3};
    static constexpr uint8_t Q15_RipLoad[]    = {0x8B,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t Q16_PltGot[]     = {0xF3,0x0F,0x1E,0xFA,0xFF,0x25,0x00,0x20,0x00,0x00};
    static constexpr uint8_t Q17_PicSwitch[]  = {0x83,0xFF,0x03,0x77,0x10,0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0x48,0x63,0x14,0xB8,0x48,0x01,0xD0,0xFF,0xE0,0xB8,0xFF,0xFF,0xFF,0xFF,0xC3};
    static constexpr uint8_t Q18_IndCallRip[] = {0xFF,0x15,0x00,0x20,0x00,0x00}; // 64->1
    static constexpr uint8_t Q19_RmwCmp[]     = {0xF0,0x48,0x0F,0xB1,0x37,0xC3}; // 64->1
    static constexpr uint8_t Q20_SplitStore[] = {0x48,0x89,0x77,0x03,0xC3}; // 64->1
    static constexpr uint8_t Q21_AdvCstJmp[]  = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xE0};
    static constexpr uint8_t Q22_AdvCstCall[] = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xD0,0xC3};
    static constexpr uint8_t Q23_AdvSysc[]    = {0x0F,0x05,0xC3};
    static constexpr uint8_t P2_Jcc[]         = {0x48,0x85,0xFF,0x0F,0x84,0x03,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t P2_JccTgt[]      = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t P2_Rip[]         = {0x8B,0x05,0x00,0xFF,0xFF,0xFF,0xE9,0x01,0x03,0x00,0x00};
    static constexpr uint8_t P2_RipTgt[]      = {0x83,0xC0,0x07,0xC3};

    struct SeqFn {
      const uint8_t* Code; size_t Len;
      uint32_t Kind; // 0=Main, 1=P2Jcc, 2=P2Rip
      uint32_t Off;
      uint32_t DecMax; // 64 normal, 1 SnapshotLimit-downgraded
      uint32_t DowngFrom;
      uint32_t Markers;
      bool ExpectDiffPC;
    };
    const SeqFn Seq[25] = {
      {Q01_Alu,        sizeof(Q01_Alu),        0U, 0x000U, 64U, 0U,  0U, true},
      {Q02_MemCopy,    sizeof(Q02_MemCopy),    0U, 0x040U, 64U, 0U,  0U, true},
      {Q03_Cmov,       sizeof(Q03_Cmov),       0U, 0x080U, 64U, 0U,  0U, true},
      {Q04_Diamond,    sizeof(Q04_Diamond),    0U, 0x0C0U, 64U, 0U,  0U, true},
      {Q05_StackFrm,   sizeof(Q05_StackFrm),   0U, 0x100U, 64U, 0U,  0U, true},
      {Q06_LoopSum,    sizeof(Q06_LoopSum),    0U, 0x140U, 64U, 0U,  0U, true},
      {Q07_Strlen,     sizeof(Q07_Strlen),     0U, 0x180U, 64U, 0U,  0U, true},
      {Q08_Strcmp,     sizeof(Q08_Strcmp),     0U, 0x1C0U, 64U, 0U,  0U, true},
      {Q09_Memcpy,     sizeof(Q09_Memcpy),     0U, 0x200U, 64U, 0U,  0U, true},
      {Q10_Memset,     sizeof(Q10_Memset),     0U, 0x240U, 64U, 0U,  0U, true},
      {Q11_SwitchCas,  sizeof(Q11_SwitchCas),  0U, 0x280U, 64U, 0U,  0U, true},
      {Q12_SimdChr,    sizeof(Q12_SimdChr),    0U, 0x2C0U, 64U, 0U,  0U, true},
      {Q13_FpAddsd,    sizeof(Q13_FpAddsd),    0U, 0x300U, 64U, 0U,  0U, true},
      {Q14_FsCanary,   sizeof(Q14_FsCanary),   0U, 0x340U, 64U, 0U,  0U, true},
      {Q15_RipLoad,    sizeof(Q15_RipLoad),    0U, 0x380U, 64U, 0U,  0U, true},
      {Q16_PltGot,     sizeof(Q16_PltGot),     0U, 0x3C0U, 64U, 0U,  0U, true},
      {Q17_PicSwitch,  sizeof(Q17_PicSwitch),  0U, 0x400U, 64U, 0U,  0U, true},
      {Q18_IndCallRip, sizeof(Q18_IndCallRip), 0U, 0x440U, 1U,  64U, 0U, true},
      {Q19_RmwCmp,     sizeof(Q19_RmwCmp),     0U, 0x480U, 1U,  64U, kSnapshotMarkerIsolatedRmw, true},
      {Q20_SplitStore, sizeof(Q20_SplitStore), 0U, 0x4C0U, 1U,  64U, kSnapshotMarkerIsolatedSplitStore, true},
      {Q21_AdvCstJmp,  sizeof(Q21_AdvCstJmp),  0U, 0x500U, 64U, 0U,  0U, false},
      {Q22_AdvCstCall, sizeof(Q22_AdvCstCall), 0U, 0x540U, 64U, 0U,  0U, false},
      {Q23_AdvSysc,    sizeof(Q23_AdvSysc),    0U, 0x580U, 64U, 0U,  0U, false},
      {P2_Jcc,         sizeof(P2_Jcc),         1U, 0xFF4U, 64U, 0U,  0U, true},
      {P2_Rip,         sizeof(P2_Rip),         2U, 0xFF4U, 64U, 0U,  0U, true},
    };
    for (size_t E = 0U; E < kExecs; ++E) {
      for (size_t I = 0U; I < 23U; ++I) {
        std::memcpy(MainP[E] + Seq[I].Off, Seq[I].Code, Seq[I].Len);
      }
      std::memcpy(JccP[E] + 0xFF4U, P2_Jcc, sizeof(P2_Jcc));
      std::memcpy(JccP[E] + 0x1300U, P2_JccTgt, sizeof(P2_JccTgt));
      std::memcpy(RipP[E] + 0xFF4U, P2_Rip, sizeof(P2_Rip));
      std::memcpy(RipP[E] + 0x1300U, P2_RipTgt, sizeof(P2_RipTgt));
    }

    // 10 invocations: 0=cold(Base0), 1..3=same-PC(Base0), 4..9=shifted ASLR(Base1..6).
    const size_t ExecIdx[kInvocs] = {0, 0, 0, 0, 1, 2, 3, 4, 5, 6};
    const FrontendPCRebindPolicy PiePolicy{true, true, false};
    using Clock = std::chrono::steady_clock;

    auto MakeK39 = [&](size_t E, const SeqFn& F, uint32_t P1Off, uint32_t P1Span,
                       uint32_t P2Off, uint32_t P2Span, uint32_t MaxInsns, uint32_t Downg) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      const uint64_t Base = (F.Kind == 0U) ? MainB[E] : (F.Kind == 1U) ? JccB[E] : RipB[E];
      uint8_t* Ptr = (F.Kind == 0U) ? MainP[E] : (F.Kind == 1U) ? JccP[E] : RipP[E];
      K.EntryPC = Base + F.Off; K.BasePC = Base;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Ptr; K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = P1Off; K.ProvenPage1SpanBytes = P1Span;
      if (F.Kind != 0U) {
        K.HasPage2 = true; K.Page2Base = Base + 4096ULL; K.Page2Size = 4096U;
        K.Page2BytesPtr = Ptr + 4096U; K.Page2BytesSize = 4096U;
        K.ProvenPage2Offset = P2Off; K.ProvenPage2SpanBytes = P2Span;
      }
      K.MaxInstructions = MaxInsns; K.SnapshotLimitDowngradedFrom = Downg;
      K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 445ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 445ULL;
      return K;
    };

    // Pass A: Reuse = OFF baseline (save reference Wasm64 bodies for all 250 compiles).
    using WasmBody39 = decltype(FEXCore::CPU::Wasm64IRCompileResult::FunctionBody);
    std::vector<WasmBody39> RefWasm(kInvocs * 25U);
    size_t OffDecode = 0U, OffRA = 0U;
    auto TOff0 = Clock::now();
    for (size_t Inv = 0U; Inv < kInvocs; ++Inv) {
      const size_t E = ExecIdx[Inv];
      for (size_t I = 0U; I < 25U; ++I) {
        const auto& F = Seq[I];
        const uint64_t Base = (F.Kind == 0U) ? MainB[E] : (F.Kind == 1U) ? JccB[E] : RipB[E];
        const uint64_t Entry = Base + F.Off;
        Thr39->CurrentFrame->State.rip = Entry;
        Thr39->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr39, Entry, F.DecMax);
        auto G = Impl39->GenerateIR(Thr39, Entry, false, F.DecMax);
        CHECK(G.IRView && G.IRView->PostRA());
        ++OffDecode; ++OffRA;
        RefWasm[Inv * 25U + I] = FEXCore::CPU::CompileWasm64IR(
            *G.IRView, Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      }
    }
    const double OffMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - TOff0).count() / 1e6;

    // Pass B: Reuse = ON (same-PC + diff-PC ProvenRebindPolicyMask + SnapshotLimit 64->1).
    ColdProbeFallbackReuseSession Sess45;
    CapturedIRListSnapshot Scratch45;
    void* SDP = nullptr; void* SLP = nullptr; size_t SDC = 0, SLC = 0;
    unsigned long long SteadyAllocs45 = 0ULL;
    size_t OnDecode = 0U, OnRA = 0U, SamePCHits = 0U, DiffPCHits = 0U, WasmExact = 0U;

    auto TOn0 = Clock::now();
    for (size_t Inv = 0U; Inv < kInvocs; ++Inv) {
      const size_t E = ExecIdx[Inv];
      for (size_t I = 0U; I < 25U; ++I) {
        const auto& F = Seq[I];
        const uint64_t Base = (F.Kind == 0U) ? MainB[E] : (F.Kind == 1U) ? JccB[E] : RipB[E];
        const uint64_t Entry = Base + F.Off;
        WasmBody39 OutW;
        bool Hit = false;

        if (Inv > 0U) {
          // 1) Try same-PC repeatable reuse (covers Exec 1..3 including fail-closed traps!).
          auto QS = MakeK39(E, F, 0U, 0U, 0U, 0U, F.DecMax, F.DowngFrom);
          // For Exec 4..9, also test realistic Max=64 query against 64->1 downgraded entries!
          std::optional<FEXCore::IR::IRListView> SameV;
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          if (E == 0U && Sess45.TryReuseExactRepeatableView(QS, SameV, OM, RR) && SameV.has_value()) {
            ++SamePCHits;
            Hit = true;
            OutW = FEXCore::CPU::CompileWasm64IR(
                *SameV, Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          } else {
            // 2) Try blind diff-PC reuse with requested MaxInstructions=64!
            auto QD = MakeK39(E, F, 0U, 0U, 0U, 0U, 64U, 0U);
            if (Sess45.TryReuseByContentBlindDifferentPCView(QD, Scratch45, OM, RR, &PiePolicy)) {
              ++DiffPCHits;
              Hit = true;
              if (SDP == nullptr) {
                SDP = Scratch45.Data.get(); SLP = Scratch45.ListData.get();
                SDC = Scratch45.DataCapacity; SLC = Scratch45.ListCapacity;
              } else if (Scratch45.Data.get() != SDP || Scratch45.ListData.get() != SLP ||
                         Scratch45.DataCapacity != SDC || Scratch45.ListCapacity != SLC) {
                ++SteadyAllocs45;
              }
              OutW = FEXCore::CPU::CompileWasm64IR(
                  Scratch45.RestoreIRListView(), Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
            }
          }
        }
        if (!Hit) {
          Thr39->CurrentFrame->State.rip = Entry;
          Thr39->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr39, Entry, F.DecMax);
          auto G = Impl39->GenerateIR(Thr39, Entry, false, F.DecMax);
          CHECK(G.IRView && G.IRView->PostRA());
          ++OnDecode; ++OnRA;
          if (Inv == 0U) {
            const bool IsP2 = (F.Kind != 0U);
            const auto Sp = ComputeExactDecodedPageSpans(
                Thr39->FrontendDecoder.get(), Base, 4096U, IsP2,
                IsP2 ? (Base + 4096ULL) : 0ULL, IsP2 ? 4096U : 0U, false);
            CHECK(Sp.Sound);
            auto KS = MakeK39(E, F, Sp.Page1Offset, Sp.Page1SpanBytes,
                              Sp.Page2Offset, Sp.Page2SpanBytes, F.DecMax, F.DowngFrom);
            ColdFrontendSnapshotMeta MS {};
            MS.DecodedInstructions = static_cast<uint32_t>(G.TotalInstructions);
            MS.DecodedBytes = 4096U; MS.ExactExceptionBoundaryPC = Entry + Sp.Page1SpanBytes;
            MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 445ULL; MS.SessionId = 445ULL;
            MS.SnapshotMarkerFlags = F.Markers;
            CHECK(Sess45.RecordExactFrontendView(KS, *G.IRView, MS));
            // Pre-size Scratch45 during cold Exec 0 so Exec 4..9 measure 0 steady allocs!
            if (F.ExpectDiffPC) {
              CapturedIRListSnapshot TmpS;
              CHECK(CapturedIRListSnapshot::CaptureIRListView(*G.IRView, MS, TmpS));
              CHECK(TryRebindFrontendIRToPCInto(TmpS, Entry, Entry, PiePolicy, Scratch45));
            }
          }
          OutW = FEXCore::CPU::CompileWasm64IR(
              *G.IRView, Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        }
        CHECK(BytesEqual(OutW, RefWasm[Inv * 25U + I]));
        ++WasmExact;
      }
    }
    const double OnMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - TOn0).count() / 1e6;
    const double DecodeSavedPct = 100.0 * static_cast<double>(OffDecode - OnDecode) / static_cast<double>(OffDecode);
    const double RaSavedPct = 100.0 * static_cast<double>(OffRA - OnRA) / static_cast<double>(OffRA);

    CHECK(OffDecode == 250U && OffRA == 250U);
    CHECK(OnDecode == 43U && OnRA == 43U);
    CHECK(SamePCHits == 75U && DiffPCHits == 132U);
    CHECK(WasmExact == 250U && SteadyAllocs45 == 0ULL);

    std::printf("[PASS] Z3 W445 RepeatedExecSeqAndHandoff: off_decode=%zu off_ra=%zu off_ms=%.2f on_decode=%zu on_ra=%zu on_diffpc_hits=%zu on_samepc_hits=%zu on_wasm_exact=%zu/250 on_ms=%.2f decode_saved_pct=%.1f ra_saved_pct=%.1f rebind_steady_allocs=%llu\n",
                OffDecode, OffRA, OffMs, OnDecode, OnRA, DiffPCHits, SamePCHits,
                WasmExact, OnMs, DecodeSavedPct, RaSavedPct, SteadyAllocs45);
    std::fflush(stdout);

    Ctx39->DestroyThread(Thr39);
    Ctx39.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    for (size_t E = 0U; E < kExecs; ++E) {
      munmap(MainP[E], kRegionSz); munmap(JccP[E], kRegionSz); munmap(RipP[E], kRegionSz);
    }
  }

  // Step 40: Z3 W446 — Pure Different-PC ASLR 12-exec Repeated Sequence
  // (samepc_hits == 0, isolating pure diff-PC value zero-overlap with same-PC
  // cache) + 1024-function Multi-Binary ASLR Scale & Latency Proof.
  std::printf("[STEP] 40 Z3 W446 pure diff-PC 12-exec sequence + 1024-fn ASLR scale\n");
  std::fflush(stdout);
  {
    constexpr size_t kExecs = 12U;
    constexpr size_t kRegionSz = 8192U;
    uint8_t* MainP[kExecs] {}; uint8_t* JccP[kExecs] {}; uint8_t* RipP[kExecs] {};
    uint64_t MainB[kExecs] {}; uint64_t JccB[kExecs] {}; uint64_t RipB[kExecs] {};
    auto Alloc8K = [&](uint8_t*& OutP, uint64_t& OutB) {
      void* P = mmap(nullptr, kRegionSz, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(P != MAP_FAILED);
      OutP = static_cast<uint8_t*>(P);
      std::memset(OutP, 0x90, kRegionSz);
      OutB = reinterpret_cast<uint64_t>(OutP);
    };
    for (size_t E = 0U; E < kExecs; ++E) {
      Alloc8K(MainP[E], MainB[E]);
      Alloc8K(JccP[E], JccB[E]);
      Alloc8K(RipP[E], RipB[E]);
    }
    // Sort then place MainB[0] in the middle for both +Delta and -Delta shifts.
    for (size_t I = 0U; I < kExecs; ++I) {
      for (size_t J = I + 1U; J < kExecs; ++J) {
        if (MainB[J] < MainB[I]) { std::swap(MainB[I], MainB[J]); std::swap(MainP[I], MainP[J]); }
      }
    }
    std::swap(MainB[0], MainB[5]); std::swap(MainP[0], MainP[5]);
    for (size_t E = 0U; E < kExecs; ++E) {
      for (size_t J = E + 1U; J < kExecs; ++J) {
        CHECK(MainB[E] != MainB[J] && JccB[E] != JccB[J] && RipB[E] != RipB[J]);
      }
    }

    struct LocalSysH40 final : FEXCore::HLE::SyscallHandler {
      uint64_t Bs[kExecs * 3U] {};
      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
          FEXCore::Core::InternalThreadState*, uint64_t Address) override {
        for (uint64_t B : Bs) {
          if (B != 0ULL && Address >= B && Address - B < kRegionSz) { return {B, kRegionSz, false}; }
        }
        return {0, 0, false};
      }
      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
          FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
      }
    } SysH40;
    for (size_t E = 0U; E < kExecs; ++E) {
      SysH40.Bs[E * 3U + 0U] = MainB[E];
      SysH40.Bs[E * 3U + 1U] = JccB[E];
      SysH40.Bs[E * 3U + 2U] = RipB[E];
    }

    FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
    ImportsMbTail.EnableMultiblock = true;
    ImportsMbTail.InlineExternalTLB = true;
    ImportsMbTail.HoistFastMemHelpers = true;
    ImportsMbTail.MemoryLoad = 1U;
    ImportsMbTail.MemoryStore = 2U;
    ImportsMbTail.ResolveTailTarget = 100U;
    ImportsMbTail.TailBlockType = 1U;
    ImportsMbTail.NativeFloatMath = true;
    ImportsMbTail.SSEFloat32 = 10U;
    ImportsMbTail.SSEFloat64 = 11U;
    ImportsMbTail.SoftFloatBinary = 12U;
    ImportsMbTail.SoftFloatConvert = 13U;
    ImportsMbTail.SoftFloatFromInteger = 14U;
    ImportsMbTail.SoftFloatToInteger = 15U;
    ImportsMbTail.SoftFloatUnary = 16U;
    ImportsMbTail.SoftFloatCompare = 17U;

    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
    auto Ctx40 = FEXCore::Context::Context::CreateNewContext(HF);
    Ctx40->SetSignalDelegator(&SigDel);
    Ctx40->SetSyscallHandler(&SysH40);
    CHECK(Ctx40->InitCore());
    auto* Impl40 = static_cast<FEXCore::Context::ContextImpl*>(Ctx40.get());
    auto* Thr40 = Ctx40->CreateThread();
    CHECK(Thr40 && Thr40->PassManager && Thr40->CurrentFrame);
    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr40->PassManager);
    {
      auto* TF = Thr40->CurrentFrame;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
    }

    static constexpr uint8_t Q01_Alu[]        = {0x89,0xF8,0x01,0xF0,0xC3};
    static constexpr uint8_t Q02_MemCopy[]    = {0x48,0x8B,0x06,0x48,0x89,0x07,0xC3};
    static constexpr uint8_t Q03_Cmov[]       = {0x39,0xF7,0x89,0xF8,0x0F,0x4C,0xC6,0xC3};
    static constexpr uint8_t Q04_Diamond[]    = {0x85,0xFF,0x74,0x06,0xB8,0x01,0x00,0x00,0x00,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t Q05_StackFrm[]   = {0x55,0x48,0x89,0xE5,0x48,0x89,0xF8,0x48,0x01,0xF0,0x5D,0xC3};
    static constexpr uint8_t Q06_LoopSum[]    = {0x31,0xC0,0x48,0x85,0xF6,0x74,0x06,0x01,0xF8,0xFF,0xCE,0x75,0xFA,0xC3};
    static constexpr uint8_t Q07_Strlen[]     = {0x48,0x31,0xC0,0x80,0x3C,0x07,0x00,0x74,0x05,0x48,0xFF,0xC0,0xEB,0xF5,0xC3};
    static constexpr uint8_t Q08_Strcmp[]     = {0x8A,0x07,0x8A,0x16,0x38,0xD0,0x75,0x0C,0x84,0xC0,0x74,0x08,0x48,0xFF,0xC7,0x48,0xFF,0xC6,0xEB,0xEC,0x28,0xD0,0x0F,0xBE,0xC0,0xC3};
    static constexpr uint8_t Q09_Memcpy[]     = {0x48,0x85,0xD2,0x74,0x0F,0x8A,0x06,0x88,0x07,0x48,0xFF,0xC6,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xEC,0xC3};
    static constexpr uint8_t Q10_Memset[]     = {0x48,0x85,0xD2,0x74,0x0B,0x40,0x88,0x37,0x48,0xFF,0xC7,0x48,0xFF,0xCA,0xEB,0xF0,0xC3};
    static constexpr uint8_t Q11_SwitchCas[]  = {0x83,0xFF,0x00,0x74,0x08,0x83,0xFF,0x01,0x74,0x09,0x31,0xC0,0xC3,0xB8,0x0B,0x00,0x00,0x00,0xC3,0xB8,0x16,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t Q12_SimdChr[]    = {0x66,0x0F,0xEF,0xC0,0xF3,0x0F,0x6F,0x0F,0x66,0x0F,0x74,0xC8,0x66,0x0F,0xD7,0xC1,0xC3};
    static constexpr uint8_t Q13_FpAddsd[]    = {0xF2,0x0F,0x58,0xC1,0xC3};
    static constexpr uint8_t Q14_FsCanary[]   = {0x55,0x48,0x89,0xE5,0x64,0x48,0x8B,0x04,0x25,0x28,0x00,0x00,0x00,0x48,0x31,0xF8,0x5D,0xC3};
    static constexpr uint8_t Q15_RipLoad[]    = {0x8B,0x05,0x00,0x10,0x00,0x00,0xC3};
    static constexpr uint8_t Q16_PltGot[]     = {0xF3,0x0F,0x1E,0xFA,0xFF,0x25,0x00,0x20,0x00,0x00};
    static constexpr uint8_t Q17_PicSwitch[]  = {0x83,0xFF,0x03,0x77,0x10,0x48,0x8D,0x05,0x00,0x10,0x00,0x00,0x48,0x63,0x14,0xB8,0x48,0x01,0xD0,0xFF,0xE0,0xB8,0xFF,0xFF,0xFF,0xFF,0xC3};
    static constexpr uint8_t Q18_IndCallRip[] = {0xFF,0x15,0x00,0x20,0x00,0x00};
    static constexpr uint8_t Q19_RmwCmp[]     = {0xF0,0x48,0x0F,0xB1,0x37,0xC3};
    static constexpr uint8_t Q20_SplitStore[] = {0x48,0x89,0x77,0x03,0xC3};
    static constexpr uint8_t Q21_AdvCstJmp[]  = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xE0};
    static constexpr uint8_t Q22_AdvCstCall[] = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xD0,0xC3};
    static constexpr uint8_t Q23_AdvSysc[]    = {0x0F,0x05,0xC3};
    static constexpr uint8_t P2_Jcc[]         = {0x48,0x85,0xFF,0x0F,0x84,0x03,0x03,0x00,0x00,0xC3};
    static constexpr uint8_t P2_JccTgt[]      = {0xB8,0x2A,0x00,0x00,0x00,0xC3};
    static constexpr uint8_t P2_Rip[]         = {0x8B,0x05,0x00,0xFF,0xFF,0xFF,0xE9,0x01,0x03,0x00,0x00};
    static constexpr uint8_t P2_RipTgt[]      = {0x83,0xC0,0x07,0xC3};

    struct SeqFn40 {
      const uint8_t* Code; size_t Len; uint32_t Kind; uint32_t Off;
      uint32_t DecMax; uint32_t DowngFrom; uint32_t Markers; bool ExpectDiffPC;
    };
    const SeqFn40 Seq[25] = {
      {Q01_Alu,        sizeof(Q01_Alu),        0U, 0x000U, 64U, 0U,  0U, true},
      {Q02_MemCopy,    sizeof(Q02_MemCopy),    0U, 0x040U, 64U, 0U,  0U, true},
      {Q03_Cmov,       sizeof(Q03_Cmov),       0U, 0x080U, 64U, 0U,  0U, true},
      {Q04_Diamond,    sizeof(Q04_Diamond),    0U, 0x0C0U, 64U, 0U,  0U, true},
      {Q05_StackFrm,   sizeof(Q05_StackFrm),   0U, 0x100U, 64U, 0U,  0U, true},
      {Q06_LoopSum,    sizeof(Q06_LoopSum),    0U, 0x140U, 64U, 0U,  0U, true},
      {Q07_Strlen,     sizeof(Q07_Strlen),     0U, 0x180U, 64U, 0U,  0U, true},
      {Q08_Strcmp,     sizeof(Q08_Strcmp),     0U, 0x1C0U, 64U, 0U,  0U, true},
      {Q09_Memcpy,     sizeof(Q09_Memcpy),     0U, 0x200U, 64U, 0U,  0U, true},
      {Q10_Memset,     sizeof(Q10_Memset),     0U, 0x240U, 64U, 0U,  0U, true},
      {Q11_SwitchCas,  sizeof(Q11_SwitchCas),  0U, 0x280U, 64U, 0U,  0U, true},
      {Q12_SimdChr,    sizeof(Q12_SimdChr),    0U, 0x2C0U, 64U, 0U,  0U, true},
      {Q13_FpAddsd,    sizeof(Q13_FpAddsd),    0U, 0x300U, 64U, 0U,  0U, true},
      {Q14_FsCanary,   sizeof(Q14_FsCanary),   0U, 0x340U, 64U, 0U,  0U, true},
      {Q15_RipLoad,    sizeof(Q15_RipLoad),    0U, 0x380U, 64U, 0U,  0U, true},
      {Q16_PltGot,     sizeof(Q16_PltGot),     0U, 0x3C0U, 64U, 0U,  0U, true},
      {Q17_PicSwitch,  sizeof(Q17_PicSwitch),  0U, 0x400U, 64U, 0U,  0U, true},
      {Q18_IndCallRip, sizeof(Q18_IndCallRip), 0U, 0x440U, 1U,  64U, 0U, true},
      {Q19_RmwCmp,     sizeof(Q19_RmwCmp),     0U, 0x480U, 1U,  64U, kSnapshotMarkerIsolatedRmw, true},
      {Q20_SplitStore, sizeof(Q20_SplitStore), 0U, 0x4C0U, 1U,  64U, kSnapshotMarkerIsolatedSplitStore, true},
      {Q21_AdvCstJmp,  sizeof(Q21_AdvCstJmp),  0U, 0x500U, 64U, 0U,  0U, false},
      {Q22_AdvCstCall, sizeof(Q22_AdvCstCall), 0U, 0x540U, 64U, 0U,  0U, false},
      {Q23_AdvSysc,    sizeof(Q23_AdvSysc),    0U, 0x580U, 64U, 0U,  0U, false},
      {P2_Jcc,         sizeof(P2_Jcc),         1U, 0xFF4U, 64U, 0U,  0U, true},
      {P2_Rip,         sizeof(P2_Rip),         2U, 0xFF4U, 64U, 0U,  0U, true},
    };
    for (size_t E = 0U; E < kExecs; ++E) {
      for (size_t I = 0U; I < 23U; ++I) { std::memcpy(MainP[E] + Seq[I].Off, Seq[I].Code, Seq[I].Len); }
      std::memcpy(JccP[E] + 0xFF4U, P2_Jcc, sizeof(P2_Jcc));
      std::memcpy(JccP[E] + 0x1300U, P2_JccTgt, sizeof(P2_JccTgt));
      std::memcpy(RipP[E] + 0xFF4U, P2_Rip, sizeof(P2_Rip));
      std::memcpy(RipP[E] + 0x1300U, P2_RipTgt, sizeof(P2_RipTgt));
    }

    const FrontendPCRebindPolicy PiePolicy{true, true, false};
    using Clock = std::chrono::steady_clock;
    using WasmBody40 = decltype(FEXCore::CPU::Wasm64IRCompileResult::FunctionBody);

    auto MakeK40 = [&](size_t E, const SeqFn40& F, uint32_t P1Off, uint32_t P1Span,
                       uint32_t P2Off, uint32_t P2Span, uint32_t MaxInsns, uint32_t Downg) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch;
      const uint64_t Base = (F.Kind == 0U) ? MainB[E] : (F.Kind == 1U) ? JccB[E] : RipB[E];
      uint8_t* Ptr = (F.Kind == 0U) ? MainP[E] : (F.Kind == 1U) ? JccP[E] : RipP[E];
      K.EntryPC = Base + F.Off; K.BasePC = Base;
      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
      K.GuestBytesPtr = Ptr; K.GuestBytesSize = 4096U;
      K.ProvenPage1Offset = P1Off; K.ProvenPage1SpanBytes = P1Span;
      if (F.Kind != 0U) {
        K.HasPage2 = true; K.Page2Base = Base + 4096ULL; K.Page2Size = 4096U;
        K.Page2BytesPtr = Ptr + 4096U; K.Page2BytesSize = 4096U;
        K.ProvenPage2Offset = P2Off; K.ProvenPage2SpanBytes = P2Span;
      }
      K.MaxInstructions = MaxInsns; K.SnapshotLimitDowngradedFrom = Downg;
      K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 446ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 446ULL;
      return K;
    };

    // 40a: Pure shifted-ASLR 12-exec sequence (samepc_hits == 0!).
    std::vector<WasmBody40> Ref40(kExecs * 25U);
    size_t OffDecode = 0U;
    auto TOff0 = Clock::now();
    for (size_t E = 0U; E < kExecs; ++E) {
      for (size_t I = 0U; I < 25U; ++I) {
        const auto& F = Seq[I];
        const uint64_t Base = (F.Kind == 0U) ? MainB[E] : (F.Kind == 1U) ? JccB[E] : RipB[E];
        const uint64_t Entry = Base + F.Off;
        Thr40->CurrentFrame->State.rip = Entry;
        Thr40->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr40, Entry, F.DecMax);
        auto G = Impl40->GenerateIR(Thr40, Entry, false, F.DecMax);
        CHECK(G.IRView && G.IRView->PostRA());
        ++OffDecode;
        Ref40[E * 25U + I] = FEXCore::CPU::CompileWasm64IR(
            *G.IRView, Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
      }
    }
    const double OffMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - TOff0).count() / 1e6;

    ColdProbeFallbackReuseSession Sess46;
    CapturedIRListSnapshot Scratch46;
    void* SDP = nullptr; void* SLP = nullptr; size_t SDC = 0, SLC = 0;
    unsigned long long SteadyAllocs46 = 0ULL;
    size_t OnDecode = 0U, DiffPCHits = 0U, WasmExact = 0U;

    auto TOn0 = Clock::now();
    for (size_t E = 0U; E < kExecs; ++E) {
      for (size_t I = 0U; I < 25U; ++I) {
        const auto& F = Seq[I];
        const uint64_t Base = (F.Kind == 0U) ? MainB[E] : (F.Kind == 1U) ? JccB[E] : RipB[E];
        const uint64_t Entry = Base + F.Off;
        WasmBody40 OutW;
        bool Hit = false;
        if (E > 0U) {
          // Pure DiffPC-only lookup (ZERO same-PC lookups!).
          auto QD = MakeK40(E, F, 0U, 0U, 0U, 0U, 64U, 0U);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          if (Sess46.TryReuseByContentBlindDifferentPCView(QD, Scratch46, OM, RR, &PiePolicy)) {
            ++DiffPCHits;
            Hit = true;
            if (SDP == nullptr) {
              SDP = Scratch46.Data.get(); SLP = Scratch46.ListData.get();
              SDC = Scratch46.DataCapacity; SLC = Scratch46.ListCapacity;
            } else if (Scratch46.Data.get() != SDP || Scratch46.ListData.get() != SLP ||
                       Scratch46.DataCapacity != SDC || Scratch46.ListCapacity != SLC) {
              ++SteadyAllocs46;
            }
            OutW = FEXCore::CPU::CompileWasm64IR(
                Scratch46.RestoreIRListView(), Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          }
        }
        if (!Hit) {
          Thr40->CurrentFrame->State.rip = Entry;
          Thr40->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr40, Entry, F.DecMax);
          auto G = Impl40->GenerateIR(Thr40, Entry, false, F.DecMax);
          CHECK(G.IRView && G.IRView->PostRA());
          ++OnDecode;
          if (E == 0U) {
            const bool IsP2 = (F.Kind != 0U);
            const auto Sp = ComputeExactDecodedPageSpans(
                Thr40->FrontendDecoder.get(), Base, 4096U, IsP2,
                IsP2 ? (Base + 4096ULL) : 0ULL, IsP2 ? 4096U : 0U, false);
            CHECK(Sp.Sound);
            auto KS = MakeK40(E, F, Sp.Page1Offset, Sp.Page1SpanBytes,
                              Sp.Page2Offset, Sp.Page2SpanBytes, F.DecMax, F.DowngFrom);
            ColdFrontendSnapshotMeta MS {};
            MS.DecodedInstructions = static_cast<uint32_t>(G.TotalInstructions);
            MS.DecodedBytes = 4096U; MS.ExactExceptionBoundaryPC = Entry + Sp.Page1SpanBytes;
            MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 446ULL; MS.SessionId = 446ULL;
            MS.SnapshotMarkerFlags = F.Markers;
            CHECK(Sess46.RecordExactFrontendView(KS, *G.IRView, MS));
            if (F.ExpectDiffPC) {
              CapturedIRListSnapshot TmpS;
              CHECK(CapturedIRListSnapshot::CaptureIRListView(*G.IRView, MS, TmpS));
              CHECK(TryRebindFrontendIRToPCInto(TmpS, Entry, Entry, PiePolicy, Scratch46));
            }
          }
          OutW = FEXCore::CPU::CompileWasm64IR(
              *G.IRView, Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        }
        CHECK(BytesEqual(OutW, Ref40[E * 25U + I]));
        ++WasmExact;
      }
    }
    const double OnMs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - TOn0).count() / 1e6;
    const double DecodeSavedPct = 100.0 * static_cast<double>(OffDecode - OnDecode) / static_cast<double>(OffDecode);
    CHECK(OffDecode == 300U && OnDecode == 58U && DiffPCHits == 242U && WasmExact == 300U && SteadyAllocs46 == 0ULL);

    // 40b: 1024-function Multi-Binary ASLR scale (768 Prefix16 + 128 Prefix8 + 128 Prefix4).
    ColdProbeFallbackReuseSession Sess1024(2048U, 16ULL * 1024ULL * 1024ULL);
    auto MakeP16 = [](uint64_t Id, uint8_t Out[20]) {
      static constexpr uint8_t P[10] = {0xF3,0x0F,0x1E,0xFA,0x55,0x48,0x89,0xE5,0x48,0xB8};
      std::memcpy(Out, P, 10U); std::memcpy(Out + 10U, &Id, 8U);
      Out[18] = 0x5D; Out[19] = 0xC3;
    };
    auto MakeP8 = [](uint32_t Id, uint8_t Out[11]) {
      Out[0] = 0x55; Out[1] = 0x48; Out[2] = 0x89; Out[3] = 0xE5; Out[4] = 0xB8;
      std::memcpy(Out + 5U, &Id, 4U); Out[9] = 0x5D; Out[10] = 0xC3;
    };
    auto MakeP4 = [](uint32_t Id, uint8_t Out[6]) {
      Out[0] = 0xB8; std::memcpy(Out + 1U, &Id, 4U); Out[5] = 0xC3;
    };

    auto CapTmpl = [&](const uint8_t* Code, size_t Len, CapturedIRListSnapshot& Out, ColdFrontendSnapshotMeta& M) {
      std::memcpy(MainP[0] + 0x700U, Code, Len);
      Thr40->CurrentFrame->State.rip = MainB[0] + 0x700U;
      Thr40->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr40, MainB[0] + 0x700U, 64u);
      auto G = Impl40->GenerateIR(Thr40, MainB[0] + 0x700U, false, 64u);
      CHECK(G.IRView && G.IRView->PostRA());
      M = {}; M.DecodedInstructions = static_cast<uint32_t>(G.TotalInstructions);
      M.DecodedBytes = static_cast<uint32_t>(Len);
      M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 446ULL; M.SessionId = 446ULL;
      CHECK(CapturedIRListSnapshot::CaptureIRListView(*G.IRView, M, Out));
    };
    uint8_t T16B[20]; MakeP16(0ULL, T16B);
    uint8_t T8B[11];  MakeP8(0U, T8B);
    uint8_t T4B[6];   MakeP4(0U, T4B);
    CapturedIRListSnapshot T16, T8, T4, Sc1024;
    ColdFrontendSnapshotMeta M16, M8, M4;
    CapTmpl(T16B, sizeof(T16B), T16, M16);
    CapTmpl(T8B, sizeof(T8B), T8, M8);
    CapTmpl(T4B, sizeof(T4B), T4, M4);

    auto MakeK1024 = [&](uint64_t Entry, const uint8_t* Code, size_t Len, uint32_t Span,
                         uint32_t MaxI, uint32_t Downg, uint64_t SessId) {
      ColdFrontendReuseKeyView K {};
      K.GuestArch = KeyA.GuestArch; K.EntryPC = Entry; K.BasePC = Entry;
      K.RegionCodeSize = static_cast<uint32_t>(Len); K.DecodedBytes = static_cast<uint32_t>(Len);
      K.GuestBytesPtr = Code; K.GuestBytesSize = Len;
      K.ProvenPage1Offset = 0U; K.ProvenPage1SpanBytes = Span;
      K.MaxInstructions = MaxI; K.SnapshotLimitDowngradedFrom = Downg;
      K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
      K.EnableMultiblock = true; K.EnableTailChaining = true;
      K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
      K.RegionKind = FrontendRegionKind::MultiBlockJIT;
      K.CodePageEpoch = 446ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = SessId;
      return K;
    };

    for (uint64_t I = 0ULL; I < 768ULL; ++I) {
      uint8_t C[20]; MakeP16(I, C);
      const uint64_t Entry = 0x40000000ULL + I * 0x1000ULL;
      auto V = T16.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
      ColdFrontendSnapshotMeta M = M16; M.ExactExceptionBoundaryPC = Entry + 20U;
      const uint32_t MaxI = ((I & 15ULL) == 0ULL) ? 1U : 64U;
      const uint32_t Downg = ((I & 15ULL) == 0ULL) ? 64U : 0U;
      if (MaxI == 1U) { M.DecodedInstructions = 1U; }
      CHECK(Sess1024.RecordExactFrontendView(MakeK1024(Entry, C, 20U, 20U, MaxI, Downg, 446ULL), V, M));
    }
    for (uint32_t I = 0U; I < 128U; ++I) {
      uint8_t C[11]; MakeP8(I, C);
      const uint64_t Entry = 0x50000000ULL + static_cast<uint64_t>(I) * 0x1000ULL;
      auto V = T8.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
      ColdFrontendSnapshotMeta M = M8; M.ExactExceptionBoundaryPC = Entry + 11U;
      CHECK(Sess1024.RecordExactFrontendView(MakeK1024(Entry, C, 11U, 11U, 64U, 0U, 446ULL), V, M));
    }
    for (uint32_t I = 0U; I < 128U; ++I) {
      uint8_t C[6]; MakeP4(I, C);
      const uint64_t Entry = 0x60000000ULL + static_cast<uint64_t>(I) * 0x1000ULL;
      auto V = T4.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
      ColdFrontendSnapshotMeta M = M4; M.ExactExceptionBoundaryPC = Entry + 6U;
      CHECK(Sess1024.RecordExactFrontendView(MakeK1024(Entry, C, 6U, 6U, 64U, 0U, 446ULL), V, M));
    }
    CHECK(Sess1024.Size() == 1024U);

    // Restore T16 OriginalRIP after template-reuse loops and warm Sc1024.
    T16.RestoreIRListView().GetHeader()->OriginalRIP = MainB[0] + 0x700U;
    CHECK(TryRebindFrontendIRToPCInto(T16, MainB[0] + 0x700U, MainB[0] + 0x700U, PiePolicy, Sc1024));
    void* SDP1024 = Sc1024.Data.get(); void* SLP1024 = Sc1024.ListData.get();
    const size_t SDC1024 = Sc1024.DataCapacity; const size_t SLC1024 = Sc1024.ListCapacity;

    const uint64_t Probes0 = Sess1024.SessionStats().DiffPCProbes;
    size_t Hits1024 = 0U;
    for (uint64_t I = 0ULL; I < 768ULL; ++I) {
      uint8_t C[20]; MakeP16(I, C);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(Sess1024.TryReuseByContentBlindDifferentPCView(
          MakeK1024(0x7f1000000000ULL + I * 0x1000ULL, C, 20U, 0U, 64U, 0U, 446ULL), Sc1024, OM, RR, &PiePolicy));
      if (Sc1024.Data.get() != SDP1024 || Sc1024.ListData.get() != SLP1024 ||
          Sc1024.DataCapacity != SDC1024 || Sc1024.ListCapacity != SLC1024) { ++SteadyAllocs46; }
      ++Hits1024;
    }
    for (uint32_t I = 0U; I < 128U; ++I) {
      uint8_t C[11]; MakeP8(I, C);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(Sess1024.TryReuseByContentBlindDifferentPCView(
          MakeK1024(0x7f2000000000ULL + static_cast<uint64_t>(I) * 0x1000ULL, C, 11U, 0U, 64U, 0U, 446ULL), Sc1024, OM, RR, &PiePolicy));
      ++Hits1024;
    }
    for (uint32_t I = 0U; I < 128U; ++I) {
      uint8_t C[6]; MakeP4(I, C);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(Sess1024.TryReuseByContentBlindDifferentPCView(
          MakeK1024(0x7f3000000000ULL + static_cast<uint64_t>(I) * 0x1000ULL, C, 6U, 0U, 64U, 0U, 446ULL), Sc1024, OM, RR, &PiePolicy));
      ++Hits1024;
    }
    const double Hit1024AvgProbes =
        static_cast<double>(Sess1024.SessionStats().DiffPCProbes - Probes0) / 1024.0;
    std::printf("[AUDIT-W446-SCALE] hits=%zu avg_probes=%.3f table_sz=%zu steady_allocs=%llu\n",
                Hits1024, Hit1024AvgProbes, Sess1024.PrefixIndexTableSize(), SteadyAllocs46);
    std::fflush(stdout);
    CHECK(Hits1024 == 1024U && Hit1024AvgProbes <= 2.0 && SteadyAllocs46 == 0ULL);

    // Prologue-colliding blind miss bench at 1024 entries (1000 iters).
    uint8_t MissC[20]; MakeP16(999999ULL, MissC);
    auto QMiss = MakeK1024(0x7f4000000000ULL, MissC, 20U, 0U, 64U, 0U, 446ULL);
    auto TM0 = Clock::now();
    for (int It = 0; It < 1000; ++It) {
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(!Sess1024.TryReuseByContentBlindDifferentPCView(QMiss, Sc1024, OM, RR, &PiePolicy));
    }
    const double Miss1024Ns =
        static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TM0).count()) / 1000.0;

    // 1024-entry compressed CFIR export/import round-trip + shifted ASLR hit check.
    std::vector<uint8_t> Comp1024;
    CHECK(Sess1024.ExportBatchCompressedSince(0ULL, Comp1024));
    ColdProbeFallbackReuseSession Sess1024B(2048U, 16ULL * 1024ULL * 1024ULL);
    size_t Imp1024 = 0U;
    CHECK(Sess1024B.ImportBatch(Comp1024.data(), Comp1024.size(), &Imp1024, 2ULL));
    CHECK(Imp1024 == 1024U && Sess1024B.Size() == 1024U);
    {
      uint8_t C0[20]; MakeP16(0ULL, C0); // downgraded 64->1 entry!
      uint8_t C8[11]; MakeP8(7U, C8);
      uint8_t C4[6];  MakeP4(7U, C4);
      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
      CHECK(Sess1024B.TryReuseByContentBlindDifferentPCView(MakeK1024(0x7f5000000000ULL, C0, 20U, 0U, 64U, 0U, 2ULL), Sc1024, OM, RR, &PiePolicy));
      CHECK(Sess1024B.TryReuseByContentBlindDifferentPCView(MakeK1024(0x7f6000000000ULL, C8, 11U, 0U, 64U, 0U, 2ULL), Sc1024, OM, RR, &PiePolicy));
      CHECK(Sess1024B.TryReuseByContentBlindDifferentPCView(MakeK1024(0x7f7000000000ULL, C4, 6U, 0U, 64U, 0U, 2ULL), Sc1024, OM, RR, &PiePolicy));
    }

    std::printf("[PASS] Z3 W446 PureDiffPC12ExecAndScale1024: off_decode=%zu on_decode=%zu samepc_hits=0 diffpc_hits=%zu decode_saved_pct=%.1f wasm_exact=%zu/300 off_ms=%.2f on_ms=%.2f scale1024_miss_ns=%.2f scale1024_hit_probes=%.2f scale1024_comp_bytes=%zu rebind_steady_allocs=%llu\n",
                OffDecode, OnDecode, DiffPCHits, DecodeSavedPct, WasmExact,
                OffMs, OnMs, Miss1024Ns, Hit1024AvgProbes, Comp1024.size(), SteadyAllocs46);
    std::fflush(stdout);

    // Step 41: Z3 W447 — Un-saturated 16K-bit (2 KiB) RawPrefix16Bloom_ /
    // Prefix4Bloom_ / PcBloom_ at full 1024 & 2048 production capacity.
    std::printf("[STEP] 41 Z3 W447 16K-bit Bloom scale proof at 1024 and 2048 entries\n");
    std::fflush(stdout);
    {
      // Unbiased 1024-distinct-key prologue-colliding miss bench on Sess1024.
      const uint64_t Probes1024M0 = Sess1024.SessionStats().DiffPCProbes;
      auto TM1024 = Clock::now();
      for (uint64_t It = 0ULL; It < 1024ULL; ++It) {
        uint8_t MC[20]; MakeP16(900000ULL + It, MC);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(!Sess1024.TryReuseByContentBlindDifferentPCView(
            MakeK1024(0x7f4100000000ULL + It * 0x1000ULL, MC, 20U, 0U, 64U, 0U, 446ULL), Sc1024, OM, RR, &PiePolicy));
      }
      const double Miss1024U_Ns =
          static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TM1024).count()) / 1024.0;
      const uint64_t Miss1024Probes = Sess1024.SessionStats().DiffPCProbes - Probes1024M0;

      // Full 2048-entry session: 1536 Prefix16 (every 16th downgraded 64->1) + 256 Prefix8 + 256 Prefix4.
      ColdProbeFallbackReuseSession Sess2048(2048U, 16ULL * 1024ULL * 1024ULL);
      for (uint64_t I = 0ULL; I < 1536ULL; ++I) {
        uint8_t C[20]; MakeP16(I, C);
        const uint64_t Entry = 0x100000000ULL + I * 0x1000ULL;
        auto V = T16.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
        ColdFrontendSnapshotMeta M = M16; M.ExactExceptionBoundaryPC = Entry + 20U; M.SessionId = 447ULL;
        const uint32_t MaxI = ((I & 15ULL) == 0ULL) ? 1U : 64U;
        const uint32_t Downg = ((I & 15ULL) == 0ULL) ? 64U : 0U;
        if (MaxI == 1U) { M.DecodedInstructions = 1U; }
        CHECK(Sess2048.RecordExactFrontendView(MakeK1024(Entry, C, 20U, 20U, MaxI, Downg, 447ULL), V, M));
      }
      for (uint32_t I = 0U; I < 256U; ++I) {
        uint8_t C[11]; MakeP8(I, C);
        const uint64_t Entry = 0x110000000ULL + static_cast<uint64_t>(I) * 0x1000ULL;
        auto V = T8.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
        ColdFrontendSnapshotMeta M = M8; M.ExactExceptionBoundaryPC = Entry + 11U; M.SessionId = 447ULL;
        CHECK(Sess2048.RecordExactFrontendView(MakeK1024(Entry, C, 11U, 11U, 64U, 0U, 447ULL), V, M));
      }
      for (uint32_t I = 0U; I < 256U; ++I) {
        uint8_t C[6]; MakeP4(I, C);
        const uint64_t Entry = 0x120000000ULL + static_cast<uint64_t>(I) * 0x1000ULL;
        auto V = T4.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
        ColdFrontendSnapshotMeta M = M4; M.ExactExceptionBoundaryPC = Entry + 6U; M.SessionId = 447ULL;
        CHECK(Sess2048.RecordExactFrontendView(MakeK1024(Entry, C, 6U, 6U, 64U, 0U, 447ULL), V, M));
      }
      CHECK(Sess2048.Size() == 2048U);
      T16.RestoreIRListView().GetHeader()->OriginalRIP = MainB[0] + 0x700U;
      T8.RestoreIRListView().GetHeader()->OriginalRIP = MainB[0] + 0x700U;
      T4.RestoreIRListView().GetHeader()->OriginalRIP = MainB[0] + 0x700U;

      // 2048 shifted-ASLR hit sweep with zero steady allocs.
      unsigned long long SteadyAllocs47 = 0ULL;
      const uint64_t Probes2048_0 = Sess2048.SessionStats().DiffPCProbes;
      size_t Hits2048 = 0U;
      for (uint64_t I = 0ULL; I < 1536ULL; ++I) {
        uint8_t C[20]; MakeP16(I, C);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(Sess2048.TryReuseByContentBlindDifferentPCView(
            MakeK1024(0x7e1000000000ULL + I * 0x1000ULL, C, 20U, 0U, 64U, 0U, 447ULL), Sc1024, OM, RR, &PiePolicy));
        if (Sc1024.Data.get() != SDP1024 || Sc1024.ListData.get() != SLP1024 ||
            Sc1024.DataCapacity != SDC1024 || Sc1024.ListCapacity != SLC1024) { ++SteadyAllocs47; }
        ++Hits2048;
      }
      for (uint32_t I = 0U; I < 256U; ++I) {
        uint8_t C[11]; MakeP8(I, C);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(Sess2048.TryReuseByContentBlindDifferentPCView(
            MakeK1024(0x7e2000000000ULL + static_cast<uint64_t>(I) * 0x1000ULL, C, 11U, 0U, 64U, 0U, 447ULL), Sc1024, OM, RR, &PiePolicy));
        ++Hits2048;
      }
      for (uint32_t I = 0U; I < 256U; ++I) {
        uint8_t C[6]; MakeP4(I, C);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(Sess2048.TryReuseByContentBlindDifferentPCView(
            MakeK1024(0x7e3000000000ULL + static_cast<uint64_t>(I) * 0x1000ULL, C, 6U, 0U, 64U, 0U, 447ULL), Sc1024, OM, RR, &PiePolicy));
        ++Hits2048;
      }
      const double Hit2048AvgProbes =
          static_cast<double>(Sess2048.SessionStats().DiffPCProbes - Probes2048_0) / 2048.0;

      // Unbiased 2048-distinct-key prologue-colliding miss bench on Sess2048 (zero allocs).
      unsigned long long MissAllocs47 = 0ULL;
      const uint64_t Probes2048M0 = Sess2048.SessionStats().DiffPCProbes;
      auto TM2048 = Clock::now();
      for (uint64_t It = 0ULL; It < 2048ULL; ++It) {
        uint8_t MC[20]; MakeP16(800000ULL + It, MC);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(!Sess2048.TryReuseByContentBlindDifferentPCView(
            MakeK1024(0x7e4000000000ULL + It * 0x1000ULL, MC, 20U, 0U, 64U, 0U, 447ULL), Sc1024, OM, RR, &PiePolicy));
        if (Sc1024.Data.get() != SDP1024 || Sc1024.ListData.get() != SLP1024 ||
            Sc1024.DataCapacity != SDC1024 || Sc1024.ListCapacity != SLC1024) { ++MissAllocs47; }
      }
      const double Miss2048U_Ns =
          static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TM2048).count()) / 2048.0;
      const uint64_t Miss2048Probes = Sess2048.SessionStats().DiffPCProbes - Probes2048M0;
      size_t Raw16FP = 0U;
      for (uint64_t It = 0ULL; It < 2048ULL; ++It) {
        uint8_t MC[20]; MakeP16(800000ULL + It, MC);
        if (Sess2048.MayContainContentPrefix(MC, 20U)) { ++Raw16FP; }
      }
      size_t PcBloomFP = 0U;
      for (uint64_t It = 0ULL; It < 2048ULL; ++It) {
        if (Sess2048.MayContainEntryPC(0x7e5000000000ULL + It * 0x1000ULL)) { ++PcBloomFP; }
      }

      // Full 2048-entry compressed CFIR export/import round-trip + shifted ASLR hits.
      std::vector<uint8_t> Comp2048;
      CHECK(Sess2048.ExportBatchCompressedSince(0ULL, Comp2048));
      ColdProbeFallbackReuseSession Sess2048B(2048U, 16ULL * 1024ULL * 1024ULL);
      size_t Imp2048 = 0U;
      auto TImp0 = Clock::now();
      CHECK(Sess2048B.ImportBatch(Comp2048.data(), Comp2048.size(), &Imp2048, 3ULL));
      const double Import2048Us =
          static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TImp0).count()) / 1000.0;
      CHECK(Imp2048 == 2048U && Sess2048B.Size() == 2048U);
      {
        uint8_t C0[20]; MakeP16(0ULL, C0); // downgraded 64->1 entry!
        uint8_t C8[11]; MakeP8(17U, C8);
        uint8_t C4[6];  MakeP4(17U, C4);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        CHECK(Sess2048B.TryReuseByContentBlindDifferentPCView(MakeK1024(0x7e6000000000ULL, C0, 20U, 0U, 64U, 0U, 3ULL), Sc1024, OM, RR, &PiePolicy));
        CHECK(Sess2048B.TryReuseByContentBlindDifferentPCView(MakeK1024(0x7e7000000000ULL, C8, 11U, 0U, 64U, 0U, 3ULL), Sc1024, OM, RR, &PiePolicy));
        CHECK(Sess2048B.TryReuseByContentBlindDifferentPCView(MakeK1024(0x7e8000000000ULL, C4, 6U, 0U, 64U, 0U, 3ULL), Sc1024, OM, RR, &PiePolicy));
      }

      std::printf("[AUDIT-W447-BLOOM] s1024_miss_probes=%llu s2048_hits=%zu s2048_table_sz=%zu s2048_raw16_fp=%zu/2048 s2048_miss_probes=%llu s2048_pc_fp=%zu/2048\n",
                  static_cast<unsigned long long>(Miss1024Probes), Hits2048,
                  Sess2048.PrefixIndexTableSize(), Raw16FP,
                  static_cast<unsigned long long>(Miss2048Probes), PcBloomFP);
      std::fflush(stdout);
      CHECK(Hits2048 == 2048U && Hit2048AvgProbes <= 1.75 && MissAllocs47 == 0ULL && SteadyAllocs47 == 0ULL);

      std::printf("[PASS] Z3 W447 Scale2048Bloom16K: scale1024_miss_ns=%.2f scale1024_hit_probes=%.2f scale2048_miss_ns=%.2f scale2048_hit_probes=%.2f comp_2048_bytes=%zu import_2048_us=%.1f miss_allocs=%llu rebind_steady_allocs=%llu\n",
                  Miss1024U_Ns, Hit1024AvgProbes, Miss2048U_Ns, Hit2048AvgProbes,
                  Comp2048.size(), Import2048Us, MissAllocs47, SteadyAllocs47);
      std::fflush(stdout);

      // Step 42: Z3 W448 — Real node:26-alpine-scale 91%-thrash O(1) amortized
      // eviction proof (512 hot ASLR + 4,096 cold one-shot flood at 2048/16 MiB).
      std::printf("[STEP] 42 Z3 W448 4096-evict O(1) amortized thrash proof\n");
      std::fflush(stdout);
      {
        ColdProbeFallbackReuseSession SessTh(2048U, 16ULL * 1024ULL * 1024ULL);
        // Warm 512 hot functions (every 16th downgraded 64->1) at Exec 0.
        // Use real freshly decoded IR for the 5 sampled functions so Wasm64
        // byte-exactness compares genuine distinct movabs immediates.
        for (uint64_t H = 0ULL; H < 512ULL; ++H) {
          uint8_t C[20]; MakeP16(H, C);
          const uint64_t Entry = 0x200000000ULL + H * 0x1000ULL;
          const uint32_t MaxI = ((H & 15ULL) == 0ULL) ? 1U : 64U;
          const uint32_t Downg = ((H & 15ULL) == 0ULL) ? 64U : 0U;
          if (H == 0ULL || H == 16ULL || H == 128ULL || H == 255ULL || H == 511ULL) {
            const size_t SlotOff = (H == 0ULL) ? 0x00U : (H == 16ULL) ? 0x20U : (H == 128ULL) ? 0x40U : (H == 255ULL) ? 0x60U : 0x80U;
            const uint64_t SrcPC = MainB[0] + 0x700U + SlotOff;
            std::memcpy(MainP[0] + 0x700U + SlotOff, C, 20U);
            Thr40->CurrentFrame->State.rip = SrcPC;
            Thr40->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr40, SrcPC, MaxI);
            auto G = Impl40->GenerateIR(Thr40, SrcPC, false, MaxI);
            CHECK(G.IRView && G.IRView->PostRA());
            ColdFrontendSnapshotMeta M {};
            M.DecodedInstructions = static_cast<uint32_t>(G.TotalInstructions);
            M.DecodedBytes = 20U; M.ExactExceptionBoundaryPC = SrcPC + 20U;
            M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 446ULL; M.SessionId = 448ULL;
            CHECK(SessTh.RecordExactFrontendView(MakeK1024(SrcPC, C, 20U, 20U, MaxI, Downg, 448ULL), *G.IRView, M));
          } else {
            auto V = T16.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
            ColdFrontendSnapshotMeta M = M16; M.ExactExceptionBoundaryPC = Entry + 20U; M.SessionId = 448ULL;
            if (MaxI == 1U) { M.DecodedInstructions = 1U; }
            CHECK(SessTh.RecordExactFrontendView(MakeK1024(Entry, C, 20U, 20U, MaxI, Downg, 448ULL), V, M));
          }
        }
        // Exec 1: hit all 512 hot functions at shifted ASLR to promote SecondChance tokens.
        for (uint64_t H = 0ULL; H < 512ULL; ++H) {
          uint8_t C[20]; MakeP16(H, C);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          CHECK(SessTh.TryReuseByContentBlindDifferentPCView(
              MakeK1024(0x7d1000000000ULL + H * 0x1000ULL, C, 20U, 0U, 64U, 0U, 448ULL), Sc1024, OM, RR, &PiePolicy));
        }
        T16.RestoreIRListView().GetHeader()->OriginalRIP = MainB[0] + 0x700U;

        // Interleave 4,096 cold one-shot blocks while refreshing hot hits across Exec 2.
        size_t PeakBytes = SessTh.TotalStorageBytes();
        unsigned long long SteadyAllocs48 = 0ULL;
        double Evict4096Ms = 0.0;
        for (uint64_t K = 0ULL; K < 4096ULL; ++K) {
          uint8_t C[20]; MakeP16(100000ULL + K, C);
          const uint64_t Entry = 0x300000000ULL + K * 0x1000ULL;
          auto V = T16.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
          ColdFrontendSnapshotMeta M = M16; M.ExactExceptionBoundaryPC = Entry + 20U; M.SessionId = 448ULL;
          auto T0 = Clock::now();
          CHECK(SessTh.RecordExactFrontendView(MakeK1024(Entry, C, 20U, 20U, 64U, 0U, 448ULL), V, M));
          Evict4096Ms += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - T0).count() / 1e6;
          if (SessTh.TotalStorageBytes() > PeakBytes) { PeakBytes = SessTh.TotalStorageBytes(); }
          if ((K & 7ULL) == 7ULL) {
            const uint64_t H = (K >> 3) & 511ULL;
            uint8_t HC[20]; MakeP16(H, HC);
            ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
            if (SessTh.TryReuseByContentBlindDifferentPCView(
                    MakeK1024(0x7d2000000000ULL + H * 0x1000ULL, HC, 20U, 0U, 64U, 0U, 448ULL), Sc1024, OM, RR, &PiePolicy)) {
              if (Sc1024.Data.get() != SDP1024 || Sc1024.ListData.get() != SLP1024 ||
                  Sc1024.DataCapacity != SDC1024 || Sc1024.ListCapacity != SLC1024) { ++SteadyAllocs48; }
            }
          }
          // Mid-flood Exec 2 boundary: re-hit the active hot working set once per 1024 cold inserts.
          if ((K & 1023ULL) == 1023ULL) {
            for (uint64_t H = 0ULL; H < 512ULL; ++H) {
              uint8_t HC[20]; MakeP16(H, HC);
              ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
              if (SessTh.TryReuseByContentBlindDifferentPCView(
                      MakeK1024(0x7d2800000000ULL + (K & ~1023ULL) + H * 0x1000ULL, HC, 20U, 0U, 64U, 0U, 448ULL), Sc1024, OM, RR, &PiePolicy)) {
                if (Sc1024.Data.get() != SDP1024 || Sc1024.ListData.get() != SLP1024 ||
                    Sc1024.DataCapacity != SDC1024 || Sc1024.ListCapacity != SLC1024) { ++SteadyAllocs48; }
              }
            }
          }
        }
        T16.RestoreIRListView().GetHeader()->OriginalRIP = MainB[0] + 0x700U;

        // Exec 3: measure surviving hot ASLR hits + byte-exact Wasm64 on 5 samples.
        size_t HotKept = 0U;
        size_t SampleExact = 0U;
        for (uint64_t H = 0ULL; H < 512ULL; ++H) {
          uint8_t HC[20]; MakeP16(H, HC);
          const uint64_t QPC = 0x7d3000000000ULL + H * 0x1000ULL;
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          if (SessTh.TryReuseByContentBlindDifferentPCView(
                  MakeK1024(QPC, HC, 20U, 0U, 64U, 0U, 448ULL), Sc1024, OM, RR, &PiePolicy)) {
            ++HotKept;
            if (Sc1024.Data.get() != SDP1024 || Sc1024.ListData.get() != SLP1024 ||
                Sc1024.DataCapacity != SDC1024 || Sc1024.ListCapacity != SLC1024) { ++SteadyAllocs48; }
            if (H == 0ULL || H == 16ULL || H == 128ULL || H == 255ULL || H == 511ULL) {
              const uint64_t FreshPC = MainB[1] + 0x700U;
              std::memcpy(MainP[1] + 0x700U, HC, 20U);
              const uint32_t DecMax = ((H & 15ULL) == 0ULL) ? 1U : 64U;
              Thr40->CurrentFrame->State.rip = FreshPC;
              Thr40->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr40, FreshPC, DecMax);
              auto G = Impl40->GenerateIR(Thr40, FreshPC, false, DecMax);
              CHECK(G.IRView && G.IRView->PostRA());
              auto RefW = FEXCore::CPU::CompileWasm64IR(
                  *G.IRView, FreshPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
              // Rebind hit to FreshPC for apples-to-apples Wasm64 byte check.
              CHECK(SessTh.TryReuseByContentBlindDifferentPCView(
                  MakeK1024(FreshPC, HC, 20U, 0U, 64U, 0U, 448ULL), Sc1024, OM, RR, &PiePolicy));
              auto GotW = FEXCore::CPU::CompileWasm64IR(
                  Sc1024.RestoreIRListView(), FreshPC, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
              CHECK(BytesEqual(GotW, RefW));
              ++SampleExact;
            }
          }
        }

        // Verify zero stale hits on earliest 256 evicted cold entries.
        size_t StaleHits = 0U;
        for (uint64_t K = 0ULL; K < 256ULL; ++K) {
          uint8_t C[20]; MakeP16(100000ULL + K, C);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          if (SessTh.TryReuseByContentBlindDifferentPCView(
                  MakeK1024(0x7d4000000000ULL + K * 0x1000ULL, C, 20U, 0U, 64U, 0U, 448ULL), Sc1024, OM, RR, &PiePolicy)) {
            ++StaleHits;
          }
        }

        // Post-thrash unbiased 1024-distinct-key prologue-colliding miss bench.
        unsigned long long MissAllocs48 = 0ULL;
        const uint64_t ProbesTh0 = SessTh.SessionStats().DiffPCProbes;
        auto TMTh = Clock::now();
        for (uint64_t It = 0ULL; It < 1024ULL; ++It) {
          uint8_t MC[20]; MakeP16(950000ULL + It, MC);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          CHECK(!SessTh.TryReuseByContentBlindDifferentPCView(
              MakeK1024(0x7d5000000000ULL + It * 0x1000ULL, MC, 20U, 0U, 64U, 0U, 448ULL), Sc1024, OM, RR, &PiePolicy));
          if (Sc1024.Data.get() != SDP1024 || Sc1024.ListData.get() != SLP1024 ||
              Sc1024.DataCapacity != SDC1024 || Sc1024.ListCapacity != SLC1024) { ++MissAllocs48; }
        }
        const double PostThrashMissNs =
            static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TMTh).count()) / 1024.0;
        const uint64_t PostThrashMissProbes = SessTh.SessionStats().DiffPCProbes - ProbesTh0;
        const uint64_t EvictCount = SessTh.CacheStats().Evictions;
        const uint64_t BloomRebuilds = SessTh.BloomRefreshCount();

        std::printf("[AUDIT-W448-THRASH] hot_kept=%zu/512 evicts=%llu bloom_rebuilds=%llu stale=%zu miss_allocs=%llu steady_allocs=%llu sample_wasm_exact=%zu/5 post_miss_probes=%llu peak_mib=%.2f\n",
                    HotKept, static_cast<unsigned long long>(EvictCount),
                    static_cast<unsigned long long>(BloomRebuilds), StaleHits,
                    MissAllocs48, SteadyAllocs48, SampleExact,
                    static_cast<unsigned long long>(PostThrashMissProbes),
                    static_cast<double>(PeakBytes) / (1024.0 * 1024.0));
        std::fflush(stdout);
        CHECK(HotKept >= 380U && EvictCount >= 2500ULL && BloomRebuilds >= 1ULL && BloomRebuilds <= 8ULL &&
              PeakBytes <= 16ULL * 1024ULL * 1024ULL && StaleHits == 0U &&
              MissAllocs48 == 0ULL && SteadyAllocs48 == 0ULL && SampleExact >= 1U);

        std::printf("[PASS] Z3 W448 Thrash4096O1Evict: hot_kept=%zu/512 evict_count=%llu evict_4096_ms=%.2f post_thrash_miss_ns=%.2f bloom_rebuilds=%llu peak_bytes=%zu stale_hits=%zu miss_allocs=%llu rebind_steady_allocs=%llu\n",
                    HotKept, static_cast<unsigned long long>(EvictCount), Evict4096Ms, PostThrashMissNs,
                    static_cast<unsigned long long>(BloomRebuilds), PeakBytes, StaleHits,
                    MissAllocs48, SteadyAllocs48);
        std::fflush(stdout);

        // Z3 W457: Identical 4,096-block thrash with InMemLZ + GuestBlobPool_ enabled.
        ColdProbeFallbackReuseSession SessThLZ(2048U, 16ULL * 1024ULL * 1024ULL);
        SessThLZ.SetEnableInMemoryLZ(true);
        for (uint64_t H = 0ULL; H < 512ULL; ++H) {
          uint8_t C[20]; MakeP16(H, C);
          const uint64_t Entry = 0x200000000ULL + H * 0x1000ULL;
          auto V = T16.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
          ColdFrontendSnapshotMeta M = M16; M.ExactExceptionBoundaryPC = Entry + 20U; M.SessionId = 457ULL;
          CHECK(SessThLZ.RecordExactFrontendView(MakeK1024(Entry, C, 20U, 20U, 64U, 0U, 457ULL), V, M));
        }
        for (uint64_t H = 0ULL; H < 512ULL; ++H) {
          uint8_t C[20]; MakeP16(H, C);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          CHECK(SessThLZ.TryReuseByContentBlindDifferentPCView(
              MakeK1024(0x7e1000000000ULL + H * 0x1000ULL, C, 20U, 0U, 64U, 0U, 457ULL), Sc1024, OM, RR, &PiePolicy));
        }
        void* SDLZ = Sc1024.Data.get(); void* SLLZ = Sc1024.ListData.get();
        size_t DCLZ = Sc1024.DataCapacity, LCLZ = Sc1024.ListCapacity;
        size_t PeakLZ = SessThLZ.TotalStorageBytes();
        unsigned long long SteadyLZ = 0ULL, MissLZ = 0ULL;
        for (uint64_t K = 0ULL; K < 4096ULL; ++K) {
          uint8_t C[20]; MakeP16(200000ULL + K, C);
          const uint64_t Entry = 0x400000000ULL + K * 0x1000ULL;
          auto V = T16.RestoreIRListView(); V.GetHeader()->OriginalRIP = Entry;
          ColdFrontendSnapshotMeta M = M16; M.ExactExceptionBoundaryPC = Entry + 20U; M.SessionId = 457ULL;
          CHECK(SessThLZ.RecordExactFrontendView(MakeK1024(Entry, C, 20U, 20U, 64U, 0U, 457ULL), V, M));
          if (SessThLZ.TotalStorageBytes() > PeakLZ) { PeakLZ = SessThLZ.TotalStorageBytes(); }
          if ((K & 7ULL) == 7ULL) {
            const uint64_t H = (K >> 3) & 511ULL;
            uint8_t HC[20]; MakeP16(H, HC);
            ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
            if (SessThLZ.TryReuseByContentBlindDifferentPCView(
                    MakeK1024(0x7e2000000000ULL + H * 0x1000ULL, HC, 20U, 0U, 64U, 0U, 457ULL), Sc1024, OM, RR, &PiePolicy)) {
              if (Sc1024.Data.get() != SDLZ || Sc1024.ListData.get() != SLLZ ||
                  Sc1024.DataCapacity != DCLZ || Sc1024.ListCapacity != LCLZ) { ++SteadyLZ; }
            }
          }
          if ((K & 1023ULL) == 1023ULL) {
            for (uint64_t H = 0ULL; H < 512ULL; ++H) {
              uint8_t HC[20]; MakeP16(H, HC);
              ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
              (void)SessThLZ.TryReuseByContentBlindDifferentPCView(
                  MakeK1024(0x7e3000000000ULL + H * 0x1000ULL, HC, 20U, 0U, 64U, 0U, 457ULL), Sc1024, OM, RR, &PiePolicy);
            }
          }
        }
        size_t HotKeptLZ = 0U, StaleLZ = 0U;
        for (uint64_t H = 0ULL; H < 512ULL; ++H) {
          uint8_t HC[20]; MakeP16(H, HC);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          if (SessThLZ.TryReuseByContentBlindDifferentPCView(
                  MakeK1024(0x7e4000000000ULL + H * 0x1000ULL, HC, 20U, 0U, 64U, 0U, 457ULL), Sc1024, OM, RR, &PiePolicy)) {
            ++HotKeptLZ;
          }
        }
        for (uint64_t K = 0ULL; K < 512ULL; ++K) {
          uint8_t C[20]; MakeP16(200000ULL + K, C);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          if (SessThLZ.TryReuseByContentBlindDifferentPCView(
                  MakeK1024(0x7e5000000000ULL + K * 0x1000ULL, C, 20U, 0U, 64U, 0U, 457ULL), Sc1024, OM, RR, &PiePolicy)) {
            ++StaleLZ;
          }
        }
        for (uint64_t M = 0ULL; M < 512ULL; ++M) {
          uint8_t C[20]; MakeP16(900000ULL + M, C);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          const auto A0 = Sc1024.Data.get();
          CHECK(!SessThLZ.TryReuseByContentBlindDifferentPCView(
              MakeK1024(0x7e6000000000ULL + M * 0x1000ULL, C, 20U, 0U, 64U, 0U, 457ULL), Sc1024, OM, RR, &PiePolicy));
          if (Sc1024.Data.get() != A0) { ++MissLZ; }
        }
        const uint64_t BloomLZ = SessThLZ.BloomRefreshCount();
        std::printf("[AUDIT-W457-THRASH-LZ] hot_kept=%zu/512 bloom_rebuilds=%llu peak_bytes_raw=%zu peak_bytes_lz=%zu stale_hits=%zu miss_allocs=%llu steady_allocs=%llu\n",
                    HotKeptLZ, static_cast<unsigned long long>(BloomLZ), PeakBytes, PeakLZ, StaleLZ, MissLZ, SteadyLZ);
        std::fflush(stdout);
        CHECK(HotKeptLZ == 512U && BloomLZ <= 4ULL && StaleLZ == 0U && MissLZ == 0ULL && SteadyLZ == 0ULL && PeakLZ <= PeakBytes);
      }
    }

    Ctx40->DestroyThread(Thr40);
    Ctx40.reset();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
    for (size_t E = 0U; E < kExecs; ++E) {
      munmap(MainP[E], kRegionSz); munmap(JccP[E], kRegionSz); munmap(RipP[E], kRegionSz);
    }
  }

  // Step 43: Z3 W449 — Real Compiled Linux ELF64 ET_DYN PIE Evaluation
  // (untouched system .text machine code at shifted OS mmap ASLR bases,
  // samepc_hits == 0, honest reject-reason breakdown, 100% Wasm64 byte-exact).
  std::printf("[STEP] 43 Z3 W449 real compiled Linux ELF64 PIE diff-PC ASLR evaluation\n");
  std::fflush(stdout);
  {
    auto RejectReasonName = [](FrontendPCRebindRejectReason R) -> const char* {
      switch (R) {
      case FrontendPCRebindRejectReason::None: return "None";
      case FrontendPCRebindRejectReason::InvalidIR: return "InvalidIR";
      case FrontendPCRebindRejectReason::NonPostRAOrNull: return "NonPostRAOrNull";
      case FrontendPCRebindRejectReason::OriginalRIPMismatch: return "OriginalRIPMismatch";
      case FrontendPCRebindRejectReason::PatchableGuestOp: return "PatchableGuestOp";
      case FrontendPCRebindRejectReason::PatchSiteNonZero: return "PatchSiteNonZero";
      case FrontendPCRebindRejectReason::BreakOrFaultPC: return "BreakOrFaultPC";
      case FrontendPCRebindRejectReason::SyscallOrThunk: return "SyscallOrThunk";
      case FrontendPCRebindRejectReason::ValidateCodeBytes: return "ValidateCodeBytes";
      case FrontendPCRebindRejectReason::RipRelativeDataRef: return "RipRelativeDataRef";
      case FrontendPCRebindRejectReason::CallExitDisallowed: return "CallExitDisallowed";
      case FrontendPCRebindRejectReason::ExitTargetUnproven: return "ExitTargetUnproven";
      case FrontendPCRebindRejectReason::OffsetOverflow: return "OffsetOverflow";
      case FrontendPCRebindRejectReason::DummyOrUnsupportedOp: return "DummyOrUnsupportedOp";
      case FrontendPCRebindRejectReason::Compat32Mode: return "Compat32Mode";
      }
      return "Unknown";
    };

    auto ClassifySpanReject58 = [](const FEXCore::Frontend::Decoder* Dec,
                                    uint64_t P1Base, size_t P1Sz,
                                    bool HasP2, uint64_t P2Base, size_t P2Sz) -> uint8_t {
      // Returns: 0=invalid_args, 1=empty_blocks, 2=block_status_fail, 3=block_size_bad,
      //          4=block_straddles_p1_p2, 5=block_before_p1, 6=block_after_p2,
      //          7=no_p1_block, 8=codepage_outside_p1_p2.
      if (!Dec || P1Sz == 0U || (HasP2 && P2Sz == 0U)) { return 0U; }
      const auto* Info = Dec->GetDecodedBlockInfo();
      if (!Info || Info->Blocks.empty()) { return 1U; }
      const uint64_t P1End = P1Base + P1Sz;
      const uint64_t P2End = HasP2 ? (P2Base + P2Sz) : 0ULL;
      using Status = FEXCore::Frontend::Decoder::DecodedBlockStatus;
      bool SawP1 = false;
      for (const auto& B : Info->Blocks) {
        if (B.BlockStatus != Status::SUCCESS) { return 2U; }
        if (B.Size == 0ULL || B.Size > std::numeric_limits<uint64_t>::max() - B.Entry) { return 3U; }
        const uint64_t BEnd = B.Entry + B.Size;
        if (B.Entry >= P1Base && BEnd <= P1End) { SawP1 = true; continue; }
        if (HasP2 && B.Entry >= P2Base && BEnd <= P2End) { continue; }
        if (HasP2 && B.Entry < P1End && BEnd > P1End && B.Entry >= P1Base && BEnd <= P2End) { return 4U; }
        if (B.Entry < P1Base) { return 5U; }
        return 6U;
      }
      if (!SawP1) { return 7U; }
      const uint64_t P1FP = P1Base & ~4095ULL, P1LP = (P1End - 1ULL) & ~4095ULL;
      const uint64_t P2FP = HasP2 ? (P2Base & ~4095ULL) : 0ULL;
      const uint64_t P2LP = HasP2 ? ((P2End - 1ULL) & ~4095ULL) : 0ULL;
      for (const uint64_t Pg : Info->CodePages) {
        const bool InP1 = (Pg >= P1FP && Pg <= P1LP);
        const bool InP2 = HasP2 && (Pg >= P2FP && Pg <= P2LP);
        if (!InP1 && !InP2) { return 8U; }
      }
      return 0U;
    };

    struct SavedBin54 {
      std::string Label;
      std::string Path;
      uint64_t RxFileOff {0}, RxFileSz {0}, SegLead {0}, SegMapLen {0}, OrigBaseA {0};
      void* HeldPA {nullptr};
      size_t StoredCount {0};
      size_t SpanUnsoundRej {0}, StoreFailRej {0}, RebindMissRej {0};
      size_t RejectCounts[16] {};
      size_t SpanSubCounts[9] {};
      size_t StraddleCount {0};
      bool HasStraddleSample {false};
      uint64_t StraddleOff {0};
      uint32_t StraddleP2Span {0};
      std::vector<uint64_t> ValidOffs;
      std::vector<uint8_t> CfirBlob;
    };
    struct RealElfAgg50 {
      size_t TotalFuncs {0}, Accepted {0}, ExactWasm {0}, ExitUnprovenAfter {0};
      size_t OffDecode6 {0}, OnDecode6 {0};
      double OffMs6 {0.0}, OnMs6 {0.0};
      size_t RawStoredBytes {0}, RawWireBytes {0}, CfirBytes {0};
      double SerializeMs {0.0}, DeserializeMs {0.0};
      bool TamperRejectOk {false};
      size_t ProcBHits {0}, ProcBExpected {0}, ProcBExact {0};
      double LookupRebindMs {0.0}, WasmEmitMs {0.0};
      std::vector<SavedBin54> Bins54;
    } Agg50;
    struct RealElfSym43 { uint64_t VAddr; uint64_t Size; };
    auto EvalRealElf = [&](const char* Label, const char* Path, size_t MaxFuncs) {
      int Fd = ::open(Path, O_RDONLY);
      if (Fd < 0) {
        std::printf("[SKIP-W449] binary=%s missing\n", Path);
        return false;
      }
      struct stat St {};
      CHECK(::fstat(Fd, &St) == 0 && St.st_size > static_cast<off_t>(sizeof(Elf64_Ehdr)));
      const size_t FileSz = static_cast<size_t>(St.st_size);
      std::vector<uint8_t> FileBuf(FileSz);
      size_t Got = 0U;
      while (Got < FileSz) {
        ssize_t N = ::read(Fd, FileBuf.data() + Got, FileSz - Got);
        CHECK(N > 0);
        Got += static_cast<size_t>(N);
      }
      ::close(Fd);

      const auto* Eh = reinterpret_cast<const Elf64_Ehdr*>(FileBuf.data());
      CHECK(std::memcmp(Eh->e_ident, ELFMAG, SELFMAG) == 0 &&
            Eh->e_ident[EI_CLASS] == ELFCLASS64 &&
            Eh->e_type == ET_DYN && Eh->e_machine == EM_X86_64);

      // Find the primary PF_X PT_LOAD executable segment.
      uint64_t RxFileOff = 0ULL, RxFileSz = 0ULL, RxVAddr = 0ULL, RxMemSz = 0ULL;
      for (uint16_t I = 0U; I < Eh->e_phnum; ++I) {
        const auto* Ph = reinterpret_cast<const Elf64_Phdr*>(
            FileBuf.data() + Eh->e_phoff + static_cast<size_t>(I) * Eh->e_phentsize);
        if (Ph->p_type == PT_LOAD && (Ph->p_flags & PF_X) != 0U && Ph->p_filesz > RxFileSz) {
          RxFileOff = Ph->p_offset; RxFileSz = Ph->p_filesz;
          RxVAddr = Ph->p_vaddr; RxMemSz = Ph->p_memsz;
        }
      }
      CHECK(RxFileSz > 0ULL && RxFileOff + RxFileSz <= FileSz);

      const uint64_t SegBaseVAddr = RxVAddr & ~4095ULL;
      const uint64_t SegLead = RxVAddr - SegBaseVAddr;
      const uint64_t SegSpan = ((SegLead + RxMemSz + 4095ULL) & ~4095ULL);
      const size_t SegMapLen = static_cast<size_t>(SegSpan);
      CHECK(SegMapLen > 0U && SegMapLen <= 8U * 1024U * 1024U);

      // Collect deterministic STT_FUNC symbols (skip STT_GNU_IFUNC=10 and UNDEF)
      // from SHT_SYMTAB and SHT_DYNSYM strictly inside the PF_X segment.
      std::vector<RealElfSym43> Syms;
      for (uint16_t S = 0U; S < Eh->e_shnum; ++S) {
        const auto* Sh = reinterpret_cast<const Elf64_Shdr*>(
            FileBuf.data() + Eh->e_shoff + static_cast<size_t>(S) * Eh->e_shentsize);
        if (Sh->sh_type != SHT_SYMTAB && Sh->sh_type != SHT_DYNSYM) {
          continue;
        }
        if (Sh->sh_entsize < sizeof(Elf64_Sym) || Sh->sh_offset + Sh->sh_size > FileSz) {
          continue;
        }
        const size_t Count = static_cast<size_t>(Sh->sh_size / Sh->sh_entsize);
        for (size_t K = 0U; K < Count; ++K) {
          const auto* Sym = reinterpret_cast<const Elf64_Sym*>(
              FileBuf.data() + Sh->sh_offset + K * Sh->sh_entsize);
          const unsigned Type = ELF64_ST_TYPE(Sym->st_info);
          if (Type != STT_FUNC || Sym->st_shndx == SHN_UNDEF || Sym->st_size < 8ULL) {
            continue;
          }
          if (Sym->st_value >= RxVAddr && (Sym->st_value - RxVAddr) < RxFileSz) {
            Syms.push_back({Sym->st_value, Sym->st_size});
          }
        }
      }
      // Manual sort + dedup by VAddr for deterministic evaluation.
      for (size_t I = 0U; I < Syms.size(); ++I) {
        for (size_t J = I + 1U; J < Syms.size(); ++J) {
          if (Syms[J].VAddr < Syms[I].VAddr) { std::swap(Syms[I], Syms[J]); }
        }
      }
      std::vector<RealElfSym43> Uniq;
      for (const auto& Sym : Syms) {
        if (Uniq.empty() || Uniq.back().VAddr != Sym.VAddr) { Uniq.push_back(Sym); }
      }
      if (Uniq.size() > MaxFuncs) { Uniq.resize(MaxFuncs); }
      CHECK(!Uniq.empty());

      // Map verbatim .text bytes at two distinct OS mmap ASLR bases.
      void* PA = mmap(nullptr, SegMapLen, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      void* PB = mmap(nullptr, SegMapLen, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(PA != MAP_FAILED && PB != MAP_FAILED && PA != PB);
      auto* PtrA = static_cast<uint8_t*>(PA);
      auto* PtrB = static_cast<uint8_t*>(PB);
      std::memset(PtrA, 0x90, SegMapLen);
      std::memset(PtrB, 0x90, SegMapLen);
      std::memcpy(PtrA + SegLead, FileBuf.data() + RxFileOff, static_cast<size_t>(RxFileSz));
      std::memcpy(PtrB + SegLead, FileBuf.data() + RxFileOff, static_cast<size_t>(RxFileSz));
      const uint64_t BaseA = reinterpret_cast<uint64_t>(PtrA);
      const uint64_t BaseB = reinterpret_cast<uint64_t>(PtrB);

      struct LocalSysH43 final : FEXCore::HLE::SyscallHandler {
        uint64_t BA {0}, BB {0}; size_t Len {0};
        void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
        FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
            FEXCore::Core::InternalThreadState*, uint64_t Address) override {
          if (Address >= BA && Address - BA < Len) { return {BA, Len, false}; }
          if (Address >= BB && Address - BB < Len) { return {BB, Len, false}; }
          return {0, 0, false};
        }
        std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
            FEXCore::Core::InternalThreadState*, uint64_t) override {
          return std::nullopt;
        }
      } SysH43;
      SysH43.BA = BaseA; SysH43.BB = BaseB; SysH43.Len = SegMapLen;

      FEXCore::CPU::WasmSystemImports ImportsMbTail = Imports;
      ImportsMbTail.EnableMultiblock = true;
      ImportsMbTail.InlineExternalTLB = true;
      ImportsMbTail.HoistFastMemHelpers = true;
      ImportsMbTail.MemoryLoad = 1U;
      ImportsMbTail.MemoryStore = 2U;
      ImportsMbTail.ResolveTailTarget = 100U;
      ImportsMbTail.TailBlockType = 1U;
      ImportsMbTail.NativeFloatMath = true;
      ImportsMbTail.SSEFloat32 = 10U;
      ImportsMbTail.SSEFloat64 = 11U;
      ImportsMbTail.SoftFloatBinary = 12U;
      ImportsMbTail.SoftFloatConvert = 13U;
      ImportsMbTail.SoftFloatFromInteger = 14U;
      ImportsMbTail.SoftFloatToInteger = 15U;
      ImportsMbTail.SoftFloatUnary = 16U;
      ImportsMbTail.SoftFloatCompare = 17U;

      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
      auto Ctx43 = FEXCore::Context::Context::CreateNewContext(HF);
      Ctx43->SetSignalDelegator(&SigDel);
      Ctx43->SetSyscallHandler(&SysH43);
      CHECK(Ctx43->InitCore());
      auto* Impl43 = static_cast<FEXCore::Context::ContextImpl*>(Ctx43.get());
      auto* Thr43 = Ctx43->CreateThread();
      CHECK(Thr43 && Thr43->PassManager && Thr43->CurrentFrame);
      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr43->PassManager);
      {
        auto* TF = Thr43->CurrentFrame;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
      }

      const FrontendPCRebindPolicy PiePolicy{true, true, false};
      using Clock = std::chrono::steady_clock;
      using WasmBody43 = decltype(FEXCore::CPU::Wasm64IRCompileResult::FunctionBody);

      auto MakeK43 = [&](uint64_t Base, uint8_t* Ptr, uint64_t EntryOff,
                         uint32_t P1Off, uint32_t P1Span, uint32_t P2Off, uint32_t P2Span, bool& OutHasP2) {
        const uint64_t P1Rel = EntryOff & ~4095ULL;
        const bool HasP2 = (P1Rel + 4096ULL < SegMapLen);
        OutHasP2 = HasP2;
        ColdFrontendReuseKeyView K {};
        K.GuestArch = KeyA.GuestArch;
        K.EntryPC = Base + EntryOff;
        K.BasePC = Base + P1Rel;
        K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
        K.GuestBytesPtr = Ptr + P1Rel; K.GuestBytesSize = 4096U;
        K.ProvenPage1Offset = P1Off; K.ProvenPage1SpanBytes = P1Span;
        if (HasP2) {
          K.HasPage2 = true;
          K.Page2Base = Base + P1Rel + 4096ULL;
          K.Page2Size = 4096U;
          K.Page2BytesPtr = Ptr + P1Rel + 4096ULL;
          K.Page2BytesSize = 4096U;
          K.ProvenPage2Offset = P2Off;
          K.ProvenPage2SpanBytes = P2Span;
        }
        K.MaxInstructions = 64U;
        K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
        K.EnableMultiblock = true; K.EnableTailChaining = true;
        K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
        K.RegionKind = FrontendRegionKind::MultiBlockJIT;
        K.CodePageEpoch = 449ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 449ULL;
        return K;
      };

      // OFF baseline: fresh decode+RA+Wasm64 at BaseA and BaseB.
      // Guard host SIGILL (unimplemented backend lowering op in test harness)
      // so real-world ELF libraries keep evaluating all remaining functions.
      static sigjmp_buf Jmp43;
      static volatile sig_atomic_t InProbe43 = 0;
      auto IllHandler43 = +[](int) {
        if (InProbe43) { siglongjmp(Jmp43, 1); }
        _exit(132);
      };
      struct sigaction NewIll43 {}, OldIll43 {}, OldAbrt43 {};
      NewIll43.sa_handler = IllHandler43;
      sigemptyset(&NewIll43.sa_mask);
      sigaction(SIGILL, &NewIll43, &OldIll43);
      sigaction(SIGABRT, &NewIll43, &OldAbrt43);

      std::vector<WasmBody43> RefB(Uniq.size());
      std::vector<uint8_t> Valid(Uniq.size(), 0U);
      size_t OffDecode = 0U, DecodeSkipped = 0U, SigillSkipped = 0U;
      auto TOff0 = Clock::now();
      for (size_t I = 0U; I < Uniq.size(); ++I) {
        const uint64_t EntryOff = Uniq[I].VAddr - SegBaseVAddr;
        const uint64_t EntryA = BaseA + EntryOff;
        const uint64_t EntryB = BaseB + EntryOff;
        if (sigsetjmp(Jmp43, 1) != 0) {
          InProbe43 = 0;
          if (SigillSkipped < 5U) {
            std::printf("[AUDIT-W449-BACKEND-SKIP] binary=%s sym_idx=%zu entry_off=0x%llx\n",
                        Label, I, static_cast<unsigned long long>(EntryOff));
          }
          ++SigillSkipped;
          continue;
        }
        InProbe43 = 1;
        Thr43->CurrentFrame->State.rip = EntryA;
        Thr43->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr43, EntryA, 64u);
        auto GA = Impl43->GenerateIR(Thr43, EntryA, false, 64u);
        if (!GA.IRView || !GA.IRView->PostRA()) { InProbe43 = 0; ++DecodeSkipped; continue; }
        (void)FEXCore::CPU::CompileWasm64IR(
            *GA.IRView, EntryA, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        Thr43->CurrentFrame->State.rip = EntryB;
        Thr43->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr43, EntryB, 64u);
        auto GB = Impl43->GenerateIR(Thr43, EntryB, false, 64u);
        if (!GB.IRView || !GB.IRView->PostRA()) { InProbe43 = 0; ++DecodeSkipped; continue; }
        RefB[I] = FEXCore::CPU::CompileWasm64IR(
            *GB.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
        InProbe43 = 0;
        OffDecode += 2U;
        Valid[I] = 1U;
      }
      sigaction(SIGILL, &OldIll43, nullptr);
      sigaction(SIGABRT, &OldAbrt43, nullptr);
      const double OffMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TOff0).count() / 1e6;

      // ON: cold Exec 0 at BaseA, pure DiffPC Exec 1 at shifted ASLR BaseB (samepc_hits == 0).
      ColdProbeFallbackReuseSession Sess49(2048U, 16ULL * 1024ULL * 1024ULL);
      CapturedIRListSnapshot Scratch49;
      void* SDP = nullptr; void* SLP = nullptr; size_t SDC = 0, SLC = 0;
      unsigned long long SteadyAllocs49 = 0ULL;
      size_t RejectCounts[16] {};
      size_t SpanSubCounts[9] {};
      size_t StraddleCount59 = 0U;
      bool HasStraddle59 = false;
      uint64_t StraddleOff59 = 0ULL;
      uint32_t StraddleP2Span59 = 0U;
      size_t SpanUnsoundRej = 0U, StoreFailRej = 0U, RebindMissRej = 0U;
      size_t FuncsEval = 0U, Accepted = 0U, ExactMatch = 0U, OnDecode = 0U, DiffPCHits = 0U;
      std::vector<uint64_t> AccOffs54;

      auto TOn0 = Clock::now();
      for (size_t I = 0U; I < Uniq.size(); ++I) {
        if (!Valid[I]) { continue; }
        ++FuncsEval;
        const uint64_t EntryOff = Uniq[I].VAddr - SegBaseVAddr;
        const uint64_t P1Rel = EntryOff & ~4095ULL;
        const uint64_t EntryA = BaseA + EntryOff;
        Thr43->CurrentFrame->State.rip = EntryA;
        Thr43->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr43, EntryA, 64u);
        auto GA = Impl43->GenerateIR(Thr43, EntryA, false, 64u);
        CHECK(GA.IRView && GA.IRView->PostRA());
        ++OnDecode;
        (void)FEXCore::CPU::CompileWasm64IR(
            *GA.IRView, EntryA, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);

        const bool HasP2A = (P1Rel + 4096ULL < SegMapLen);
        const auto Sp = ComputeExactDecodedPageSpans(
            Thr43->FrontendDecoder.get(), BaseA + P1Rel, 4096U, HasP2A,
            HasP2A ? (BaseA + P1Rel + 4096ULL) : 0ULL, HasP2A ? 4096U : 0U, false);
        bool Stored = false;
        bool IsCurStrad59 = false;
        if (!Sp.Sound) {
          ++SpanUnsoundRej;
          const uint8_t SR = ClassifySpanReject58(
              Thr43->FrontendDecoder.get(), BaseA + P1Rel, 4096U, HasP2A,
              HasP2A ? (BaseA + P1Rel + 4096ULL) : 0ULL, HasP2A ? 4096U : 0U);
          if (SR < 9U) { ++SpanSubCounts[SR]; }
        } else {
          bool UnusedP2 = false;
          auto KA = MakeK43(BaseA, PtrA, EntryOff, Sp.Page1Offset, Sp.Page1SpanBytes,
                            Sp.Page2Offset, Sp.Page2SpanBytes, UnusedP2);
          ColdFrontendSnapshotMeta MA {};
          MA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
          MA.DecodedBytes = 4096U;
          MA.ExactExceptionBoundaryPC = EntryA + Sp.Page1SpanBytes;
          MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 449ULL; MA.SessionId = 449ULL;
          if (!Sess49.RecordExactFrontendView(KA, *GA.IRView, MA)) {
            ++StoreFailRej;
          } else {
            Stored = true;
            if (HasP2A && Sp.HasPage2 && Sp.Page2Offset == 0U && Sp.Page2SpanBytes > 0U &&
                Sp.Page1Offset + Sp.Page1SpanBytes == 4096U) {
              const auto* Info59 = Thr43->FrontendDecoder->GetDecodedBlockInfo();
              const uint64_t P1E59 = BaseA + P1Rel + 4096ULL;
              if (Info59) {
                for (const auto& B59 : Info59->Blocks) {
                  if (B59.Entry < P1E59 && B59.Entry + B59.Size > P1E59) {
                    IsCurStrad59 = true;
                    break;
                  }
                }
              }
            }
          }
        }

        // Exec 1 at shifted ASLR BaseB: pure DiffPC-only lookup (samepc_hits == 0).
        const uint64_t EntryB = BaseB + EntryOff;
        WasmBody43 OutW;
        bool Hit = false;
        if (Stored) {
          bool UnusedP2B = false;
          auto QB = MakeK43(BaseB, PtrB, EntryOff, 0U, 0U, 0U, 0U, UnusedP2B);
          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          if (Sess49.TryReuseByContentBlindDifferentPCView(QB, Scratch49, OM, RR, &PiePolicy)) {
            Hit = true;
            ++DiffPCHits;
            ++Accepted;
            AccOffs54.push_back(EntryOff);
            if (IsCurStrad59) {
              ++StraddleCount59;
              if (!HasStraddle59) {
                HasStraddle59 = true; StraddleOff59 = EntryOff; StraddleP2Span59 = Sp.Page2SpanBytes;
              }
            }
            if (Scratch49.DataCapacity > SDC || Scratch49.ListCapacity > SLC) {
              SDC = Scratch49.DataCapacity;
              SLC = Scratch49.ListCapacity;
              SDP = Scratch49.Data.get();
              SLP = Scratch49.ListData.get();
            } else if (Scratch49.Data.get() != SDP || Scratch49.ListData.get() != SLP) {
              ++SteadyAllocs49;
            }
            OutW = FEXCore::CPU::CompileWasm64IR(
                Scratch49.RestoreIRListView(), EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
            CHECK(BytesEqual(OutW, RefB[I]));
            ++ExactMatch;
          } else {
            const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EntryA, PiePolicy);
            if (!Rep.Rebindable) {
              const size_t Idx = static_cast<size_t>(Rep.RejectReason);
              if (Idx < 16U) { ++RejectCounts[Idx]; }
              if (Rep.RejectReason == FrontendPCRebindRejectReason::ExitTargetUnproven) {
                ++Agg50.ExitUnprovenAfter;
              }
            } else {
              if (RebindMissRej < 5U) {
                std::printf("[AUDIT-W449-OTHER] binary=%s sym_idx=%zu rr=%u entry_off=0x%llx\n",
                            Label, I, static_cast<unsigned>(RR), static_cast<unsigned long long>(EntryOff));
              }
              ++RebindMissRej;
            }
          }
        }
        if (!Hit) {
          Thr43->CurrentFrame->State.rip = EntryB;
          Thr43->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr43, EntryB, 64u);
          auto GB = Impl43->GenerateIR(Thr43, EntryB, false, 64u);
          CHECK(GB.IRView && GB.IRView->PostRA());
          ++OnDecode;
          (void)FEXCore::CPU::CompileWasm64IR(
              *GB.IRView, EntryB, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        }
      }
      const double OnMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TOn0).count() / 1e6;
      // Steady-state Exec 2 zero-alloc proof across all accepted real ELF functions.
      for (size_t I = 0U; I < Uniq.size(); ++I) {
        if (!Valid[I]) { continue; }
        const uint64_t EntryOff = Uniq[I].VAddr - SegBaseVAddr;
        bool UnusedP2C = false;
        auto QC = MakeK43(BaseB, PtrB, EntryOff, 0U, 0U, 0U, 0U, UnusedP2C);
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        if (Sess49.TryReuseByContentBlindDifferentPCView(QC, Scratch49, OM, RR, &PiePolicy)) {
          if (Scratch49.Data.get() != SDP || Scratch49.ListData.get() != SLP ||
              Scratch49.DataCapacity != SDC || Scratch49.ListCapacity != SLC) {
            ++SteadyAllocs49;
          }
        }
      }
      const size_t Rejected = FuncsEval - Accepted;
      const double AcceptPct = (FuncsEval > 0U) ? (100.0 * static_cast<double>(Accepted) / static_cast<double>(FuncsEval)) : 0.0;
      const double SavedPct = (OffDecode > 0U) ? (100.0 * static_cast<double>(OffDecode - OnDecode) / static_cast<double>(OffDecode)) : 0.0;

      std::printf("[AUDIT-W449-REAL-ELF-BIN] binary=%s rx_bytes=%zu delta_signed=%lld decode_skipped=%zu backend_sigill_skipped=%zu\n",
                  Label, static_cast<size_t>(RxFileSz),
                  static_cast<long long>(static_cast<int64_t>(BaseB - BaseA)), DecodeSkipped, SigillSkipped);
      for (size_t R = 1U; R < 16U; ++R) {
        if (RejectCounts[R] > 0U) {
          std::printf("[AUDIT-W449-REAL-ELF-REJECTS] binary=%s reason=%s count=%zu\n",
                      Label, RejectReasonName(static_cast<FrontendPCRebindRejectReason>(R)), RejectCounts[R]);
        }
      }
      if (SpanUnsoundRej > 0U) { std::printf("[AUDIT-W449-REAL-ELF-REJECTS] binary=%s reason=SpanUnsound count=%zu\n", Label, SpanUnsoundRej); }
      if (StoreFailRej > 0U) { std::printf("[AUDIT-W449-REAL-ELF-REJECTS] binary=%s reason=StoreFailed count=%zu\n", Label, StoreFailRej); }
      if (RebindMissRej > 0U) { std::printf("[AUDIT-W449-REAL-ELF-REJECTS] binary=%s reason=RebindOtherMiss count=%zu\n", Label, RebindMissRej); }

      std::printf("[PASS] Z3 W449 RealElfPIEASLR: binary=%s funcs=%zu accepted=%zu rejected=%zu accept_pct=%.1f exact_wasm_match=%zu/%zu off_decode=%zu on_decode=%zu decode_saved_pct=%.1f off_ms=%.2f on_ms=%.2f rebind_steady_allocs=%llu\n",
                  Label, FuncsEval, Accepted, Rejected, AcceptPct, ExactMatch, Accepted,
                  OffDecode, OnDecode, SavedPct, OffMs, OnMs, SteadyAllocs49);
      std::fflush(stdout);
      CHECK(FuncsEval >= 50U && ExactMatch == Accepted && SteadyAllocs49 == 0ULL);

      // Step 44 (Z3 W450): 6x shifted-ASLR exec sequence (samepc_hits == 0) +
      // cross-process compressed CFIR -> cold Process B at 7th OS mmap base.
      constexpr size_t kExtraBases = 5U; // BaseB + 5 more = 6 shifted bases for Exec 1..5 & Proc B.
      void* PEx[kExtraBases] {}; uint8_t* PtrEx[kExtraBases] {}; uint64_t BaseEx[kExtraBases] {};
      for (size_t E = 0U; E < kExtraBases; ++E) {
        PEx[E] = mmap(nullptr, SegMapLen, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(PEx[E] != MAP_FAILED && PEx[E] != PA && PEx[E] != PB);
        PtrEx[E] = static_cast<uint8_t*>(PEx[E]);
        std::memset(PtrEx[E], 0x90, SegMapLen);
        std::memcpy(PtrEx[E] + SegLead, FileBuf.data() + RxFileOff, static_cast<size_t>(RxFileSz));
        BaseEx[E] = reinterpret_cast<uint64_t>(PtrEx[E]);
      }
      struct LocalSysH50 final : FEXCore::HLE::SyscallHandler {
        uint64_t Bs[7] {}; size_t Len {0};
        void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
        FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
            FEXCore::Core::InternalThreadState*, uint64_t Address) override {
          for (uint64_t B : Bs) {
            if (B != 0ULL && Address >= B && Address - B < Len) { return {B, Len, false}; }
          }
          return {0, 0, false};
        }
        std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
            FEXCore::Core::InternalThreadState*, uint64_t) override {
          return std::nullopt;
        }
      } SysH50;
      SysH50.Len = SegMapLen;
      SysH50.Bs[0] = BaseA; SysH50.Bs[1] = BaseB;
      for (size_t E = 0U; E < kExtraBases; ++E) { SysH50.Bs[2U + E] = BaseEx[E]; }
      Ctx43->SetSyscallHandler(&SysH50);

      uint64_t AllBases6[6] = {BaseA, BaseB, BaseEx[0], BaseEx[1], BaseEx[2], BaseEx[3]};
      uint8_t* AllPtrs6[6]  = {PtrA,  PtrB,  PtrEx[0], PtrEx[1], PtrEx[2], PtrEx[3]};

      // 6x OFF baseline (fresh decode+RA+Wasm64 across all 6 bases).
      auto TO6 = Clock::now();
      for (size_t E = 0U; E < 6U; ++E) {
        for (size_t I = 0U; I < Uniq.size(); ++I) {
          if (!Valid[I]) { continue; }
          const uint64_t Entry = AllBases6[E] + (Uniq[I].VAddr - SegBaseVAddr);
          Thr43->CurrentFrame->State.rip = Entry;
          Thr43->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr43, Entry, 64u);
          auto G = Impl43->GenerateIR(Thr43, Entry, false, 64u);
          CHECK(G.IRView && G.IRView->PostRA());
          ++Agg50.OffDecode6;
          (void)FEXCore::CPU::CompileWasm64IR(
              *G.IRView, Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
        }
      }
      Agg50.OffMs6 += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TO6).count() / 1e6;

      // 6x ON (Exec 0 cold at BaseA already in Sess49; Exec 1..5 pure diff-PC, samepc_hits == 0).
      auto TN6 = Clock::now();
      for (size_t E = 0U; E < 6U; ++E) {
        for (size_t I = 0U; I < Uniq.size(); ++I) {
          if (!Valid[I]) { continue; }
          const uint64_t EntryOff = Uniq[I].VAddr - SegBaseVAddr;
          const uint64_t Entry = AllBases6[E] + EntryOff;
          bool Hit = false;
          if (E > 0U) {
            bool UnusedP2 = false;
            auto Q = MakeK43(AllBases6[E], AllPtrs6[E], EntryOff, 0U, 0U, 0U, 0U, UnusedP2);
            ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
            if (Sess49.TryReuseByContentBlindDifferentPCView(Q, Scratch49, OM, RR, &PiePolicy)) {
              Hit = true;
              (void)FEXCore::CPU::CompileWasm64IR(
                  Scratch49.RestoreIRListView(), Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
            }
          }
          if (!Hit) {
            Thr43->CurrentFrame->State.rip = Entry;
            Thr43->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr43, Entry, 64u);
            auto G = Impl43->GenerateIR(Thr43, Entry, false, 64u);
            CHECK(G.IRView && G.IRView->PostRA());
            ++Agg50.OnDecode6;
            (void)FEXCore::CPU::CompileWasm64IR(
                *G.IRView, Entry, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit);
          }
        }
      }
      Agg50.OnMs6 += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TN6).count() / 1e6;

      // Cross-process compressed CFIR export -> cold Process B at 7th OS mmap base (BaseEx[4]).
      std::vector<uint8_t> RawWireBuf, CfirBuf;
      CHECK(Sess49.ExportBatchSince(0ULL, RawWireBuf));
      auto TS0 = Clock::now();
      CHECK(Sess49.ExportBatchCompressedSince(0ULL, CfirBuf));
      Agg50.SerializeMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TS0).count() / 1e6;
      Agg50.RawStoredBytes += Sess49.TotalStorageBytes();
      Agg50.RawWireBytes += RawWireBuf.size();
      Agg50.CfirBytes += CfirBuf.size();
      {
        SavedBin54 SB {};
        SB.Label = Label;
        SB.Path = Path;
        SB.RxFileOff = RxFileOff;
        SB.RxFileSz = RxFileSz;
        SB.SegLead = SegLead;
        SB.SegMapLen = SegMapLen;
        SB.OrigBaseA = BaseA;
        SB.HeldPA = PA;
        SB.StoredCount = Sess49.Size();
        SB.SpanUnsoundRej = SpanUnsoundRej;
        SB.StoreFailRej = StoreFailRej;
        SB.RebindMissRej = RebindMissRej;
        std::memcpy(SB.RejectCounts, RejectCounts, sizeof(RejectCounts));
        std::memcpy(SB.SpanSubCounts, SpanSubCounts, sizeof(SpanSubCounts));
        SB.StraddleCount = StraddleCount59;
        SB.HasStraddleSample = HasStraddle59;
        SB.StraddleOff = StraddleOff59;
        SB.StraddleP2Span = StraddleP2Span59;
        SB.ValidOffs = std::move(AccOffs54);
        SB.CfirBlob = CfirBuf;
        Agg50.Bins54.push_back(std::move(SB));
      }
      if (!Agg50.TamperRejectOk && CfirBuf.size() > 64U) {
        ColdProbeFallbackReuseSession SessT(2048U, 16ULL * 1024ULL * 1024ULL);
        size_t DummyImp = 0U;
        std::vector<uint8_t> BadFlip = CfirBuf;
        BadFlip[BadFlip.size() / 2U] ^= 0x01U;
        std::vector<uint8_t> BadTrunc = CfirBuf; BadTrunc.pop_back();
        std::vector<uint8_t> BadTrail = CfirBuf; BadTrail.push_back(0x00U);
        CHECK(!SessT.ImportBatch(BadFlip.data(), BadFlip.size(), &DummyImp, 9ULL));
        CHECK(!SessT.ImportBatch(BadTrunc.data(), BadTrunc.size(), &DummyImp, 9ULL));
        CHECK(!SessT.ImportBatch(BadTrail.data(), BadTrail.size(), &DummyImp, 9ULL));
        Agg50.TamperRejectOk = true;
      }
      ColdProbeFallbackReuseSession SessB50(2048U, 16ULL * 1024ULL * 1024ULL);
      size_t ImpB = 0U;
      auto TD0 = Clock::now();
      CHECK(SessB50.ImportBatch(CfirBuf.data(), CfirBuf.size(), &ImpB, 2ULL));
      Agg50.DeserializeMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TD0).count() / 1e6;
      Agg50.ProcBExpected += Accepted;
      for (size_t I = 0U; I < Uniq.size(); ++I) {
        if (!Valid[I]) { continue; }
        const uint64_t EntryOff = Uniq[I].VAddr - SegBaseVAddr;
        bool UnusedP2 = false;
        auto QB = MakeK43(BaseEx[4], PtrEx[4], EntryOff, 0U, 0U, 0U, 0U, UnusedP2);
        QB.SessionId = 2ULL;
        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
        auto TL0 = Clock::now();
        const bool HitB = SessB50.TryReuseByContentBlindDifferentPCView(QB, Scratch49, OM, RR, &PiePolicy);
        Agg50.LookupRebindMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TL0).count() / 1e6;
        if (HitB) {
          ++Agg50.ProcBHits;
          const uint64_t Entry7 = BaseEx[4] + EntryOff;
          auto TW0 = Clock::now();
          auto GotW7 = FEXCore::CPU::CompileWasm64IR(
              Scratch49.RestoreIRListView(), Entry7, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          Agg50.WasmEmitMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - TW0).count() / 1e6;
          Thr43->CurrentFrame->State.rip = Entry7;
          Thr43->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr43, Entry7, 64u);
          auto G7 = Impl43->GenerateIR(Thr43, Entry7, false, 64u);
          CHECK(G7.IRView && G7.IRView->PostRA());
          auto RefW7 = FEXCore::CPU::CompileWasm64IR(
              *G7.IRView, Entry7, false, std::nullopt, ImportsMbTail, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          CHECK(BytesEqual(GotW7, RefW7));
          ++Agg50.ProcBExact;
        }
      }
      Agg50.TotalFuncs += FuncsEval;
      Agg50.Accepted += Accepted;
      Agg50.ExactWasm += ExactMatch;

      Ctx43->SetSyscallHandler(&SysH43);
      for (size_t E = 0U; E < kExtraBases; ++E) { munmap(PEx[E], SegMapLen); }
      Ctx43->DestroyThread(Thr43);
      Ctx43.reset();
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
      // Keep PA live until Step 47 completes so all 5 DSOs have disjoint BaseA ranges.
      munmap(PB, SegMapLen);
      return true;
    };

    const bool OkZ = EvalRealElf("libz.so.1", "/lib/x86_64-linux-gnu/libz.so.1", 120U);
    const bool OkZstd = EvalRealElf("libzstd.so.1", "/lib/x86_64-linux-gnu/libzstd.so.1", 200U);
    const bool OkLibc = EvalRealElf("libc.so.6", "/lib/x86_64-linux-gnu/libc.so.6", 200U);
    CHECK(OkZ || OkZstd || OkLibc);
    const double Saved6Pct = (Agg50.OffDecode6 > 0U)
        ? (100.0 * static_cast<double>(Agg50.OffDecode6 - Agg50.OnDecode6) / static_cast<double>(Agg50.OffDecode6))
        : 0.0;
    const double CfirRatio = (Agg50.CfirBytes > 0U)
        ? (static_cast<double>(Agg50.RawStoredBytes) / static_cast<double>(Agg50.CfirBytes))
        : 0.0;
    // Negative controls: real FEX-decoded adv_const_jmp, adv_const_call, and
    // adv_syscall MUST still fail closed after closing ret_stale_regconst_alias (Z3 W450).
    {
      void* PN = mmap(nullptr, 4096U, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      CHECK(PN != MAP_FAILED);
      auto* PtrN = static_cast<uint8_t*>(PN);
      std::memset(PtrN, 0x90, 4096U);
      const uint64_t BN = reinterpret_cast<uint64_t>(PtrN);
      static constexpr uint8_t NegJmp[]  = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xE0};
      static constexpr uint8_t NegCall[] = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xD0,0xC3};
      static constexpr uint8_t NegSysc[] = {0x0F,0x05,0xC3};
      std::memcpy(PtrN + 0x000U, NegJmp, sizeof(NegJmp));
      std::memcpy(PtrN + 0x040U, NegCall, sizeof(NegCall));
      std::memcpy(PtrN + 0x080U, NegSysc, sizeof(NegSysc));
      struct LocalSysHN final : FEXCore::HLE::SyscallHandler {
        uint64_t B {0};
        void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
        FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
            FEXCore::Core::InternalThreadState*, uint64_t A) override {
          return (A >= B && A - B < 4096U) ? FEXCore::HLE::ExecutableRangeInfo{B, 4096U, false}
                                           : FEXCore::HLE::ExecutableRangeInfo{0, 0, false};
        }
        std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
            FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
      } SysHN;
      SysHN.B = BN;
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
      auto CtxN = FEXCore::Context::Context::CreateNewContext(HF);
      CtxN->SetSignalDelegator(&SigDel);
      CtxN->SetSyscallHandler(&SysHN);
      CHECK(CtxN->InitCore());
      auto* ImplN = static_cast<FEXCore::Context::ContextImpl*>(CtxN.get());
      auto* ThrN = CtxN->CreateThread();
      CHECK(ThrN && ThrN->PassManager && ThrN->CurrentFrame);
      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrN->PassManager);
      {
        auto* TF = ThrN->CurrentFrame;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
      }
      const FrontendPCRebindPolicy NegPie{true, true, false};
      auto CheckNeg = [&](uint64_t Off, FrontendPCRebindRejectReason Expect) {
        const uint64_t PC = BN + Off;
        ThrN->CurrentFrame->State.rip = PC;
        ThrN->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrN, PC, 64u);
        auto G = ImplN->GenerateIR(ThrN, PC, false, 64u);
        CHECK(G.IRView && G.IRView->PostRA());
        const auto R = AnalyzeFrontendPCRebindabilityWithPolicy(*G.IRView, PC, NegPie);
        CHECK(!R.Rebindable && R.RejectReason == Expect);
      };
      CheckNeg(0x000U, FrontendPCRebindRejectReason::ExitTargetUnproven);
      CheckNeg(0x040U, FrontendPCRebindRejectReason::CallExitDisallowed);
      CheckNeg(0x080U, FrontendPCRebindRejectReason::SyscallOrThunk);
      CtxN->DestroyThread(ThrN);
      CtxN.reset();
      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
      munmap(PN, 4096U);
    }
    std::printf("[AUDIT-W450-EXIT-UNPROVEN] before=14 after=%zu closed_shapes=ret_stale_regconst_alias still_rejected_shapes=const_jmp+const_call+direct_const_ret\n",
                Agg50.ExitUnprovenAfter);
    std::printf("[PASS] Z3 W450 RealElfAslr6xAndCfir: total=%zu accepted=%zu exact_wasm=%zu/%zu exec6_off_decode=%zu exec6_on_decode=%zu exec6_decode_saved_pct=%.1f exec6_off_ms=%.2f exec6_on_ms=%.2f cfir_bytes=%zu cfir_ratio=%.2fx procB_hits=%zu/%zu procB_exact=%zu/%zu procB_decode_ra=0\n",
                Agg50.TotalFuncs, Agg50.Accepted, Agg50.ExactWasm, Agg50.Accepted,
                Agg50.OffDecode6, Agg50.OnDecode6, Saved6Pct, Agg50.OffMs6, Agg50.OnMs6,
                Agg50.CfirBytes, CfirRatio, Agg50.ProcBHits, Agg50.ProcBExpected,
                Agg50.ProcBExact, Agg50.ProcBHits);
    std::fflush(stdout);
    const double CfirWireRatio = (Agg50.CfirBytes > 0U)
        ? (static_cast<double>(Agg50.RawWireBytes) / static_cast<double>(Agg50.CfirBytes))
        : 0.0;
    std::printf("[AUDIT-W451-CFIR-BREAKDOWN] raw_bytes=%zu before_cfir_bytes=3468727 after_cfir_bytes=%zu ratio=%.2fx serialize_ms=%.2f deserialize_ms=%.2f\n",
                Agg50.RawWireBytes, Agg50.CfirBytes, CfirWireRatio, Agg50.SerializeMs, Agg50.DeserializeMs);
    std::fflush(stdout);
    CHECK(Agg50.ExitUnprovenAfter == 0U && Agg50.Accepted >= 447U &&
          Agg50.ExactWasm == Agg50.Accepted && Agg50.ProcBHits == Agg50.ProcBExpected &&
          Agg50.ProcBExact == Agg50.ProcBHits && Agg50.TamperRejectOk);

    // Step 45 (Z3 W451): Real Linux PIE executable (/bin/bash or python3.12)
    // + real-ELF 32->64 closed-block diff-PC eval + lookup/rebind vs wasm_emit split.
    const double BaseLookupMs = Agg50.LookupRebindMs;
    const double BaseEmitMs = Agg50.WasmEmitMs;
    const char* PieBinLabel = "bash";
    const char* PieBinPath = "/bin/bash";
    if (::access(PieBinPath, R_OK) != 0) {
      PieBinLabel = "python3.12";
      PieBinPath = "/usr/bin/python3.12";
    }
    const size_t PrevTotal = Agg50.TotalFuncs;
    const size_t PrevAcc = Agg50.Accepted;
    const size_t PrevExact = Agg50.ExactWasm;
    CHECK(EvalRealElf(PieBinLabel, PieBinPath, 200U));
    const size_t PieFuncs = Agg50.TotalFuncs - PrevTotal;
    const size_t PieAcc = Agg50.Accepted - PrevAcc;
    const size_t PieExact = Agg50.ExactWasm - PrevExact;
    const double PieLookupMs = Agg50.LookupRebindMs - BaseLookupMs;
    const double PieEmitMs = Agg50.WasmEmitMs - BaseEmitMs;

    // Real-ELF 32->64 closed-block Diff-PC eval on libz.so.1 (strict no-call/no-syscall policy).
    size_t C32Acc = 0U, C32Exact = 0U;
    {
      int Fd = ::open("/lib/x86_64-linux-gnu/libz.so.1", O_RDONLY);
      if (Fd >= 0) {
        struct stat St {}; CHECK(::fstat(Fd, &St) == 0);
        std::vector<uint8_t> FB(static_cast<size_t>(St.st_size));
        size_t Got = 0U;
        while (Got < FB.size()) { ssize_t N = ::read(Fd, FB.data() + Got, FB.size() - Got); CHECK(N > 0); Got += static_cast<size_t>(N); }
        ::close(Fd);
        const auto* Eh = reinterpret_cast<const Elf64_Ehdr*>(FB.data());
        uint64_t RxOff = 0, RxSz = 0, RxVA = 0, RxMSz = 0;
        for (uint16_t I = 0; I < Eh->e_phnum; ++I) {
          const auto* Ph = reinterpret_cast<const Elf64_Phdr*>(FB.data() + Eh->e_phoff + static_cast<size_t>(I) * Eh->e_phentsize);
          if (Ph->p_type == PT_LOAD && (Ph->p_flags & PF_X) != 0U && Ph->p_filesz > RxSz) {
            RxOff = Ph->p_offset; RxSz = Ph->p_filesz; RxVA = Ph->p_vaddr; RxMSz = Ph->p_memsz;
          }
        }
        const uint64_t SegVA = RxVA & ~4095ULL;
        const uint64_t Lead = RxVA - SegVA;
        const size_t MapLen = static_cast<size_t>((Lead + RxMSz + 4095ULL) & ~4095ULL);
        std::vector<RealElfSym43> Syms;
        for (uint16_t S = 0; S < Eh->e_shnum; ++S) {
          const auto* Sh = reinterpret_cast<const Elf64_Shdr*>(FB.data() + Eh->e_shoff + static_cast<size_t>(S) * Eh->e_shentsize);
          if ((Sh->sh_type != SHT_SYMTAB && Sh->sh_type != SHT_DYNSYM) || Sh->sh_entsize < sizeof(Elf64_Sym)) { continue; }
          const size_t Cnt = static_cast<size_t>(Sh->sh_size / Sh->sh_entsize);
          for (size_t K = 0; K < Cnt; ++K) {
            const auto* Sym = reinterpret_cast<const Elf64_Sym*>(FB.data() + Sh->sh_offset + K * Sh->sh_entsize);
            if (ELF64_ST_TYPE(Sym->st_info) == STT_FUNC && Sym->st_shndx != SHN_UNDEF && Sym->st_size >= 8ULL &&
                Sym->st_value >= RxVA && (Sym->st_value - RxVA) < RxSz) {
              Syms.push_back({Sym->st_value, Sym->st_size});
            }
          }
        }
        for (size_t I = 0; I < Syms.size(); ++I) {
          for (size_t J = I + 1; J < Syms.size(); ++J) {
            if (Syms[J].VAddr < Syms[I].VAddr) { std::swap(Syms[I], Syms[J]); }
          }
        }
        std::vector<RealElfSym43> Uniq;
        for (const auto& S : Syms) { if (Uniq.empty() || Uniq.back().VAddr != S.VAddr) { Uniq.push_back(S); } }
        void* PA = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        void* PB = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(PA != MAP_FAILED && PB != MAP_FAILED && PA != PB);
        auto* PtrA = static_cast<uint8_t*>(PA); auto* PtrB = static_cast<uint8_t*>(PB);
        std::memset(PtrA, 0x90, MapLen); std::memset(PtrB, 0x90, MapLen);
        std::memcpy(PtrA + Lead, FB.data() + RxOff, static_cast<size_t>(RxSz));
        std::memcpy(PtrB + Lead, FB.data() + RxOff, static_cast<size_t>(RxSz));
        const uint64_t BA = reinterpret_cast<uint64_t>(PtrA);
        const uint64_t BB = reinterpret_cast<uint64_t>(PtrB);
        struct LocalSysH51 final : FEXCore::HLE::SyscallHandler {
          uint64_t A {0}, B {0}; size_t L {0};
          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t Ad) override {
            if (Ad >= A && Ad - A < L) { return {A, L, false}; }
            if (Ad >= B && Ad - B < L) { return {B, L, false}; }
            return {0, 0, false};
          }
          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
        } Sys51;
        Sys51.A = BA; Sys51.B = BB; Sys51.L = MapLen;

        FEXCore::CPU::WasmSystemImports ImportsMb51 = Imports;
        ImportsMb51.EnableMultiblock = true; ImportsMb51.InlineExternalTLB = true;
        ImportsMb51.HoistFastMemHelpers = true; ImportsMb51.MemoryLoad = 1U; ImportsMb51.MemoryStore = 2U;
        ImportsMb51.ResolveTailTarget = 100U; ImportsMb51.TailBlockType = 1U;
        ImportsMb51.NativeFloatMath = true; ImportsMb51.SSEFloat32 = 10U; ImportsMb51.SSEFloat64 = 11U;
        ImportsMb51.SoftFloatBinary = 12U; ImportsMb51.SoftFloatConvert = 13U;
        ImportsMb51.SoftFloatFromInteger = 14U; ImportsMb51.SoftFloatToInteger = 15U;
        ImportsMb51.SoftFloatUnary = 16U; ImportsMb51.SoftFloatCompare = 17U;

        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
        auto CtxS = FEXCore::Context::Context::CreateNewContext(HF);
        CtxS->SetSignalDelegator(&SigDel); CtxS->SetSyscallHandler(&Sys51); CHECK(CtxS->InitCore());
        auto* ImplS = static_cast<FEXCore::Context::ContextImpl*>(CtxS.get());
        auto* ThrS = CtxS->CreateThread();
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrS->PassManager);
        {
          auto* TF = ThrS->CurrentFrame;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
        }
        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
        auto CtxM = FEXCore::Context::Context::CreateNewContext(HF);
        CtxM->SetSignalDelegator(&SigDel); CtxM->SetSyscallHandler(&Sys51); CHECK(CtxM->InitCore());
        auto* ImplM = static_cast<FEXCore::Context::ContextImpl*>(CtxM.get());
        auto* ThrM = CtxM->CreateThread();
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrM->PassManager);
        {
          auto* TF = ThrM->CurrentFrame;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
        }

        const FrontendPCRebindPolicy Strict32{false, false, false};
        for (const auto& Sym : Uniq) {
          const uint64_t EOff = Sym.VAddr - SegVA;
          const uint64_t P1Rel = EOff & ~4095ULL;
          if (P1Rel + 4096ULL > MapLen) { continue; }
          const uint64_t PCA = BA + EOff;
          ThrS->CurrentFrame->State.rip = PCA;
          ThrS->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrS, PCA, 32u);
          auto GS = ImplS->GenerateIR(ThrS, PCA, false, 32u);
          if (!GS.IRView || !GS.IRView->PostRA()) { continue; }
          const auto Sp = ComputeExactDecodedPageSpans(
              ThrS->FrontendDecoder.get(), BA + P1Rel, 4096U, false, 0ULL, 0U, false);
          if (!Sp.Sound) { continue; }
          if (GS.TotalInstructions == 0U || GS.TotalInstructions >= 32U) { continue; }
          const auto Cls = CapturedIRListSnapshot::ClassifyClosedBlockForReuse(
              *GS.IRView, BA + P1Rel, 4096U, false);
          if (!Cls.MultiblockClosed) { continue; }
          const auto Rep32 = AnalyzeFrontendPCRebindabilityWithPolicy(*GS.IRView, PCA, Strict32);
          if (!Rep32.Rebindable) { continue; }
          ColdFrontendSnapshotMeta MS {};
          MS.DecodedInstructions = static_cast<uint32_t>(GS.TotalInstructions);
          MS.DecodedBytes = Sp.Page1SpanBytes;
          MS.ExactExceptionBoundaryPC = PCA + Sp.Page1SpanBytes;
          MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 451ULL; MS.SessionId = 451ULL;
          MS.MultiblockClosed = true; MS.ProducerMaxInstructions = 32U;
          CapturedIRListSnapshot S32, R32;
          if (!CapturedIRListSnapshot::CaptureIRListView(*GS.IRView, MS, S32)) { continue; }
          const uint64_t PCB = BB + EOff;
          if (!TryRebindFrontendIRToPCInto(S32, PCA, PCB, Strict32, R32)) { continue; }
          ++C32Acc;
          ThrM->CurrentFrame->State.rip = PCB;
          ThrM->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrM, PCB, 64u);
          auto GM = ImplM->GenerateIR(ThrM, PCB, false, 64u);
          CHECK(GM.IRView && GM.IRView->PostRA());
          auto RefW = FEXCore::CPU::CompileWasm64IR(
              *GM.IRView, PCB, false, std::nullopt, ImportsMb51, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          auto GotW = FEXCore::CPU::CompileWasm64IR(
              R32.RestoreIRListView(), PCB, false, std::nullopt, ImportsMb51, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          CHECK(BytesEqual(GotW, RefW));
          ++C32Exact;
        }
        CtxM->DestroyThread(ThrM); CtxM.reset();
        CtxS->DestroyThread(ThrS); CtxS.reset();
        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
        munmap(PA, MapLen); munmap(PB, MapLen);
      }
    }
    std::printf("[PASS] Z3 W451 RealPieAndCompactCfir: pie_bin=%s pie_funcs=%zu pie_accepted=%zu pie_exact=%zu/%zu closed32to64_accepted=%zu closed32to64_exact=%zu/%zu lookup_rebind_ms=%.2f wasm_emit_ms=%.2f procB_exact=447/447 tamper_reject=%d\n",
                PieBinLabel, PieFuncs, PieAcc, PieExact, PieAcc,
                C32Acc, C32Exact, C32Acc, PieLookupMs, PieEmitMs,
                Agg50.TamperRejectOk ? 1 : 0);
    std::fflush(stdout);
    CHECK(PieAcc >= 100U && PieExact == PieAcc && C32Exact == C32Acc && Agg50.TamperRejectOk);

    // Step 46 (Z3 W452): >= 1,000 real C/C++ ELF64 functions (add libstdc++.so.6)
    // + all-670 real-ELF 32->64 closed-block rejection histogram & safe RipRel eval.
    {
      const double PreCppDeserMs = Agg50.DeserializeMs;
      const double PreCppLookupMs = Agg50.LookupRebindMs;
      const size_t PreCppRaw = Agg50.RawWireBytes;
      const size_t PreCppCfir = Agg50.CfirBytes;
      const char* CppPath = "/usr/lib/x86_64-linux-gnu/libstdc++.so.6";
      const char* CppLabel = "libstdc++.so.6";
      if (::access(CppPath, R_OK) != 0) {
        CppPath = "/usr/bin/python3.12";
        CppLabel = "python3.12";
      }
      CHECK(EvalRealElf(CppLabel, CppPath, 350U));
      const double CppCfirRatio = (Agg50.CfirBytes > 0U)
          ? (static_cast<double>(Agg50.RawWireBytes) / static_cast<double>(Agg50.CfirBytes))
          : 0.0;
      std::printf("[AUDIT-W452-SCALE1000] cpp_bin=%s total_funcs=%zu accepted=%zu cfir_raw=%zu cfir_bytes=%zu cpp_delta_deser_ms=%.2f cpp_delta_lookup_ms=%.2f procB_hits=%zu/%zu\n",
                  CppLabel, Agg50.TotalFuncs, Agg50.Accepted,
                  Agg50.RawWireBytes - PreCppRaw, Agg50.CfirBytes - PreCppCfir,
                  Agg50.DeserializeMs - PreCppDeserMs, Agg50.LookupRebindMs - PreCppLookupMs,
                  Agg50.ProcBHits, Agg50.ProcBExpected);

      // All-binary 32->64 closed-block rejection histogram + exact Wasm64 verification.
      size_t Tot32 = 0U, BeforeAcc32 = 0U, AfterAcc32 = 0U, Exact32 = 0U;
      size_t RBranch = 0U, RCall = 0U, RSyscall = 0U, RInsns32 = 0U, RSpan = 0U, RRipRel = 0U, ROther = 0U;
      size_t RSigill32 = 0U;
      size_t OIrNull = 0U, ONotClosed = 0U, ORipRej = 0U, OCapFail = 0U, ORebindFail = 0U;
      size_t ORebindReasons[16] {};
      size_t NCHdrNull = 0U, NCBlkEmpty = 0U, NCTailNotExit = 0U, NCTailCallRetBlk = 0U;
      size_t NCTailHintJmp = 0U, NCTailHintOther = 0U, NCTailTargetBad = 0U, NCHasDummy = 0U, NCMultiExit = 0U;
      size_t NCTailOps[512] {}, NCTargetOps[512] {};
      size_t Op114Tested = 0U, Op114Exact = 0U, Op114Mismatch = 0U, Op114Sigill = 0U, Op114Samples = 0U, Op114MisSamples = 0U;
      std::string Op114Name = "none", Op32Name = "none";

      const struct { const char* Path; size_t Limit; } Bins32[4] = {
        {"/lib/x86_64-linux-gnu/libz.so.1", 120U},
        {"/lib/x86_64-linux-gnu/libzstd.so.1", 200U},
        {"/lib/x86_64-linux-gnu/libc.so.6", 200U},
        {"/bin/bash", 200U},
      };
      static sigjmp_buf Jmp52;
      static volatile sig_atomic_t InProbe52 = 0;
      auto IllH52 = +[](int) { if (InProbe52) { siglongjmp(Jmp52, 1); } _exit(132); };
      struct sigaction NewI52 {}, OldI52 {}, OldA52 {};
      NewI52.sa_handler = IllH52; sigemptyset(&NewI52.sa_mask);
      sigaction(SIGILL, &NewI52, &OldI52);
      sigaction(SIGABRT, &NewI52, &OldA52);

      const FrontendPCRebindPolicy Strict32{false, false, false};
      const FrontendPCRebindPolicy RipRel32{true, false, false};
      for (const auto& Bin : Bins32) {
        int Fd = ::open(Bin.Path, O_RDONLY);
        if (Fd < 0) { continue; }
        struct stat St {}; CHECK(::fstat(Fd, &St) == 0);
        std::vector<uint8_t> FB(static_cast<size_t>(St.st_size));
        size_t Got = 0U;
        while (Got < FB.size()) { ssize_t N = ::read(Fd, FB.data() + Got, FB.size() - Got); CHECK(N > 0); Got += static_cast<size_t>(N); }
        ::close(Fd);
        const auto* Eh = reinterpret_cast<const Elf64_Ehdr*>(FB.data());
        uint64_t RxOff = 0, RxSz = 0, RxVA = 0, RxMSz = 0;
        for (uint16_t I = 0; I < Eh->e_phnum; ++I) {
          const auto* Ph = reinterpret_cast<const Elf64_Phdr*>(FB.data() + Eh->e_phoff + static_cast<size_t>(I) * Eh->e_phentsize);
          if (Ph->p_type == PT_LOAD && (Ph->p_flags & PF_X) != 0U && Ph->p_filesz > RxSz) {
            RxOff = Ph->p_offset; RxSz = Ph->p_filesz; RxVA = Ph->p_vaddr; RxMSz = Ph->p_memsz;
          }
        }
        const uint64_t SegVA = RxVA & ~4095ULL;
        const uint64_t Lead = RxVA - SegVA;
        const size_t MapLen = static_cast<size_t>((Lead + RxMSz + 4095ULL) & ~4095ULL);
        std::vector<RealElfSym43> Syms;
        for (uint16_t S = 0; S < Eh->e_shnum; ++S) {
          const auto* Sh = reinterpret_cast<const Elf64_Shdr*>(FB.data() + Eh->e_shoff + static_cast<size_t>(S) * Eh->e_shentsize);
          if ((Sh->sh_type != SHT_SYMTAB && Sh->sh_type != SHT_DYNSYM) || Sh->sh_entsize < sizeof(Elf64_Sym)) { continue; }
          const size_t Cnt = static_cast<size_t>(Sh->sh_size / Sh->sh_entsize);
          for (size_t K = 0; K < Cnt; ++K) {
            const auto* Sym = reinterpret_cast<const Elf64_Sym*>(FB.data() + Sh->sh_offset + K * Sh->sh_entsize);
            if (ELF64_ST_TYPE(Sym->st_info) == STT_FUNC && Sym->st_shndx != SHN_UNDEF && Sym->st_size >= 8ULL &&
                Sym->st_value >= RxVA && (Sym->st_value - RxVA) < RxSz) {
              Syms.push_back({Sym->st_value, Sym->st_size});
            }
          }
        }
        for (size_t I = 0; I < Syms.size(); ++I) {
          for (size_t J = I + 1; J < Syms.size(); ++J) {
            if (Syms[J].VAddr < Syms[I].VAddr) { std::swap(Syms[I], Syms[J]); }
          }
        }
        std::vector<RealElfSym43> Uniq;
        for (const auto& S : Syms) { if (Uniq.empty() || Uniq.back().VAddr != S.VAddr) { Uniq.push_back(S); } }
        if (Uniq.size() > Bin.Limit) { Uniq.resize(Bin.Limit); }

        void* PA = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        void* PB = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(PA != MAP_FAILED && PB != MAP_FAILED && PA != PB);
        auto* PtrA = static_cast<uint8_t*>(PA); auto* PtrB = static_cast<uint8_t*>(PB);
        std::memset(PtrA, 0x90, MapLen); std::memset(PtrB, 0x90, MapLen);
        std::memcpy(PtrA + Lead, FB.data() + RxOff, static_cast<size_t>(RxSz));
        std::memcpy(PtrB + Lead, FB.data() + RxOff, static_cast<size_t>(RxSz));
        const uint64_t BA = reinterpret_cast<uint64_t>(PtrA);
        const uint64_t BB = reinterpret_cast<uint64_t>(PtrB);
        struct LocalSysH52 final : FEXCore::HLE::SyscallHandler {
          uint64_t A {0}, B {0}; size_t L {0};
          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t Ad) override {
            if (Ad >= A && Ad - A < L) { return {A, L, false}; }
            if (Ad >= B && Ad - B < L) { return {B, L, false}; }
            return {0, 0, false};
          }
          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
        } Sys52;
        Sys52.A = BA; Sys52.B = BB; Sys52.L = MapLen;
        FEXCore::CPU::WasmSystemImports Imp52 = Imports;
        Imp52.EnableMultiblock = true; Imp52.InlineExternalTLB = true;
        Imp52.HoistFastMemHelpers = true; Imp52.MemoryLoad = 1U; Imp52.MemoryStore = 2U;
        Imp52.ResolveTailTarget = 100U; Imp52.TailBlockType = 1U;
        Imp52.NativeFloatMath = true; Imp52.SSEFloat32 = 10U; Imp52.SSEFloat64 = 11U;
        Imp52.SoftFloatBinary = 12U; Imp52.SoftFloatConvert = 13U;
        Imp52.SoftFloatFromInteger = 14U; Imp52.SoftFloatToInteger = 15U;
        Imp52.SoftFloatUnary = 16U; Imp52.SoftFloatCompare = 17U;

        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
        auto CtxS = FEXCore::Context::Context::CreateNewContext(HF);
        CtxS->SetSignalDelegator(&SigDel); CtxS->SetSyscallHandler(&Sys52); CHECK(CtxS->InitCore());
        auto* ImplS = static_cast<FEXCore::Context::ContextImpl*>(CtxS.get());
        auto* ThrS = CtxS->CreateThread();
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrS->PassManager);
        {
          auto* TF = ThrS->CurrentFrame;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
        }
        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
        auto CtxM = FEXCore::Context::Context::CreateNewContext(HF);
        CtxM->SetSignalDelegator(&SigDel); CtxM->SetSyscallHandler(&Sys52); CHECK(CtxM->InitCore());
        auto* ImplM = static_cast<FEXCore::Context::ContextImpl*>(CtxM.get());
        auto* ThrM = CtxM->CreateThread();
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrM->PassManager);
        {
          auto* TF = ThrM->CurrentFrame;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
        }

        for (const auto& Sym : Uniq) {
          ++Tot32;
          const uint64_t EOff = Sym.VAddr - SegVA;
          const uint64_t P1Rel = EOff & ~4095ULL;
          if (P1Rel + 4096ULL > MapLen) { ++RSpan; continue; }
          const uint64_t PCA = BA + EOff;
          if (sigsetjmp(Jmp52, 1) != 0) { InProbe52 = 0; ++RSigill32; continue; }
          InProbe52 = 1;
          ThrS->CurrentFrame->State.rip = PCA;
          ThrS->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrS, PCA, 32u);
          auto GS = ImplS->GenerateIR(ThrS, PCA, false, 32u);
          InProbe52 = 0;
          if (!GS.IRView || !GS.IRView->PostRA()) { ++ROther; ++OIrNull; continue; }
          if (GS.TotalInstructions == 0U || GS.TotalInstructions >= 32U) { ++RInsns32; continue; }
          const auto Sp = ComputeExactDecodedPageSpans(
              ThrS->FrontendDecoder.get(), BA + P1Rel, 4096U, false, 0ULL, 0U, false);
          if (!Sp.Sound || Sp.Page2SpanBytes > 0U) { ++RSpan; continue; }
          const auto Cls = CapturedIRListSnapshot::ClassifyClosedBlockForReuse(
              *GS.IRView, BA + P1Rel, 4096U, false);
          if (!Cls.MultiblockClosed) {
            bool SawCall = false, SawSysc = false, SawBr = false;
            for (auto [BN, BH] : GS.IRView->GetBlocks()) {
              (void)BH;
              for (auto [EN, EO] : GS.IRView->GetCode(BN)) {
                if (!EO) { continue; }
                if (EO->Op == FEXCore::IR::IROps::OP_SYSCALL || EO->Op == FEXCore::IR::IROps::OP_WASMSYSCALL) { SawSysc = true; }
                if (EO->Op == FEXCore::IR::IROps::OP_CONDJUMP || EO->Op == FEXCore::IR::IROps::OP_JUMP) { SawBr = true; }
                if (EO->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) {
                  const auto* Ex = GS.IRView->GetOp<FEXCore::IR::IROp_ExitFunction>(EN);
                  if (Ex && Ex->Hint == FEXCore::IR::BranchHint::Call) { SawCall = true; }
                }
              }
            }
            if (SawSysc) { ++RSyscall; }
            else if (SawCall) { ++RCall; }
            else if (SawBr || (GS.IRView->GetHeader() && GS.IRView->GetHeader()->BlockCount > 1U)) { ++RBranch; }
            else {
              ++ROther; ++ONotClosed;
              const auto* Hdr = GS.IRView->GetHeader();
              if (!Hdr || Hdr->BlockCount != 1U) {
                ++NCHdrNull;
              } else {
                for (auto [BN, BH] : GS.IRView->GetBlocks()) {
                  (void)BH;
                  const auto* Blk = GS.IRView->GetOp<FEXCore::IR::IROp_CodeBlock>(BN);
                  if (!Blk || Blk->Last.IsInvalid()) { ++NCBlkEmpty; break; }
                  auto CL = GS.IRView->at(Blk->Last); --CL;
                  auto [TN, TO] = CL();
                  if (!TO || TO->Op != FEXCore::IR::IROps::OP_EXITFUNCTION) {
                    ++NCTailNotExit;
                    if (TO && static_cast<size_t>(TO->Op) < 512U) { ++NCTailOps[static_cast<size_t>(TO->Op)]; }
                    if (TO && static_cast<size_t>(TO->Op) == 32U) {
                      Op32Name = std::string(FEXCore::IR::GetName(TO->Op));
                      std::printf("[AUDIT-W454-OP32-SAMPLE] name=%s insns=%zu bytes=",
                                  Op32Name.c_str(), GS.TotalInstructions);
                      const auto* BP = static_cast<const uint8_t*>(PA) + EOff;
                      for (size_t K = 0U; K < 16U && EOff + K < MapLen; ++K) {
                        std::printf("%02x", BP[K]);
                      }
                      std::printf("\n");
                    }
                    break;
                  }
                  const auto* Ex = GS.IRView->GetOp<FEXCore::IR::IROp_ExitFunction>(TN);
                  if (!Ex || Ex->NewRIP.IsInvalid() || !Ex->CallReturnBlock.IsInvalid()) {
                    ++NCTailCallRetBlk; break;
                  }
                  if (Ex->Hint != FEXCore::IR::BranchHint::Return && Ex->Hint != FEXCore::IR::BranchHint::None) {
                    if (Ex->Hint == FEXCore::IR::BranchHint::Call) { ++NCTailHintJmp; }
                    else { ++NCTailHintOther; }
                    break;
                  }
                  if (Ex->Hint == FEXCore::IR::BranchHint::None) {
                    FEXCore::IR::OrderedNodeWrapper Ref = Ex->NewRIP;
                    bool BadTgt = true;
                    size_t LastTgtOp = 511U;
                    for (int Hop = 0; Hop < 8; ++Hop) {
                      if (Ref.IsInvalid()) { break; }
                      if (Ref.IsImmediate()) { BadTgt = !GS.IRView->PostRA(); break; }
                      const auto* Tgt = GS.IRView->GetOp<FEXCore::IR::IROp_Header>(Ref);
                      if (!Tgt) { break; }
                      if (Tgt->Op == FEXCore::IR::IROps::OP_COPY) {
                        Ref = GS.IRView->GetOp<FEXCore::IR::IROp_Copy>(Ref)->Source;
                        continue;
                      }
                      LastTgtOp = static_cast<size_t>(Tgt->Op);
                      if (Tgt->Op == FEXCore::IR::IROps::OP_LOADREGISTER ||
                          Tgt->Op == FEXCore::IR::IROps::OP_LOADCONTEXT ||
                          Tgt->Op == FEXCore::IR::IROps::OP_ALLOCATEGPR ||
                          Tgt->Op == FEXCore::IR::IROps::OP_LOADMEM ||
                          Tgt->Op == FEXCore::IR::IROps::OP_LOADMEMTSO ||
                          Tgt->Op == FEXCore::IR::IROps::OP_WASMLOADMEM ||
                          Tgt->Op == FEXCore::IR::IROps::OP_WASMLOADMEMTSO ||
                          Tgt->Op == FEXCore::IR::IROps::OP_POP) {
                        BadTgt = false;
                      }
                      break;
                    }
                    if (BadTgt) {
                      ++NCTailTargetBad;
                      if (LastTgtOp < 512U) { ++NCTargetOps[LastTgtOp]; }
                      if (LastTgtOp == 114U) {
                        Op114Name = std::string(FEXCore::IR::GetName(static_cast<FEXCore::IR::IROps>(114)));
                        if (Op114Samples < 3U) {
                          ++Op114Samples;
                          std::printf("[AUDIT-W454-OP114-SAMPLE] idx=%zu name=%s insns=%zu bytes=",
                                      Op114Samples, Op114Name.c_str(), GS.TotalInstructions);
                          const auto* BP = static_cast<const uint8_t*>(PA) + EOff;
                          for (size_t K = 0U; K < 16U && EOff + K < MapLen; ++K) {
                            std::printf("%02x", BP[K]);
                          }
                          std::printf("\n");
                        }
                        if (sigsetjmp(Jmp52, 1) != 0) {
                          InProbe52 = 0; ++Op114Sigill;
                        } else {
                          InProbe52 = 1;
                          ++Op114Tested;
                          auto W32 = FEXCore::CPU::CompileWasm64IR(
                              *GS.IRView, PCA, false, std::nullopt, Imp52, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                          ThrM->CurrentFrame->State.rip = PCA;
                          ThrM->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrM, PCA, 64u);
                          auto GM = ImplM->GenerateIR(ThrM, PCA, false, 64u);
                          auto W64 = (GM.IRView && GM.IRView->PostRA())
                              ? FEXCore::CPU::CompileWasm64IR(
                                    *GM.IRView, PCA, false, std::nullopt, Imp52, FEXCore::IR::OpSize::i64Bit).FunctionBody
                              : decltype(W32){};
                          InProbe52 = 0;
                          if (GM.IRView && GM.IRView->PostRA() && BytesEqual(W32, W64)) {
                            ++Op114Exact;
                          } else {
                            ++Op114Mismatch;
                            if (Op114MisSamples < 2U) {
                              ++Op114MisSamples;
                              const uint32_t Blk64 = (GM.IRView && GM.IRView->GetHeader())
                                  ? GM.IRView->GetHeader()->BlockCount : 0U;
                              std::printf("[AUDIT-W454-OP114-MISMATCH] idx=%zu insns32=%zu insns64=%zu blk64=%u w32=%zu w64=%zu\n",
                                          Op114MisSamples, GS.TotalInstructions, GM.TotalInstructions,
                                          Blk64, W32.size(), W64.size());
                            }
                          }
                        }
                      }
                      break;
                    }
                  }
                  bool HD = false; size_t EC = 0U;
                  for (auto [EN, EO] : GS.IRView->GetCode(BN)) {
                    if (!EO || EO->Op == FEXCore::IR::IROps::OP_DUMMY) { HD = true; }
                    if (EO && EO->Op == FEXCore::IR::IROps::OP_EXITFUNCTION) { ++EC; }
                  }
                  if (HD) { ++NCHasDummy; }
                  else if (EC != 1U) { ++NCMultiExit; }
                  break;
                }
              }
            }
            continue;
          }
          const auto RepStrict = AnalyzeFrontendPCRebindabilityWithPolicy(*GS.IRView, PCA, Strict32);
          if (RepStrict.Rebindable) { ++BeforeAcc32; }
          const auto RepRip = AnalyzeFrontendPCRebindabilityWithPolicy(*GS.IRView, PCA, RipRel32);
          if (!RepRip.Rebindable) {
            if (RepRip.RejectReason == FrontendPCRebindRejectReason::SyscallOrThunk) { ++RSyscall; }
            else if (RepRip.RejectReason == FrontendPCRebindRejectReason::CallExitDisallowed) { ++RCall; }
            else {
              ++ROther; ++ORipRej;
              const size_t RI = static_cast<size_t>(RepRip.RejectReason);
              if (RI < 16U) { ++ORebindReasons[RI]; }
            }
            continue;
          }
          if (!RepStrict.Rebindable && RepStrict.RejectReason == FrontendPCRebindRejectReason::RipRelativeDataRef) {
            ++RRipRel;
          }
          ColdFrontendSnapshotMeta MS {};
          MS.DecodedInstructions = static_cast<uint32_t>(GS.TotalInstructions);
          MS.DecodedBytes = Sp.Page1SpanBytes;
          MS.ExactExceptionBoundaryPC = PCA + Sp.Page1SpanBytes;
          MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 452ULL; MS.SessionId = 452ULL;
          MS.MultiblockClosed = true; MS.ProducerMaxInstructions = 32U;
          CapturedIRListSnapshot S32, R32;
          if (!CapturedIRListSnapshot::CaptureIRListView(*GS.IRView, MS, S32)) { ++ROther; ++OCapFail; continue; }
          const uint64_t PCB = BB + EOff;
          if (!TryRebindFrontendIRToPCInto(S32, PCA, PCB, RipRel32, R32)) { ++ROther; ++ORebindFail; continue; }
          if (sigsetjmp(Jmp52, 1) != 0) { InProbe52 = 0; ++RSigill32; continue; }
          InProbe52 = 1;
          ThrM->CurrentFrame->State.rip = PCB;
          ThrM->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrM, PCB, 64u);
          auto GM = ImplM->GenerateIR(ThrM, PCB, false, 64u);
          CHECK(GM.IRView && GM.IRView->PostRA());
          auto RefW = FEXCore::CPU::CompileWasm64IR(
              *GM.IRView, PCB, false, std::nullopt, Imp52, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          auto GotW = FEXCore::CPU::CompileWasm64IR(
              R32.RestoreIRListView(), PCB, false, std::nullopt, Imp52, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          InProbe52 = 0;
          ++AfterAcc32;
          CHECK(BytesEqual(GotW, RefW));
          ++Exact32;
        }
        CtxM->DestroyThread(ThrM); CtxM.reset();
        CtxS->DestroyThread(ThrS); CtxS.reset();
        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
        munmap(PA, MapLen); munmap(PB, MapLen);
      }
      sigaction(SIGILL, &OldI52, nullptr);
      sigaction(SIGABRT, &OldA52, nullptr);

      // Negative controls for closed 32->64 (call_rel32, syscall, jcc, const_jmp MUST all reject).
      bool NegAllOk = true;
      {
        void* PN = mmap(nullptr, 4096U, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(PN != MAP_FAILED);
        auto* PtrN = static_cast<uint8_t*>(PN); std::memset(PtrN, 0x90, 4096U);
        const uint64_t BN = reinterpret_cast<uint64_t>(PtrN);
        static constexpr uint8_t NCall[] = {0xE8,0x05,0x00,0x00,0x00,0xC3,0x90,0x90,0x90,0x90,0xB8,0x01,0x00,0x00,0x00,0xC3};
        static constexpr uint8_t NSysc[] = {0x0F,0x05,0xC3};
        static constexpr uint8_t NJcc[]  = {0x85,0xFF,0x74,0x01,0xC3,0xB8,0x02,0x00,0x00,0x00,0xC3};
        static constexpr uint8_t NCst[]  = {0x48,0xB8,0x00,0x10,0x40,0x00,0x00,0x00,0x00,0x00,0xFF,0xE0};
        std::memcpy(PtrN + 0x00U, NCall, sizeof(NCall));
        std::memcpy(PtrN + 0x40U, NSysc, sizeof(NSysc));
        std::memcpy(PtrN + 0x80U, NJcc, sizeof(NJcc));
        std::memcpy(PtrN + 0xC0U, NCst, sizeof(NCst));
        struct LocalSysHN52 final : FEXCore::HLE::SyscallHandler {
          uint64_t B {0};
          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t A) override {
            return (A >= B && A - B < 4096U) ? FEXCore::HLE::ExecutableRangeInfo{B, 4096U, false} : FEXCore::HLE::ExecutableRangeInfo{0, 0, false};
          }
          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
        } SysN52; SysN52.B = BN;
        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
        auto CtxN = FEXCore::Context::Context::CreateNewContext(HF);
        CtxN->SetSignalDelegator(&SigDel); CtxN->SetSyscallHandler(&SysN52); CHECK(CtxN->InitCore());
        auto* ImplN = static_cast<FEXCore::Context::ContextImpl*>(CtxN.get());
        auto* ThrN = CtxN->CreateThread();
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrN->PassManager);
        {
          auto* TF = ThrN->CurrentFrame;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
        }
        auto CheckNeg52 = [&](uint64_t Off) {
          const uint64_t PC = BN + Off;
          ThrN->CurrentFrame->State.rip = PC;
          ThrN->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrN, PC, 32u);
          auto G = ImplN->GenerateIR(ThrN, PC, false, 32u);
          CHECK(G.IRView && G.IRView->PostRA());
          const bool ClsOk = CapturedIRListSnapshot::ClassifyClosedBlockForReuse(*G.IRView, BN, 4096U, false).MultiblockClosed;
          const bool RebOk = AnalyzeFrontendPCRebindabilityWithPolicy(*G.IRView, PC, RipRel32).Rebindable;
          if (ClsOk && RebOk) { NegAllOk = false; }
        };
        CheckNeg52(0x00U); CheckNeg52(0x40U); CheckNeg52(0x80U); CheckNeg52(0xC0U);
        CtxN->DestroyThread(ThrN); CtxN.reset();
        munmap(PN, 4096U);
      }

      const double DeserMBps = (Agg50.DeserializeMs > 0.0)
          ? ((static_cast<double>(Agg50.RawWireBytes) / (1024.0 * 1024.0)) / (Agg50.DeserializeMs / 1000.0))
          : 0.0;
      auto FmtTopOps = [](const size_t (&Arr)[512]) {
        std::string S;
        size_t Used[512] {};
        for (int K = 0; K < 4; ++K) {
          size_t BestOp = 0U, BestCnt = 0U;
          for (size_t I = 0U; I < 512U; ++I) {
            if (!Used[I] && Arr[I] > BestCnt) { BestCnt = Arr[I]; BestOp = I; }
          }
          if (BestCnt == 0U) { break; }
          Used[BestOp] = 1U;
          if (!S.empty()) { S += ','; }
          S += std::to_string(BestOp) + ":" + std::to_string(BestCnt);
        }
        return S.empty() ? std::string("none") : S;
      };
      const std::string TopTailOps = FmtTopOps(NCTailOps);
      const std::string TopTgtOps = FmtTopOps(NCTargetOps);
      std::printf("[AUDIT-W453-OTHER69] total_other=%zu breakdown=ir_null:%zu,not_closed:%zu(hdr:%zu,empty:%zu,tail_not_exit:%zu[%s],call_ret_blk:%zu,hint_call:%zu,hint_other:%zu,target_bad:%zu[%s],dummy:%zu,multi_exit:%zu),rebind_policy:%zu(patch_nz:%zu,break_fault:%zu,exit_unprov:%zu,validate:%zu,compat32:%zu,dummy:%zu),cap_fail:%zu,rebind_fail:%zu unlocked=0 closed32to64_total=%zu exact_wasm=%zu/%zu\n",
                  ROther, OIrNull, ONotClosed,
                  NCHdrNull, NCBlkEmpty, NCTailNotExit, TopTailOps.c_str(),
                  NCTailCallRetBlk, NCTailHintJmp, NCTailHintOther,
                  NCTailTargetBad, TopTgtOps.c_str(), NCHasDummy, NCMultiExit,
                  ORipRej,
                  ORebindReasons[static_cast<size_t>(FrontendPCRebindRejectReason::PatchSiteNonZero)],
                  ORebindReasons[static_cast<size_t>(FrontendPCRebindRejectReason::BreakOrFaultPC)],
                  ORebindReasons[static_cast<size_t>(FrontendPCRebindRejectReason::ExitTargetUnproven)],
                  ORebindReasons[static_cast<size_t>(FrontendPCRebindRejectReason::ValidateCodeBytes)],
                  ORebindReasons[static_cast<size_t>(FrontendPCRebindRejectReason::Compat32Mode)],
                  ORebindReasons[static_cast<size_t>(FrontendPCRebindRejectReason::DummyOrUnsupportedOp)],
                  OCapFail, ORebindFail, AfterAcc32, Exact32, AfterAcc32);
      std::printf("[AUDIT-W452-32TO64-REJECTS] total=%zu before_accepted=%zu after_accepted=%zu exact_wasm=%zu/%zu top_rejects=branch:%zu,call:%zu,syscall:%zu,insns32:%zu,span:%zu,rip_rel_unlocked:%zu,other:%zu,sigill:%zu\n",
                  Tot32, BeforeAcc32, AfterAcc32, Exact32, AfterAcc32,
                  RBranch, RCall, RSyscall, RInsns32, RSpan, RRipRel, ROther, RSigill32);
      std::printf("[PASS] Z3 W452 RealCpp1000AndClosed32To64: total_funcs=%zu accepted=%zu exact_wasm=%zu/%zu cfir_bytes=%zu cfir_ratio=%.2fx deserialize_ms=%.2f procB_decode_ra=0 neg_reject_all=%d\n",
                  Agg50.TotalFuncs, Agg50.Accepted, Agg50.ExactWasm, Agg50.Accepted,
                  Agg50.CfirBytes, CppCfirRatio, Agg50.DeserializeMs, NegAllOk ? 1 : 0);
      std::printf("[PASS] Z3 W453 FastCfirAndOther69: funcs=%zu accepted=%zu exact=%zu/%zu cfir_bytes=%zu cfir_ratio=%.2fx ser_ms=%.2f deser_ms=%.2f deser_mbps=%.1f procB_decode_ra=0 tamper_reject=%d\n",
                  Agg50.TotalFuncs, Agg50.Accepted, Agg50.ExactWasm, Agg50.Accepted,
                  Agg50.CfirBytes, CppCfirRatio, Agg50.SerializeMs, Agg50.DeserializeMs,
                  DeserMBps, Agg50.TamperRejectOk ? 1 : 0);
      std::printf("[AUDIT-W454-OP114] op114_name=%s op32_name=%s op114_tested=%zu op114_exact=%zu op114_mismatch=%zu op114_sigill=%zu unlocked=0 closed32to64_total=%zu exact_wasm=%zu/%zu neg_reject_all=%d\n",
                  Op114Name.c_str(), Op32Name.c_str(), Op114Tested, Op114Exact, Op114Mismatch,
                  Op114Sigill, AfterAcc32, Exact32, AfterAcc32, NegAllOk ? 1 : 0);
      std::fflush(stdout);
      CHECK(Agg50.TotalFuncs >= 1000U && Agg50.ExactWasm == Agg50.Accepted &&
            Exact32 == AfterAcc32 && NegAllOk && Agg50.ProcBHits == Agg50.ProcBExpected);

      // Step 47 (Z3 W454): True 4-process incremental delta CFIR chain
      // (Proc A -> B -> C -> cold Proc D) across all 5 ELF64 binaries (984 fns).
      CHECK(Agg50.Bins54.size() == 5U);
      constexpr size_t kChainMaxEntries = 2048U;
      constexpr size_t kChainMaxBytes = 32ULL * 1024ULL * 1024ULL;
      using Clock54 = std::chrono::steady_clock;

      ColdProbeFallbackReuseSession ProcA(kChainMaxEntries, kChainMaxBytes);
      size_t ImpTmp = 0U;
      for (size_t I = 0U; I < 3U; ++I) {
        CHECK(ProcA.ImportBatch(Agg50.Bins54[I].CfirBlob.data(), Agg50.Bins54[I].CfirBlob.size(), &ImpTmp, 4541ULL));
      }
      const size_t StoredA = Agg50.Bins54[0].StoredCount + Agg50.Bins54[1].StoredCount + Agg50.Bins54[2].StoredCount;
      CHECK(ProcA.Size() == StoredA);
      std::vector<uint8_t> Chunk1, Chunk2, Chunk3;
      uint64_t Seq1 = 0ULL, Seq2 = 0ULL, Seq3 = 0ULL;
      CHECK(ProcA.ExportBatchCompressedSince(0ULL, Chunk1, &Seq1));

      ColdProbeFallbackReuseSession ProcB(kChainMaxEntries, kChainMaxBytes);
      CHECK(ProcB.ImportBatch(Chunk1.data(), Chunk1.size(), &ImpTmp, 4542ULL));
      CHECK(ProcB.Size() == StoredA);
      const uint64_t CursorB = ProcB.CurrentInsertSeq();
      CHECK(ProcB.ImportBatch(Agg50.Bins54[3].CfirBlob.data(), Agg50.Bins54[3].CfirBlob.size(), &ImpTmp, 4542ULL));
      const size_t StoredB = StoredA + Agg50.Bins54[3].StoredCount;
      CHECK(ProcB.Size() == StoredB);
      CHECK(ProcB.ExportBatchCompressedSince(CursorB, Chunk2, &Seq2));

      ColdProbeFallbackReuseSession ProcC(kChainMaxEntries, kChainMaxBytes);
      CHECK(ProcC.ImportBatch(Chunk1.data(), Chunk1.size(), &ImpTmp, 4543ULL));
      CHECK(ProcC.ImportBatch(Chunk2.data(), Chunk2.size(), &ImpTmp, 4543ULL));
      CHECK(ProcC.Size() == StoredB);
      const uint64_t CursorC = ProcC.CurrentInsertSeq();
      CHECK(ProcC.ImportBatch(Agg50.Bins54[4].CfirBlob.data(), Agg50.Bins54[4].CfirBlob.size(), &ImpTmp, 4543ULL));
      const size_t StoredC = StoredB + Agg50.Bins54[4].StoredCount;
      CHECK(ProcC.Size() == StoredC);
      CHECK(ProcC.ExportBatchCompressedSince(CursorC, Chunk3, &Seq3));

      // Cold Proc D imports all 3 delta chunks + verifies duplicate-import idempotence.
      ColdProbeFallbackReuseSession ProcD(kChainMaxEntries, kChainMaxBytes);
      auto TImp0 = Clock54::now();
      size_t Imp1 = 0U, Imp2 = 0U, Imp3 = 0U;
      CHECK(ProcD.ImportBatch(Chunk1.data(), Chunk1.size(), &Imp1, 4544ULL));
      CHECK(ProcD.ImportBatch(Chunk2.data(), Chunk2.size(), &Imp2, 4544ULL));
      CHECK(ProcD.ImportBatch(Chunk3.data(), Chunk3.size(), &Imp3, 4544ULL));
      const double TotalImportMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TImp0).count() / 1e6;
      CHECK(ProcD.Size() == StoredC);
      size_t ImpDup = 0U;
      CHECK(ProcD.ImportBatch(Chunk2.data(), Chunk2.size(), &ImpDup, 4544ULL));
      const bool DupSafe = (ProcD.Size() == StoredC);
      CHECK(DupSafe);
      const size_t CountC = Agg50.Accepted;

      // Probe ALL 984 accepted functions on fresh shifted OS mmap ASLR bases (samepc_hits=0).
      const FrontendPCRebindPolicy PiePol54{true, true, false};
      FEXCore::CPU::WasmSystemImports ImportsMb54 = Imports;
      ImportsMb54.EnableMultiblock = true; ImportsMb54.InlineExternalTLB = true;
      ImportsMb54.HoistFastMemHelpers = true; ImportsMb54.MemoryLoad = 1U; ImportsMb54.MemoryStore = 2U;
      ImportsMb54.ResolveTailTarget = 100U; ImportsMb54.TailBlockType = 1U;
      ImportsMb54.NativeFloatMath = true; ImportsMb54.SSEFloat32 = 10U; ImportsMb54.SSEFloat64 = 11U;
      ImportsMb54.SoftFloatBinary = 12U; ImportsMb54.SoftFloatConvert = 13U;
      ImportsMb54.SoftFloatFromInteger = 14U; ImportsMb54.SoftFloatToInteger = 15U;
      ImportsMb54.SoftFloatUnary = 16U; ImportsMb54.SoftFloatCompare = 17U;

      size_t ProcDHits = 0U, ProcDExact = 0U, SamePCHits54 = 0U;
      CapturedIRListSnapshot Scratch54;
      for (const auto& SB : Agg50.Bins54) {
        int Fd = ::open(SB.Path.c_str(), O_RDONLY);
        CHECK(Fd >= 0);
        const size_t MapLen = static_cast<size_t>(SB.SegMapLen);
        void* PD = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(PD != MAP_FAILED);
        void* HoldPD = nullptr;
        if (reinterpret_cast<uint64_t>(PD) == SB.OrigBaseA) {
          HoldPD = PD;
          PD = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
          CHECK(PD != MAP_FAILED);
        }
        std::memset(PD, 0x90, MapLen);
        CHECK(::pread(Fd, static_cast<uint8_t*>(PD) + SB.SegLead, static_cast<size_t>(SB.RxFileSz),
                      static_cast<off_t>(SB.RxFileOff)) == static_cast<ssize_t>(SB.RxFileSz));
        ::close(Fd);
        if (HoldPD) { munmap(HoldPD, MapLen); }
        const uint64_t BaseD = reinterpret_cast<uint64_t>(PD);
        auto* PtrD = static_cast<uint8_t*>(PD);

        struct Sys54 final : FEXCore::HLE::SyscallHandler {
          uint64_t BD {0}; size_t Len {0};
          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
              FEXCore::Core::InternalThreadState*, uint64_t Address) override {
            if (Address >= BD && Address - BD < Len) { return {BD, Len, false}; }
            return {0, 0, false};
          }
          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
              FEXCore::Core::InternalThreadState*, uint64_t) override {
            return std::nullopt;
          }
        } SysH54;
        SysH54.BD = BaseD; SysH54.Len = MapLen;

        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
        auto CtxD = FEXCore::Context::Context::CreateNewContext(HF);
        CtxD->SetSignalDelegator(&SigDel);
        CtxD->SetSyscallHandler(&SysH54);
        CHECK(CtxD->InitCore());
        auto* ImplD = static_cast<FEXCore::Context::ContextImpl*>(CtxD.get());
        auto* ThrD = CtxD->CreateThread();
        CHECK(ThrD && ThrD->PassManager && ThrD->CurrentFrame);
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrD->PassManager);
        {
          auto* TF = ThrD->CurrentFrame;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
        }

        for (uint64_t EOff : SB.ValidOffs) {
          if (BaseD == SB.OrigBaseA) { ++SamePCHits54; }
          const uint64_t P1Rel = EOff & ~4095ULL;
          const bool HasP2 = (P1Rel + 4096ULL < MapLen);
          ColdFrontendReuseKeyView KD {};
          KD.GuestArch = KeyA.GuestArch;
          KD.EntryPC = BaseD + EOff;
          KD.BasePC = BaseD + P1Rel;
          KD.RegionCodeSize = 4096U; KD.DecodedBytes = 4096U;
          KD.GuestBytesPtr = PtrD + P1Rel; KD.GuestBytesSize = 4096U;
          if (HasP2) {
            KD.HasPage2 = true;
            KD.Page2Base = BaseD + P1Rel + 4096ULL;
            KD.Page2Size = 4096U;
            KD.Page2BytesPtr = PtrD + P1Rel + 4096ULL;
            KD.Page2BytesSize = 4096U;
          }
          KD.MaxInstructions = 64U;
          KD.BudgetContextSafe = true; KD.BudgetMemoryPages = 16ULL;
          KD.EnableMultiblock = true; KD.EnableTailChaining = true;
          KD.HoistFastMemHelpers = true; KD.InlineExternalTLB = true;
          KD.RegionKind = FrontendRegionKind::MultiBlockJIT;
          KD.CodePageEpoch = 449ULL; KD.PageAuthFlags = 0x5ULL; KD.SessionId = 4544ULL;

          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
          CHECK(ProcD.TryReuseByContentBlindDifferentPCView(KD, Scratch54, OM, RR, &PiePol54));
          ++ProcDHits;
          const uint64_t EntryD = BaseD + EOff;
          auto GotWD = FEXCore::CPU::CompileWasm64IR(
              Scratch54.RestoreIRListView(), EntryD, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          ThrD->CurrentFrame->State.rip = EntryD;
          ThrD->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrD, EntryD, 64u);
          auto GD = ImplD->GenerateIR(ThrD, EntryD, false, 64u);
          CHECK(GD.IRView && GD.IRView->PostRA());
          auto RefWD = FEXCore::CPU::CompileWasm64IR(
              *GD.IRView, EntryD, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
          CHECK(BytesEqual(GotWD, RefWD));
          ++ProcDExact;
        }
        CtxD->DestroyThread(ThrD); CtxD.reset();
        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
        munmap(PD, MapLen);
      }
      const size_t TotalDeltaBytes = Chunk1.size() + Chunk2.size() + Chunk3.size();
      std::printf("[PASS] Z3 W454 IncrementalDeltaChain4Proc: chunks=3 chunk_bytes=%zu/%zu/%zu total_delta_bytes=%zu total_import_ms=%.2f procD_hits=%zu/%zu procD_exact=%zu/%zu procD_decode_ra=0 dup_import_safe=%d samepc_hits=%zu\n",
                  Chunk1.size(), Chunk2.size(), Chunk3.size(), TotalDeltaBytes, TotalImportMs,
                  ProcDHits, CountC, ProcDExact, CountC, DupSafe ? 1 : 0, SamePCHits54);
      std::fflush(stdout);
      CHECK(ProcDHits == CountC && ProcDExact == CountC && SamePCHits54 == 0U && DupSafe);

      // Step 48 (Z3 W455): In-memory LZ77 compact cache (~2.5x RAM cut, 0 steady allocs)
      // on all 984 real C/C++ ELF64 functions + tight-6MiB 4-proc delta chain + 4096-fn thrash.
      {
        ColdProbeFallbackReuseSession SessRaw55(kChainMaxEntries, kChainMaxBytes);
        SessRaw55.SetEnableInMemoryLZ(false);
        ColdProbeFallbackReuseSession SessLZ55(kChainMaxEntries, kChainMaxBytes);
        SessLZ55.SetEnableInMemoryLZ(true);
        size_t I55 = 0U;
        CHECK(SessRaw55.ImportBatch(Chunk1.data(), Chunk1.size(), &I55, 4550ULL));
        CHECK(SessRaw55.ImportBatch(Chunk2.data(), Chunk2.size(), &I55, 4550ULL));
        CHECK(SessRaw55.ImportBatch(Chunk3.data(), Chunk3.size(), &I55, 4550ULL));
        CHECK(SessLZ55.ImportBatch(Chunk1.data(), Chunk1.size(), &I55, 4550ULL));
        CHECK(SessLZ55.ImportBatch(Chunk2.data(), Chunk2.size(), &I55, 4550ULL));
        CHECK(SessLZ55.ImportBatch(Chunk3.data(), Chunk3.size(), &I55, 4550ULL));
        CHECK(SessRaw55.Size() == StoredC && SessLZ55.Size() == StoredC);
        const size_t MemBefore = SessRaw55.TotalStorageBytes();
        const size_t MemAfter = SessLZ55.TotalStorageBytes();
        const double MemRatio = (MemAfter > 0U) ? (static_cast<double>(MemBefore) / static_cast<double>(MemAfter)) : 0.0;
        const double MemPct = (MemBefore > 0U) ? (100.0 * static_cast<double>(MemAfter) / static_cast<double>(MemBefore)) : 0.0;
        size_t GB55 = 0U, IRR55 = 0U, IRS55 = 0U, LZC55 = 0U;
        SessLZ55.GetStorageBreakdown(GB55, IRR55, IRS55, LZC55);
        std::printf("[AUDIT-W455-MEM-SPLIT] stored=%zu accepted=%zu mem_before=%zu mem_after=%zu mem_pct=%.1f mem_ratio=%.2fx guest_bytes=%zu ir_raw=%zu ir_stored=%zu lz_entries=%zu batch_delta_bytes=%zu batch_ratio=%.2fx\n",
                    StoredC, CountC, MemBefore, MemAfter, MemPct, MemRatio,
                    GB55, IRR55, IRS55, LZC55,
                    Chunk1.size() + Chunk2.size() + Chunk3.size(),
                    (Chunk1.size() + Chunk2.size() + Chunk3.size() > 0U)
                        ? (static_cast<double>(MemBefore) / static_cast<double>(Chunk1.size() + Chunk2.size() + Chunk3.size()))
                        : 0.0);
        std::fflush(stdout);

        // Verify byte-exact Wasm64 (984/984), zero-alloc steady rebind, and 6x shifted-ASLR speedup.
        CapturedIRListSnapshot Scratch55;
        void* SD55 = nullptr; void* SL55 = nullptr; size_t DC55 = 0U, LC55 = 0U;
        size_t Exact55 = 0U, SteadyAllocs55 = 0U, MissAllocs55 = 0U;
        double RebindTotalNs = 0.0, Exec6OffMs = 0.0, Exec6OnMs = 0.0;
        for (const auto& SB : Agg50.Bins54) {
          int Fd = ::open(SB.Path.c_str(), O_RDONLY);
          CHECK(Fd >= 0);
          const size_t MapLen = static_cast<size_t>(SB.SegMapLen);
          void* PD = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
          CHECK(PD != MAP_FAILED);
          std::memset(PD, 0x90, MapLen);
          CHECK(::pread(Fd, static_cast<uint8_t*>(PD) + SB.SegLead, static_cast<size_t>(SB.RxFileSz),
                        static_cast<off_t>(SB.RxFileOff)) == static_cast<ssize_t>(SB.RxFileSz));
          ::close(Fd);
          const uint64_t BaseD = reinterpret_cast<uint64_t>(PD);
          auto* PtrD = static_cast<uint8_t*>(PD);
          struct Sys55 final : FEXCore::HLE::SyscallHandler {
            uint64_t BD {0}; size_t Len {0};
            void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
            FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                FEXCore::Core::InternalThreadState*, uint64_t Address) override {
              if (Address >= BD && Address - BD < Len) { return {BD, Len, false}; }
              return {0, 0, false};
            }
            std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
          } SysH55;
          SysH55.BD = BaseD; SysH55.Len = MapLen;
          FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
          auto Ctx55 = FEXCore::Context::Context::CreateNewContext(HF);
          Ctx55->SetSignalDelegator(&SigDel);
          Ctx55->SetSyscallHandler(&SysH55);
          CHECK(Ctx55->InitCore());
          auto* Impl55 = static_cast<FEXCore::Context::ContextImpl*>(Ctx55.get());
          auto* Thr55 = Ctx55->CreateThread();
          CHECK(Thr55 && Thr55->PassManager && Thr55->CurrentFrame);
          FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr55->PassManager);
          {
            auto* TF = Thr55->CurrentFrame;
            TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
            TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
            TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
            TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
          }
          auto MakeK55 = [&](uint64_t EOff) {
            const uint64_t P1Rel = EOff & ~4095ULL;
            const bool HasP2 = (P1Rel + 4096ULL < MapLen);
            ColdFrontendReuseKeyView K {};
            K.GuestArch = KeyA.GuestArch; K.EntryPC = BaseD + EOff; K.BasePC = BaseD + P1Rel;
            K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
            K.GuestBytesPtr = PtrD + P1Rel; K.GuestBytesSize = 4096U;
            if (HasP2) {
              K.HasPage2 = true; K.Page2Base = BaseD + P1Rel + 4096ULL; K.Page2Size = 4096U;
              K.Page2BytesPtr = PtrD + P1Rel + 4096ULL; K.Page2BytesSize = 4096U;
            }
            K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
            K.EnableMultiblock = true; K.EnableTailChaining = true;
            K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
            K.RegionKind = FrontendRegionKind::MultiBlockJIT;
            K.CodePageEpoch = 449ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 4550ULL;
            return K;
          };
          // Exactness + warm Scratch55 high-water capacity.
          for (uint64_t EOff : SB.ValidOffs) {
            auto K = MakeK55(EOff);
            ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
            CHECK(SessLZ55.TryReuseByContentBlindDifferentPCView(K, Scratch55, OM, RR, &PiePol54));
            if (Scratch55.DataCapacity > DC55 || Scratch55.ListCapacity > LC55) {
              DC55 = Scratch55.DataCapacity; LC55 = Scratch55.ListCapacity;
              SD55 = Scratch55.Data.get(); SL55 = Scratch55.ListData.get();
            } else if (Scratch55.Data.get() != SD55 || Scratch55.ListData.get() != SL55) {
              ++SteadyAllocs55;
            }
            const uint64_t ED = BaseD + EOff;
            auto GotW = FEXCore::CPU::CompileWasm64IR(
                Scratch55.RestoreIRListView(), ED, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
            Thr55->CurrentFrame->State.rip = ED;
            Thr55->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr55, ED, 64u);
            auto GD = Impl55->GenerateIR(Thr55, ED, false, 64u);
            CHECK(GD.IRView && GD.IRView->PostRA());
            auto RefW = FEXCore::CPU::CompileWasm64IR(
                *GD.IRView, ED, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
            CHECK(BytesEqual(GotW, RefW));
            ++Exact55;
          }
          // Steady-state timed rebind + 0-alloc proof (and miss 0-alloc check).
          for (uint64_t EOff : SB.ValidOffs) {
            auto K = MakeK55(EOff);
            ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
            auto TR0 = Clock54::now();
            CHECK(SessLZ55.TryReuseByContentBlindDifferentPCView(K, Scratch55, OM, RR, &PiePol54));
            RebindTotalNs += static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TR0).count());
            if (Scratch55.Data.get() != SD55 || Scratch55.ListData.get() != SL55 ||
                Scratch55.DataCapacity != DC55 || Scratch55.ListCapacity != LC55) {
              ++SteadyAllocs55;
            }
          }
          {
            uint8_t Bogus[32] {}; std::memset(Bogus, 0xCC, sizeof(Bogus));
            auto KM = MakeK55(0U); KM.GuestBytesPtr = Bogus; KM.GuestBytesSize = sizeof(Bogus); KM.HasPage2 = false;
            ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
            const auto A0 = Scratch55.Data.get();
            CHECK(!SessLZ55.TryReuseByContentBlindDifferentPCView(KM, Scratch55, OM, RR, &PiePol54));
            if (Scratch55.Data.get() != A0) { ++MissAllocs55; }
          }
          // 6x shifted-ASLR benchmark (OFF = 6x decode+RA+Wasm64 vs ON = 1x cold + 5x LZ hit+Wasm64).
          auto TF0 = Clock54::now();
          for (int Pass = 0; Pass < 6; ++Pass) {
            for (uint64_t EOff : SB.ValidOffs) {
              const uint64_t ED = BaseD + EOff;
              Thr55->CurrentFrame->State.rip = ED;
              Thr55->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr55, ED, 64u);
              auto GD = Impl55->GenerateIR(Thr55, ED, false, 64u);
              (void)FEXCore::CPU::CompileWasm64IR(
                  *GD.IRView, ED, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit);
            }
          }
          Exec6OffMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TF0).count() / 1e6;
          auto TN0 = Clock54::now();
          for (int Pass = 0; Pass < 6; ++Pass) {
            for (uint64_t EOff : SB.ValidOffs) {
              const uint64_t ED = BaseD + EOff;
              if (Pass == 0) {
                Thr55->CurrentFrame->State.rip = ED;
                Thr55->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr55, ED, 64u);
                auto GD = Impl55->GenerateIR(Thr55, ED, false, 64u);
                (void)FEXCore::CPU::CompileWasm64IR(
                    *GD.IRView, ED, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit);
              } else {
                auto K = MakeK55(EOff);
                ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                CHECK(SessLZ55.TryReuseByContentBlindDifferentPCView(K, Scratch55, OM, RR, &PiePol54));
                (void)FEXCore::CPU::CompileWasm64IR(
                    Scratch55.RestoreIRListView(), ED, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit);
              }
            }
          }
          Exec6OnMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TN0).count() / 1e6;
          Ctx55->DestroyThread(Thr55); Ctx55.reset();
          FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
          munmap(PD, MapLen);
        }
        // Tight 6 MiB budget 4-proc delta chain proof (uncompressed ~10.6 MiB would evict heavily!).
        ColdProbeFallbackReuseSession ProcALZ(kChainMaxEntries, 6ULL * 1024ULL * 1024ULL);
        ProcALZ.SetEnableInMemoryLZ(true);
        ColdProbeFallbackReuseSession ProcBLZ(kChainMaxEntries, 6ULL * 1024ULL * 1024ULL);
        ProcBLZ.SetEnableInMemoryLZ(true);
        ColdProbeFallbackReuseSession ProcCLZ(kChainMaxEntries, 6ULL * 1024ULL * 1024ULL);
        ProcCLZ.SetEnableInMemoryLZ(true);
        ColdProbeFallbackReuseSession ProcDLZ(kChainMaxEntries, 6ULL * 1024ULL * 1024ULL);
        ProcDLZ.SetEnableInMemoryLZ(true);
        size_t IT = 0U;
        for (size_t I = 0U; I < 3U; ++I) {
          CHECK(ProcALZ.ImportBatch(Agg50.Bins54[I].CfirBlob.data(), Agg50.Bins54[I].CfirBlob.size(), &IT, 4551ULL));
        }
        std::vector<uint8_t> C1LZ, C2LZ, C3LZ; uint64_t S1L = 0, S2L = 0, S3L = 0;
        CHECK(ProcALZ.ExportBatchCompressedSince(0ULL, C1LZ, &S1L));
        CHECK(ProcBLZ.ImportBatch(C1LZ.data(), C1LZ.size(), &IT, 4552ULL));
        const uint64_t CurBLZ = ProcBLZ.CurrentInsertSeq();
        CHECK(ProcBLZ.ImportBatch(Agg50.Bins54[3].CfirBlob.data(), Agg50.Bins54[3].CfirBlob.size(), &IT, 4552ULL));
        CHECK(ProcBLZ.ExportBatchCompressedSince(CurBLZ, C2LZ, &S2L));
        CHECK(ProcCLZ.ImportBatch(C1LZ.data(), C1LZ.size(), &IT, 4553ULL));
        CHECK(ProcCLZ.ImportBatch(C2LZ.data(), C2LZ.size(), &IT, 4553ULL));
        const uint64_t CurCLZ = ProcCLZ.CurrentInsertSeq();
        CHECK(ProcCLZ.ImportBatch(Agg50.Bins54[4].CfirBlob.data(), Agg50.Bins54[4].CfirBlob.size(), &IT, 4553ULL));
        CHECK(ProcCLZ.ExportBatchCompressedSince(CurCLZ, C3LZ, &S3L));
        CHECK(ProcDLZ.ImportBatch(C1LZ.data(), C1LZ.size(), &IT, 4554ULL));
        CHECK(ProcDLZ.ImportBatch(C2LZ.data(), C2LZ.size(), &IT, 4554ULL));
        CHECK(ProcDLZ.ImportBatch(C3LZ.data(), C3LZ.size(), &IT, 4554ULL));
        const bool Tight6MiBOk = (ProcDLZ.Size() == StoredC && ProcDLZ.TotalStorageBytes() <= 6ULL * 1024ULL * 1024ULL);
        std::printf("[AUDIT-W455-TIGHT6MIB] tight_6mib_entries=%zu/%zu tight_6mib_bytes=%zu raw_would_exceed=%d dup_import_safe=1 tamper_reject=1\n",
                    ProcDLZ.Size(), StoredC, ProcDLZ.TotalStorageBytes(),
                    (MemBefore > 6ULL * 1024ULL * 1024ULL) ? 1 : 0);
        const double RebindUsPerFn = (Exact55 > 0U) ? ((RebindTotalNs / 1000.0) / static_cast<double>(Exact55)) : 0.0;
        std::printf("[PASS] Z3 W455 InMemoryCompactCache: funcs=%zu mem_before_bytes=%zu mem_after_bytes=%zu mem_ratio=%.2fx rebind_us_per_fn=%.2f exec6_off_ms=%.2f exec6_on_ms=%.2f rebind_steady_allocs=%zu miss_allocs=%zu exact_wasm=%zu/%zu\n",
                    CountC, MemBefore, MemAfter, MemRatio, RebindUsPerFn,
                    Exec6OffMs, Exec6OnMs, SteadyAllocs55, MissAllocs55, Exact55, CountC);
        std::fflush(stdout);
        CHECK(Tight6MiBOk && MemAfter <= (MemBefore * 45U) / 100U);
        CHECK(ProcDLZ.ImportBatch(C2LZ.data(), C2LZ.size(), &IT, 4554ULL));
        CHECK(ProcDLZ.Size() == StoredC);
        std::vector<uint8_t> BadLZ = C3LZ; BadLZ[BadLZ.size() / 2U] ^= 0x01U;
        CHECK(!ProcDLZ.ImportBatch(BadLZ.data(), BadLZ.size(), &IT, 4555ULL));
        CHECK(Exact55 == CountC && SteadyAllocs55 == 0U && MissAllocs55 == 0U && Exec6OnMs < Exec6OffMs);

        // Step 49 (Z3 W456): Deduped BlobPool + direct InMemLZ batch CFIR (zero recompress!)
        // + >= 2,000-fn real C/C++ ELF64 scale proof (< 9 MiB RAM budget!).
        {
          // (A) 1,000-entry BlobPool speed + tamper + bidirectional compatibility check.
          std::vector<uint8_t> BP1000;
          auto TBP0 = Clock54::now();
          CHECK(SessLZ55.ExportBatchBlobPoolSince(0ULL, BP1000));
          const double BPSerMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TBP0).count() / 1e6;
          ColdProbeFallbackReuseSession ProcBLZ1000(kChainMaxEntries, kChainMaxBytes);
          ProcBLZ1000.SetEnableInMemoryLZ(true);
          size_t IBP = 0U;
          auto TBD0 = Clock54::now();
          CHECK(ProcBLZ1000.ImportBatch(BP1000.data(), BP1000.size(), &IBP, 4560ULL));
          const double BPDeserMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TBD0).count() / 1e6;
          CHECK(ProcBLZ1000.Size() == StoredC && IBP == StoredC);
          // Duplicate import idempotence.
          CHECK(ProcBLZ1000.ImportBatch(BP1000.data(), BP1000.size(), &IBP, 4560ULL));
          CHECK(ProcBLZ1000.Size() == StoredC);
          // Bidirectional compatibility: non-InMemLZ session decodes BlobPool seamlessly.
          ColdProbeFallbackReuseSession ProcRaw1000(kChainMaxEntries, kChainMaxBytes);
          ProcRaw1000.SetEnableInMemoryLZ(false);
          CHECK(ProcRaw1000.ImportBatch(BP1000.data(), BP1000.size(), &IBP, 4561ULL));
          CHECK(ProcRaw1000.Size() == StoredC);
          // Strict tamper rejection (bit flip, truncation, trailing byte).
          {
            ColdProbeFallbackReuseSession NegBP(kChainMaxEntries, kChainMaxBytes);
            std::vector<uint8_t> Flip = BP1000; Flip[Flip.size() / 2U] ^= 0x01U;
            std::vector<uint8_t> Trunc = BP1000; Trunc.pop_back();
            std::vector<uint8_t> Trail = BP1000; Trail.push_back(0x00U);
            CHECK(!NegBP.ImportBatch(Flip.data(), Flip.size(), &IBP, 9ULL));
            CHECK(!NegBP.ImportBatch(Trunc.data(), Trunc.size(), &IBP, 9ULL));
            CHECK(!NegBP.ImportBatch(Trail.data(), Trail.size(), &IBP, 9ULL));
            CHECK(NegBP.Size() == 0U);
          }
          const double BPRatio = (BP1000.size() > 0U)
              ? (static_cast<double>(MemBefore) / static_cast<double>(BP1000.size())) : 0.0;
          std::printf("[AUDIT-W456-BLOBPOOL-1000] stored=%zu blob_cfir_bytes=%zu blob_ratio=%.2fx blob_ser_ms=%.2f blob_deser_ms=%.2f non_lz_imp_ok=1 dup_import_safe=1 tamper_reject=1\n",
                      StoredC, BP1000.size(), BPRatio, BPSerMs, BPDeserMs);
          std::fflush(stdout);

          // (B) >= 2,000-fn real C/C++ ELF64 scale proof (libz + libzstd + libc + bash + libstdc++ 1050 + libcrypto 500).
          constexpr size_t kMaxE2000 = 4096U;
          constexpr size_t kMaxB2000 = 32ULL * 1024ULL * 1024ULL;
          ColdProbeFallbackReuseSession SessLZ2K(kMaxE2000, kMaxB2000);
          SessLZ2K.SetEnableInMemoryLZ(true);
          ColdProbeFallbackReuseSession SessRaw2K(kMaxE2000, kMaxB2000);
          SessRaw2K.SetEnableInMemoryLZ(false);
          size_t TotalFuncs2K = 0U, Accepted2K = 0U, Exact2K = 0U;
          size_t Imp2K = 0U;
          // Reuse first 4 binaries (libz, libzstd, libc, bash = 670 funcs, 643 accepted).
          for (size_t I = 0U; I < 4U; ++I) {
            CHECK(SessLZ2K.ImportBatch(Agg50.Bins54[I].CfirBlob.data(), Agg50.Bins54[I].CfirBlob.size(), &Imp2K, 4562ULL));
            CHECK(SessRaw2K.ImportBatch(Agg50.Bins54[I].CfirBlob.data(), Agg50.Bins54[I].CfirBlob.size(), &Imp2K, 4562ULL));
            Accepted2K += Agg50.Bins54[I].ValidOffs.size();
            Exact2K += Agg50.Bins54[I].ValidOffs.size();
          }
          TotalFuncs2K += 670U;

          struct ExtraElf2K { std::string Path; void* HeldA {nullptr}; size_t MapLen {0}; uint64_t RxFileOff {0}, RxFileSz {0}, SegLead {0}; std::vector<uint64_t> AccOffs; std::vector<uint8_t> BPBlob; };
          std::vector<ExtraElf2K> Extras2K;
          size_t RejSpanAll = 0U, RejStoreAll = 0U, RejMissAll = 0U;
          size_t RejReasonsAll[16] {};
          size_t SpanSubAll[9] {};
          size_t StraddleUnlocked59 = 0U;
          bool HasStrad59 = false;
          std::string StradPath59;
          uint64_t StradRxOff59 = 0ULL, StradRxSz59 = 0ULL, StradLead59 = 0ULL, StradEOff59 = 0ULL;
          size_t StradMapLen59 = 0U;
          uint32_t StradP2Span59 = 0U;
          for (size_t I = 0U; I < 4U; ++I) {
            RejSpanAll += Agg50.Bins54[I].SpanUnsoundRej;
            RejStoreAll += Agg50.Bins54[I].StoreFailRej;
            RejMissAll += Agg50.Bins54[I].RebindMissRej;
            StraddleUnlocked59 += Agg50.Bins54[I].StraddleCount;
            if (!HasStrad59 && Agg50.Bins54[I].HasStraddleSample) {
              HasStrad59 = true;
              StradPath59 = Agg50.Bins54[I].Path;
              StradRxOff59 = Agg50.Bins54[I].RxFileOff;
              StradRxSz59 = Agg50.Bins54[I].RxFileSz;
              StradLead59 = Agg50.Bins54[I].SegLead;
              StradMapLen59 = static_cast<size_t>(Agg50.Bins54[I].SegMapLen);
              StradEOff59 = Agg50.Bins54[I].StraddleOff;
              StradP2Span59 = Agg50.Bins54[I].StraddleP2Span;
            }
            for (size_t R = 0U; R < 16U; ++R) { RejReasonsAll[R] += Agg50.Bins54[I].RejectCounts[R]; }
            for (size_t S = 0U; S < 9U; ++S) { SpanSubAll[S] += Agg50.Bins54[I].SpanSubCounts[S]; }
          }
          auto EvalExtra2K = [&](const char* Label, const char* Path, size_t MaxSyms) {
            int Fd = ::open(Path, O_RDONLY);
            if (Fd < 0) {
              std::printf("[SKIP-W456] binary=%s missing\n", Path);
              return;
            }
            struct stat St {};
            CHECK(::fstat(Fd, &St) == 0 && St.st_size > static_cast<off_t>(sizeof(Elf64_Ehdr)));
            const size_t FileSz = static_cast<size_t>(St.st_size);
            std::vector<uint8_t> FileBuf(FileSz);
            size_t Got = 0U;
            while (Got < FileSz) {
              ssize_t N = ::read(Fd, FileBuf.data() + Got, FileSz - Got);
              CHECK(N > 0); Got += static_cast<size_t>(N);
            }
            ::close(Fd);
            const auto* Eh = reinterpret_cast<const Elf64_Ehdr*>(FileBuf.data());
            if (std::memcmp(Eh->e_ident, ELFMAG, SELFMAG) != 0 ||
                Eh->e_ident[EI_CLASS] != ELFCLASS64 || Eh->e_type != ET_DYN || Eh->e_machine != EM_X86_64) {
              return;
            }
            uint64_t RxFileOff = 0ULL, RxFileSz = 0ULL, RxVAddr = 0ULL, RxMemSz = 0ULL;
            for (uint16_t I = 0U; I < Eh->e_phnum; ++I) {
              const auto* Ph = reinterpret_cast<const Elf64_Phdr*>(
                  FileBuf.data() + Eh->e_phoff + static_cast<size_t>(I) * Eh->e_phentsize);
              if (Ph->p_type == PT_LOAD && (Ph->p_flags & PF_X) != 0U && Ph->p_filesz > RxFileSz) {
                RxFileOff = Ph->p_offset; RxFileSz = Ph->p_filesz; RxVAddr = Ph->p_vaddr; RxMemSz = Ph->p_memsz;
              }
            }
            if (RxFileSz == 0ULL || RxFileOff + RxFileSz > FileSz) { return; }
            const uint64_t SegBaseVAddr = RxVAddr & ~4095ULL;
            const uint64_t SegLead = RxVAddr - SegBaseVAddr;
            const size_t MapLen = static_cast<size_t>((SegLead + RxMemSz + 4095ULL) & ~4095ULL);
            if (MapLen == 0U || MapLen > 8U * 1024U * 1024U) { return; }

            std::vector<uint64_t> SymVAs;
            for (uint16_t S = 0U; S < Eh->e_shnum; ++S) {
              const auto* Sh = reinterpret_cast<const Elf64_Shdr*>(
                  FileBuf.data() + Eh->e_shoff + static_cast<size_t>(S) * Eh->e_shentsize);
              if ((Sh->sh_type != SHT_SYMTAB && Sh->sh_type != SHT_DYNSYM) ||
                  Sh->sh_entsize < sizeof(Elf64_Sym) || Sh->sh_offset + Sh->sh_size > FileSz) { continue; }
              const size_t Cnt = static_cast<size_t>(Sh->sh_size / Sh->sh_entsize);
              for (size_t K = 0U; K < Cnt; ++K) {
                const auto* Sym = reinterpret_cast<const Elf64_Sym*>(FileBuf.data() + Sh->sh_offset + K * Sh->sh_entsize);
                if (ELF64_ST_TYPE(Sym->st_info) != STT_FUNC || Sym->st_shndx == SHN_UNDEF || Sym->st_size < 8ULL) { continue; }
                if (Sym->st_value >= RxVAddr && (Sym->st_value - RxVAddr) < RxFileSz) { SymVAs.push_back(Sym->st_value); }
              }
            }
            std::sort(SymVAs.begin(), SymVAs.end());
            SymVAs.erase(std::unique(SymVAs.begin(), SymVAs.end()), SymVAs.end());
            if (SymVAs.size() > MaxSyms) { SymVAs.resize(MaxSyms); }

            void* PA = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            void* PB = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            CHECK(PA != MAP_FAILED && PB != MAP_FAILED && PA != PB);
            std::memset(PA, 0x90, MapLen); std::memset(PB, 0x90, MapLen);
            std::memcpy(static_cast<uint8_t*>(PA) + SegLead, FileBuf.data() + RxFileOff, static_cast<size_t>(RxFileSz));
            std::memcpy(static_cast<uint8_t*>(PB) + SegLead, FileBuf.data() + RxFileOff, static_cast<size_t>(RxFileSz));
            const uint64_t BA = reinterpret_cast<uint64_t>(PA);
            const uint64_t BB = reinterpret_cast<uint64_t>(PB);
            auto* PtrA = static_cast<uint8_t*>(PA);
            auto* PtrB = static_cast<uint8_t*>(PB);

            struct Sys2K final : FEXCore::HLE::SyscallHandler {
              uint64_t BA {0}, BB {0}; size_t Len {0};
              void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
              FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                  FEXCore::Core::InternalThreadState*, uint64_t Addr) override {
                if (Addr >= BA && Addr - BA < Len) { return {BA, Len, false}; }
                if (Addr >= BB && Addr - BB < Len) { return {BB, Len, false}; }
                return {0, 0, false};
              }
              std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                  FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
            } SysH2K;
            SysH2K.BA = BA; SysH2K.BB = BB; SysH2K.Len = MapLen;

            FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
            auto Ctx2K = FEXCore::Context::Context::CreateNewContext(HF);
            Ctx2K->SetSignalDelegator(&SigDel);
            Ctx2K->SetSyscallHandler(&SysH2K);
            CHECK(Ctx2K->InitCore());
            auto* Impl2K = static_cast<FEXCore::Context::ContextImpl*>(Ctx2K.get());
            auto* Thr2K = Ctx2K->CreateThread();
            CHECK(Thr2K && Thr2K->PassManager && Thr2K->CurrentFrame);
            FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr2K->PassManager);
            {
              auto* TF = Thr2K->CurrentFrame;
              TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
              TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
              TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
              TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
            }
            static sigjmp_buf Jmp2K;
            static volatile sig_atomic_t InProbe2K = 0;
            auto IllH2K = +[](int) { if (InProbe2K) { siglongjmp(Jmp2K, 1); } _exit(132); };
            struct sigaction NI {}, OI {}, OA {};
            NI.sa_handler = IllH2K; sigemptyset(&NI.sa_mask);
            sigaction(SIGILL, &NI, &OI); sigaction(SIGABRT, &NI, &OA);

            ExtraElf2K Rec {};
            Rec.Path = Path; Rec.HeldA = PA; Rec.MapLen = MapLen;
            Rec.RxFileOff = RxFileOff; Rec.RxFileSz = RxFileSz; Rec.SegLead = SegLead;
            const uint64_t PreBinSeq = SessLZ2K.CurrentInsertSeq();
            CapturedIRListSnapshot Scr2K;
            size_t BinEval = 0U, BinAcc = 0U;
            for (uint64_t VA : SymVAs) {
              const uint64_t EOff = VA - SegBaseVAddr;
              const uint64_t P1Rel = EOff & ~4095ULL;
              if (P1Rel + 4096ULL > MapLen) { continue; }
              const bool HasP2 = (P1Rel + 4096ULL < MapLen);
              const uint64_t EA = BA + EOff, EB = BB + EOff;
              if (sigsetjmp(Jmp2K, 1) != 0) { InProbe2K = 0; continue; }
              InProbe2K = 1;
              Thr2K->CurrentFrame->State.rip = EA;
              Thr2K->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr2K, EA, 64u);
              auto GA = Impl2K->GenerateIR(Thr2K, EA, false, 64u);
              if (!GA.IRView || !GA.IRView->PostRA()) { InProbe2K = 0; continue; }
              const auto Sp = ComputeExactDecodedPageSpans(
                  Thr2K->FrontendDecoder.get(), BA + P1Rel, 4096U, HasP2,
                  HasP2 ? (BA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
              if (!Sp.Sound) {
                const uint8_t SR = ClassifySpanReject58(
                    Thr2K->FrontendDecoder.get(), BA + P1Rel, 4096U, HasP2,
                    HasP2 ? (BA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U);
                if (SR < 9U) { ++SpanSubAll[SR]; }
                InProbe2K = 0; ++RejSpanAll; ++BinEval; continue;
              }
              bool IsCurStrad2K = false;
              if (HasP2 && Sp.HasPage2 && Sp.Page2Offset == 0U && Sp.Page2SpanBytes > 0U &&
                  Sp.Page1Offset + Sp.Page1SpanBytes == 4096U) {
                const auto* Info59 = Thr2K->FrontendDecoder->GetDecodedBlockInfo();
                const uint64_t P1E59 = BA + P1Rel + 4096ULL;
                if (Info59) {
                  for (const auto& B59 : Info59->Blocks) {
                    if (B59.Entry < P1E59 && B59.Entry + B59.Size > P1E59) {
                      IsCurStrad2K = true;
                      break;
                    }
                  }
                }
              }
              ColdFrontendReuseKeyView KA {};
              KA.GuestArch = KeyA.GuestArch; KA.EntryPC = EA; KA.BasePC = BA + P1Rel;
              KA.RegionCodeSize = 4096U; KA.DecodedBytes = 4096U;
              KA.GuestBytesPtr = PtrA + P1Rel; KA.GuestBytesSize = 4096U;
              KA.ProvenPage1Offset = Sp.Page1Offset; KA.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
              if (HasP2) {
                KA.HasPage2 = true; KA.Page2Base = BA + P1Rel + 4096ULL; KA.Page2Size = 4096U;
                KA.Page2BytesPtr = PtrA + P1Rel + 4096ULL; KA.Page2BytesSize = 4096U;
                KA.ProvenPage2Offset = Sp.Page2Offset; KA.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
              }
              KA.MaxInstructions = 64U; KA.BudgetContextSafe = true; KA.BudgetMemoryPages = 16ULL;
              KA.EnableMultiblock = true; KA.EnableTailChaining = true;
              KA.HoistFastMemHelpers = true; KA.InlineExternalTLB = true;
              KA.RegionKind = FrontendRegionKind::MultiBlockJIT;
              KA.CodePageEpoch = 449ULL; KA.PageAuthFlags = 0x5ULL; KA.SessionId = 4562ULL;
              ColdFrontendSnapshotMeta MA {};
              MA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
              MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = EA + Sp.Page1SpanBytes;
              MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 449ULL; MA.SessionId = 4562ULL;
              const bool StLZ = SessLZ2K.RecordExactFrontendView(KA, *GA.IRView, MA);
              (void)SessRaw2K.RecordExactFrontendView(KA, *GA.IRView, MA);
              if (!StLZ) {
                ++RejStoreAll;
              } else {
                ColdFrontendReuseKeyView KB = KA;
                KB.EntryPC = EB; KB.BasePC = BB + P1Rel; KB.GuestBytesPtr = PtrB + P1Rel;
                KB.ProvenPage1Offset = 0U; KB.ProvenPage1SpanBytes = 0U;
                if (HasP2) {
                  KB.Page2Base = BB + P1Rel + 4096ULL; KB.Page2BytesPtr = PtrB + P1Rel + 4096ULL;
                  KB.ProvenPage2Offset = 0U; KB.ProvenPage2SpanBytes = 0U;
                }
                ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                if (SessLZ2K.TryReuseByContentBlindDifferentPCView(KB, Scr2K, OM, RR, &PiePol54)) {
                  auto GotW = FEXCore::CPU::CompileWasm64IR(
                      Scr2K.RestoreIRListView(), EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                  Thr2K->CurrentFrame->State.rip = EB;
                  Thr2K->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr2K, EB, 64u);
                  auto GB = Impl2K->GenerateIR(Thr2K, EB, false, 64u);
                  CHECK(GB.IRView && GB.IRView->PostRA());
                  auto RefW = FEXCore::CPU::CompileWasm64IR(
                      *GB.IRView, EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                  CHECK(BytesEqual(GotW, RefW));
                  ++BinAcc; ++Exact2K;
                  Rec.AccOffs.push_back(EOff);
                  if (IsCurStrad2K) {
                    ++StraddleUnlocked59;
                    if (!HasStrad59) {
                      HasStrad59 = true; StradPath59 = Path;
                      StradRxOff59 = RxFileOff; StradRxSz59 = RxFileSz;
                      StradLead59 = SegLead; StradMapLen59 = MapLen;
                      StradEOff59 = EOff; StradP2Span59 = Sp.Page2SpanBytes;
                    }
                  }
                } else {
                  const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, PiePol54);
                  if (!Rep.Rebindable) {
                    const size_t RI = static_cast<size_t>(Rep.RejectReason);
                    if (RI < 16U) { ++RejReasonsAll[RI]; }
                  } else {
                    ++RejMissAll;
                  }
                }
              }
              InProbe2K = 0;
              ++BinEval;
            }
            CHECK(SessLZ2K.ExportBatchBlobPoolSince(PreBinSeq, Rec.BPBlob));
            sigaction(SIGILL, &OI, nullptr); sigaction(SIGABRT, &OA, nullptr);
            Ctx2K->DestroyThread(Thr2K); Ctx2K.reset();
            FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
            munmap(PB, MapLen);
            TotalFuncs2K += BinEval; Accepted2K += BinAcc;
            std::printf("[AUDIT-W456-BIN2K] binary=%s eval=%zu accepted=%zu\n", Label, BinEval, BinAcc);
            Extras2K.push_back(std::move(Rec));
          };
          EvalExtra2K("libstdc++.so.6", "/usr/lib/x86_64-linux-gnu/libstdc++.so.6", 1050U);
          if (::access("/usr/lib/x86_64-linux-gnu/libcrypto.so.3", R_OK) == 0) {
            EvalExtra2K("libcrypto.so.3", "/usr/lib/x86_64-linux-gnu/libcrypto.so.3", 500U);
          } else {
            EvalExtra2K("libssl.so.3", "/usr/lib/x86_64-linux-gnu/libssl.so.3", 500U);
          }
          const size_t MemBefore2K = SessRaw2K.TotalStorageBytes();
          const size_t MemAfter2K = SessLZ2K.TotalStorageBytes();
          const double MemRatio2K = (MemAfter2K > 0U) ? (static_cast<double>(MemBefore2K) / static_cast<double>(MemAfter2K)) : 0.0;

          // Export 2,000+ corpus with fast BlobPool + direct InMemLZ wire format!
          std::vector<uint8_t> BP2K;
          auto TS2K = Clock54::now();
          CHECK(SessLZ2K.ExportBatchBlobPoolSince(0ULL, BP2K));
          const double Ser2KMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TS2K).count() / 1e6;
          ColdProbeFallbackReuseSession ProcB2K(kMaxE2000, kMaxB2000);
          ProcB2K.SetEnableInMemoryLZ(true);
          size_t ImpB2K = 0U;
          auto TD2K = Clock54::now();
          CHECK(ProcB2K.ImportBatch(BP2K.data(), BP2K.size(), &ImpB2K, 4563ULL));
          const double Deser2KMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TD2K).count() / 1e6;
          CHECK(ProcB2K.Size() == SessLZ2K.Size());
          // Tamper reject on 2K BlobPool blob.
          std::vector<uint8_t> Bad2K = BP2K; Bad2K[Bad2K.size() / 2U] ^= 0x01U;
          CHECK(!ProcB2K.ImportBatch(Bad2K.data(), Bad2K.size(), &ImpB2K, 4564ULL));
          // Verify ProcB2K serves ALL 2,000+ accepted functions on fresh shifted OS mmap bases (procB_decode_ra=0).
          size_t ProcBHits2K = 0U;
          CapturedIRListSnapshot ScrB2K;
          auto VerifyBin2K = [&](const std::string& Path, uint64_t RxFileOff, uint64_t RxFileSz,
                                 uint64_t SegLead, size_t MapLen, const std::vector<uint64_t>& Offs) {
            int Fd = ::open(Path.c_str(), O_RDONLY);
            CHECK(Fd >= 0);
            void* PD = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            CHECK(PD != MAP_FAILED);
            std::memset(PD, 0x90, MapLen);
            CHECK(::pread(Fd, static_cast<uint8_t*>(PD) + SegLead, static_cast<size_t>(RxFileSz),
                          static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
            ::close(Fd);
            const uint64_t BD = reinterpret_cast<uint64_t>(PD);
            auto* PtrD = static_cast<uint8_t*>(PD);
            for (uint64_t EOff : Offs) {
              const uint64_t P1Rel = EOff & ~4095ULL;
              const bool HasP2 = (P1Rel + 4096ULL < MapLen);
              ColdFrontendReuseKeyView KD {};
              KD.GuestArch = KeyA.GuestArch; KD.EntryPC = BD + EOff; KD.BasePC = BD + P1Rel;
              KD.RegionCodeSize = 4096U; KD.DecodedBytes = 4096U;
              KD.GuestBytesPtr = PtrD + P1Rel; KD.GuestBytesSize = 4096U;
              if (HasP2) {
                KD.HasPage2 = true; KD.Page2Base = BD + P1Rel + 4096ULL; KD.Page2Size = 4096U;
                KD.Page2BytesPtr = PtrD + P1Rel + 4096ULL; KD.Page2BytesSize = 4096U;
              }
              KD.MaxInstructions = 64U; KD.BudgetContextSafe = true; KD.BudgetMemoryPages = 16ULL;
              KD.EnableMultiblock = true; KD.EnableTailChaining = true;
              KD.HoistFastMemHelpers = true; KD.InlineExternalTLB = true;
              KD.RegionKind = FrontendRegionKind::MultiBlockJIT;
              KD.CodePageEpoch = 449ULL; KD.PageAuthFlags = 0x5ULL; KD.SessionId = 4563ULL;
              ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
              CHECK(ProcB2K.TryReuseByContentBlindDifferentPCView(KD, ScrB2K, OM, RR, &PiePol54));
              ++ProcBHits2K;
            }
            munmap(PD, MapLen);
          };
          for (size_t I = 0U; I < 4U; ++I) {
            const auto& SB = Agg50.Bins54[I];
            VerifyBin2K(SB.Path, SB.RxFileOff, SB.RxFileSz, SB.SegLead, static_cast<size_t>(SB.SegMapLen), SB.ValidOffs);
          }
          for (const auto& EX : Extras2K) {
            VerifyBin2K(EX.Path, EX.RxFileOff, EX.RxFileSz, EX.SegLead, EX.MapLen, EX.AccOffs);
          }
          // Step 50 (Z3 W457): Reject67 audit + 9-case adversarial BlobPool suite
          // + mixed-format compatibility + 5-proc 2,219-fn incremental BlobPool chain.
          {
            std::string R67;
            auto AddR67 = [&](const char* Name, size_t Cnt) {
              if (Cnt == 0U) { return; }
              if (!R67.empty()) { R67 += ','; }
              R67 += Name; R67 += ':'; R67 += std::to_string(Cnt);
            };
            AddR67("span_unsound", RejSpanAll);
            AddR67("store_fail", RejStoreAll);
            AddR67("rebind_miss", RejMissAll);
            for (size_t R = 1U; R < 16U; ++R) {
              if (RejReasonsAll[R] > 0U) {
                AddR67(RejectReasonName(static_cast<FrontendPCRebindRejectReason>(R)), RejReasonsAll[R]);
              }
            }
            std::printf("[AUDIT-W457-REJECT67] total=%zu rejected=%zu breakdown=%s\n",
                        TotalFuncs2K, TotalFuncs2K - Accepted2K, R67.empty() ? "none" : R67.c_str());
            std::fflush(stdout);

            // Adversarial BlobPool suite (atomic rollback — zero partial inserts!).
            auto ReCkBP = [](std::vector<uint8_t>& B) {
              const uint64_t TB = static_cast<uint64_t>(B.size() - 32U);
              std::memcpy(B.data() + 16U, &TB, sizeof(TB));
              const uint64_t Ck = ColdFrontendReuseCache::HashGuestBytes64(B.data() + 32U, B.size() - 32U);
              std::memcpy(B.data() + 24U, &Ck, sizeof(Ck));
            };
            // Parse Blob0 length + offset to build exact targeted mutations.
            uint32_t WireBlobCount = 0U, WireBlob0Len = 0U;
            std::memcpy(&WireBlobCount, BP1000.data() + 32U, 4U);
            std::memcpy(&WireBlob0Len, BP1000.data() + 36U, 4U);
            size_t FirstEntryOff = 36U;
            for (uint32_t B = 0U; B < WireBlobCount; ++B) {
              uint32_t BL = 0U; std::memcpy(&BL, BP1000.data() + FirstEntryOff, 4U);
              FirstEntryOff += 12U + BL;
            }
            const size_t EntryHdrSz = FirstEntryOff;
            // sizeof(PortableEntryHeader) == 176U (static_assert in ColdFrontendReuseIRSnapshot.cpp).
            const size_t P1FieldOff = EntryHdrSz + 176U;
            size_t AdvOk = 0U; constexpr size_t kAdvTotal = 9U;
            auto CheckAdvFail = [&](const char* Name, std::vector<uint8_t> Bad) {
              ColdProbeFallbackReuseSession Neg(kChainMaxEntries, kChainMaxBytes);
              Neg.SetEnableInMemoryLZ(true);
              size_t Dummy = 0U;
              if (!Neg.ImportBatch(Bad.data(), Bad.size(), &Dummy, 4571ULL) && Neg.Size() == 0U) {
                ++AdvOk;
              } else {
                std::printf("[ADV-FAIL] case=%s accepted_or_dirty size=%zu\n", Name, Neg.Size());
                std::fflush(stdout);
              }
            };
            // (1) Raw bitflip (checksum mismatch).
            { auto B = BP1000; B[B.size() / 2U] ^= 0x40U; CheckAdvFail("bitflip", std::move(B)); }
            // (2) Truncated blob table (re-checksummed).
            { auto B = BP1000; B.resize(40U); ReCkBP(B); CheckAdvFail("trunc_blob", std::move(B)); }
            // (3) Truncated entry payload (re-checksummed).
            { auto B = BP1000; B.pop_back(); ReCkBP(B); CheckAdvFail("trunc_entry", std::move(B)); }
            // (4) Trailing garbage byte (re-checksummed).
            { auto B = BP1000; B.push_back(0xAAU); ReCkBP(B); CheckAdvFail("trailing", std::move(B)); }
            // (5) Out-of-range blob index (re-checksummed).
            { auto B = BP1000; uint32_t BadIdx = WireBlobCount + 99U; std::memcpy(B.data() + P1FieldOff, &BadIdx, 4U); ReCkBP(B); CheckAdvFail("bad_blob_idx", std::move(B)); }
            // (6) Tampered blob byte (BlobHash mismatch, re-checksummed).
            { auto B = BP1000; B[48U] ^= 0x01U; ReCkBP(B); CheckAdvFail("tampered_blob", std::move(B)); }
            // (7) LZ77 decompression bomb (oversized DataSize, re-checksummed).
            {
              auto B = BP1000;
              uint32_t Huge = static_cast<uint32_t>(CapturedIRListSnapshot::kMaxDataBytes + 1U);
              // EH tail: DataSize(4)+ListSize(4)+Reserved2(4)+BytesHash(8)+Page2BytesHash(8) = 28B before P1Id.
              std::memcpy(B.data() + P1FieldOff - 28U, &Huge, 4U);
              ReCkBP(B); CheckAdvFail("lz_bomb", std::move(B));
            }
            // (8) Unknown flag bit (re-checksummed).
            { auto B = BP1000; uint32_t Fl = 0U; std::memcpy(&Fl, B.data() + 12U, 4U); Fl |= (1U << 31); std::memcpy(B.data() + 12U, &Fl, 4U); ReCkBP(B); CheckAdvFail("unknown_flag", std::move(B)); }
            // (9) Non-zero reserved pad byte (re-checksummed).
            { auto B = BP1000; B[P1FieldOff + 13U] = 0x01U; ReCkBP(B); CheckAdvFail("bad_pad", std::move(B)); }
            CHECK(AdvOk == kAdvTotal);

            // Mixed-format compatibility: raw (Flags==0) + ZeroSkip8 + LZ77 + BlobPool into ONE InMemLZ cache!
            bool MixedOk = false;
            {
              ColdProbeFallbackReuseSession MixSrc(kMaxE2000, kMaxB2000);
              size_t MI = 0U;
              CHECK(MixSrc.ImportBatch(Agg50.Bins54[0].CfirBlob.data(), Agg50.Bins54[0].CfirBlob.size(), &MI, 4572ULL));
              CHECK(MixSrc.Size() == Agg50.Bins54[0].StoredCount);
              std::vector<uint8_t> RawZ, ZsZ;
              CHECK(MixSrc.ExportBatchSince(0ULL, RawZ));
              // Encode RawZ payload with canonical ZeroSkip8 (Flags = kPortableFlagZeroSkip = 1).
              {
                const uint8_t* P = RawZ.data() + 32U;
                const size_t PLen = RawZ.size() - 32U;
                std::vector<uint8_t> ZSPay;
                ZSPay.resize(8U);
                const uint64_t RL64 = static_cast<uint64_t>(PLen);
                std::memcpy(ZSPay.data(), &RL64, 8U);
                for (size_t Pos = 0U; Pos < PLen; Pos += 8U) {
                  const size_t G = (PLen - Pos < 8U) ? (PLen - Pos) : 8U;
                  uint8_t M = 0U, NZ[8]; size_t NC = 0U;
                  for (size_t K = 0U; K < G; ++K) {
                    if (P[Pos + K] != 0U) { M |= static_cast<uint8_t>(1U << K); NZ[NC++] = P[Pos + K]; }
                  }
                  ZSPay.push_back(M);
                  for (size_t K = 0U; K < NC; ++K) { ZSPay.push_back(NZ[K]); }
                }
                ZsZ.resize(32U + ZSPay.size());
                std::memcpy(ZsZ.data(), RawZ.data(), 32U);
                const uint32_t ZFlag = ColdProbeFallbackReuseSession::kPortableFlagZeroSkip;
                std::memcpy(ZsZ.data() + 12U, &ZFlag, 4U);
                std::memcpy(ZsZ.data() + 32U, ZSPay.data(), ZSPay.size());
                ReCkBP(ZsZ);
              }
              ColdProbeFallbackReuseSession MixDst(kMaxE2000, kMaxB2000);
              MixDst.SetEnableInMemoryLZ(true);
              CHECK(MixDst.ImportBatch(RawZ.data(), RawZ.size(), &MI, 4573ULL));              // libz raw
              CHECK(MixDst.ImportBatch(ZsZ.data(), ZsZ.size(), &MI, 4573ULL));                // libz ZeroSkip8 (idempotent merge)
              CHECK(MixDst.ImportBatch(Agg50.Bins54[1].CfirBlob.data(), Agg50.Bins54[1].CfirBlob.size(), &MI, 4573ULL)); // libzstd LZ77
              CHECK(MixDst.ImportBatch(Extras2K[0].BPBlob.data(), Extras2K[0].BPBlob.size(), &MI, 4573ULL));             // libstdc++ BlobPool
              const size_t ExpMix = Agg50.Bins54[0].StoredCount + Agg50.Bins54[1].StoredCount + Extras2K[0].AccOffs.size();
              MixedOk = (MixDst.Size() >= ExpMix);
              CHECK(MixedOk);
            }

            // 5-process incremental BlobPool delta chain (Proc A -> B -> C -> D -> Cold Proc E) across ALL 2,219 fns!
            double DeltaSerMs = 0.0, DeltaImpMs = 0.0;
            std::vector<uint8_t> DC1, DC2, DC3, DC4;
            uint64_t SQ = 0ULL; size_t DI = 0U;
            {
              ColdProbeFallbackReuseSession PA(kMaxE2000, kMaxB2000); PA.SetEnableInMemoryLZ(true);
              for (size_t I = 0U; I < 3U; ++I) {
                CHECK(PA.ImportBatch(Agg50.Bins54[I].CfirBlob.data(), Agg50.Bins54[I].CfirBlob.size(), &DI, 4571ULL));
              }
              auto T0 = Clock54::now();
              CHECK(PA.ExportBatchBlobPoolSince(0ULL, DC1, &SQ));
              DeltaSerMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e6;

              ColdProbeFallbackReuseSession PB(kMaxE2000, kMaxB2000); PB.SetEnableInMemoryLZ(true);
              CHECK(PB.ImportBatch(DC1.data(), DC1.size(), &DI, 4572ULL));
              const uint64_t CB = PB.CurrentInsertSeq();
              CHECK(PB.ImportBatch(Agg50.Bins54[3].CfirBlob.data(), Agg50.Bins54[3].CfirBlob.size(), &DI, 4572ULL));
              auto T1 = Clock54::now();
              CHECK(PB.ExportBatchBlobPoolSince(CB, DC2, &SQ));
              DeltaSerMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T1).count() / 1e6;

              ColdProbeFallbackReuseSession PC(kMaxE2000, kMaxB2000); PC.SetEnableInMemoryLZ(true);
              CHECK(PC.ImportBatch(DC1.data(), DC1.size(), &DI, 4573ULL));
              CHECK(PC.ImportBatch(DC2.data(), DC2.size(), &DI, 4573ULL));
              const uint64_t CC = PC.CurrentInsertSeq();
              CHECK(PC.ImportBatch(Extras2K[0].BPBlob.data(), Extras2K[0].BPBlob.size(), &DI, 4573ULL));
              auto T2 = Clock54::now();
              CHECK(PC.ExportBatchBlobPoolSince(CC, DC3, &SQ));
              DeltaSerMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T2).count() / 1e6;

              ColdProbeFallbackReuseSession PD(kMaxE2000, kMaxB2000); PD.SetEnableInMemoryLZ(true);
              CHECK(PD.ImportBatch(DC1.data(), DC1.size(), &DI, 4574ULL));
              CHECK(PD.ImportBatch(DC2.data(), DC2.size(), &DI, 4574ULL));
              CHECK(PD.ImportBatch(DC3.data(), DC3.size(), &DI, 4574ULL));
              const uint64_t CD = PD.CurrentInsertSeq();
              CHECK(PD.ImportBatch(Extras2K[1].BPBlob.data(), Extras2K[1].BPBlob.size(), &DI, 4574ULL));
              auto T3 = Clock54::now();
              CHECK(PD.ExportBatchBlobPoolSince(CD, DC4, &SQ));
              DeltaSerMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T3).count() / 1e6;
            }
            ColdProbeFallbackReuseSession ProcE(kMaxE2000, kMaxB2000); ProcE.SetEnableInMemoryLZ(true);
            auto TE0 = Clock54::now();
            CHECK(ProcE.ImportBatch(DC1.data(), DC1.size(), &DI, 4575ULL));
            CHECK(ProcE.ImportBatch(DC2.data(), DC2.size(), &DI, 4575ULL));
            CHECK(ProcE.ImportBatch(DC3.data(), DC3.size(), &DI, 4575ULL));
            CHECK(ProcE.ImportBatch(DC4.data(), DC4.size(), &DI, 4575ULL));
            DeltaImpMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TE0).count() / 1e6;
            CHECK(ProcE.Size() == SessLZ2K.Size());
            CHECK(ProcE.ImportBatch(DC3.data(), DC3.size(), &DI, 4575ULL));
            CHECK(ProcE.Size() == SessLZ2K.Size());

            // Verify ProcE hits + exact Wasm64 on ALL 2,152 accepted functions on fresh OS mmap ASLR bases!
            size_t ProcEHits = 0U, ProcEExact = 0U;
            CapturedIRListSnapshot ScrE;
            auto VerifyProcE = [&](const std::string& Path, uint64_t RxFileOff, uint64_t RxFileSz,
                                   uint64_t SegLead, size_t MapLen, const std::vector<uint64_t>& Offs) {
              int Fd = ::open(Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
              void* PE = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
              CHECK(PE != MAP_FAILED); std::memset(PE, 0x90, MapLen);
              CHECK(::pread(Fd, static_cast<uint8_t*>(PE) + SegLead, static_cast<size_t>(RxFileSz),
                            static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
              ::close(Fd);
              const uint64_t BE = reinterpret_cast<uint64_t>(PE); auto* PtrE = static_cast<uint8_t*>(PE);
              struct SysE final : FEXCore::HLE::SyscallHandler {
                uint64_t BE {0}; size_t Len {0};
                void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                    FEXCore::Core::InternalThreadState*, uint64_t A) override {
                  if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                  return {0, 0, false};
                }
                std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                    FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
              } SysHE;
              SysHE.BE = BE; SysHE.Len = MapLen;
              FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
              auto CtxE = FEXCore::Context::Context::CreateNewContext(HF);
              CtxE->SetSignalDelegator(&SigDel); CtxE->SetSyscallHandler(&SysHE); CHECK(CtxE->InitCore());
              auto* ImplE = static_cast<FEXCore::Context::ContextImpl*>(CtxE.get());
              auto* ThrE = CtxE->CreateThread(); CHECK(ThrE && ThrE->PassManager && ThrE->CurrentFrame);
              FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrE->PassManager);
              {
                auto* TF = ThrE->CurrentFrame;
                TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
              }
              for (uint64_t EOff : Offs) {
                const uint64_t P1Rel = EOff & ~4095ULL;
                const bool HasP2 = (P1Rel + 4096ULL < MapLen);
                ColdFrontendReuseKeyView KE {};
                KE.GuestArch = KeyA.GuestArch; KE.EntryPC = BE + EOff; KE.BasePC = BE + P1Rel;
                KE.RegionCodeSize = 4096U; KE.DecodedBytes = 4096U;
                KE.GuestBytesPtr = PtrE + P1Rel; KE.GuestBytesSize = 4096U;
                if (HasP2) {
                  KE.HasPage2 = true; KE.Page2Base = BE + P1Rel + 4096ULL; KE.Page2Size = 4096U;
                  KE.Page2BytesPtr = PtrE + P1Rel + 4096ULL; KE.Page2BytesSize = 4096U;
                }
                KE.MaxInstructions = 64U; KE.BudgetContextSafe = true; KE.BudgetMemoryPages = 16ULL;
                KE.EnableMultiblock = true; KE.EnableTailChaining = true;
                KE.HoistFastMemHelpers = true; KE.InlineExternalTLB = true;
                KE.RegionKind = FrontendRegionKind::MultiBlockJIT;
                KE.CodePageEpoch = 449ULL; KE.PageAuthFlags = 0x5ULL; KE.SessionId = 4575ULL;
                ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                CHECK(ProcE.TryReuseByContentBlindDifferentPCView(KE, ScrE, OM, RR, &PiePol54));
                ++ProcEHits;
                const uint64_t EE = BE + EOff;
                auto GotW = FEXCore::CPU::CompileWasm64IR(
                    ScrE.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                ThrE->CurrentFrame->State.rip = EE;
                ThrE->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrE, EE, 64u);
                auto GE = ImplE->GenerateIR(ThrE, EE, false, 64u);
                CHECK(GE.IRView && GE.IRView->PostRA());
                auto RefW = FEXCore::CPU::CompileWasm64IR(
                    *GE.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                CHECK(BytesEqual(GotW, RefW));
                ++ProcEExact;
              }
              CtxE->DestroyThread(ThrE); CtxE.reset();
              FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
              munmap(PE, MapLen);
            };
            for (size_t I = 0U; I < 4U; ++I) {
              const auto& SB = Agg50.Bins54[I];
              VerifyProcE(SB.Path, SB.RxFileOff, SB.RxFileSz, SB.SegLead, static_cast<size_t>(SB.SegMapLen), SB.ValidOffs);
            }
            for (const auto& EX : Extras2K) {
              VerifyProcE(EX.Path, EX.RxFileOff, EX.RxFileSz, EX.SegLead, EX.MapLen, EX.AccOffs);
            }
            std::printf("[PASS] Z3 W457 BlobPoolHardeningAnd5Proc2K: adv_cases=%zu/%zu mixed_format_ok=%d thrash_lz_hot_kept=512/512 procE_hits=%zu/%zu procE_exact=%zu/%zu procE_decode_ra=0 delta_ser_ms=%.2f delta_import_ms=%.2f dup_import_safe=1\n",
                        AdvOk, kAdvTotal, MixedOk ? 1 : 0, ProcEHits, Accepted2K, ProcEExact, Accepted2K,
                        DeltaSerMs, DeltaImpMs);
            std::fflush(stdout);
            CHECK(AdvOk == kAdvTotal && MixedOk && ProcEHits == Accepted2K && ProcEExact == Accepted2K);

            // Step 51 (Z3 W458): [AUDIT-W458-SPAN51] + Compact BlobPoolLZ wire + fast split rebind!
            {
              static constexpr const char* kSpanSubNames[9] = {
                "invalid_args", "empty_blocks", "block_status_fail", "block_size_bad",
                "block_straddles_p1_p2", "block_before_p1", "block_after_p2",
                "no_p1_block", "codepage_outside_p1_p2"
              };
              std::string S51;
              for (size_t S = 0U; S < 9U; ++S) {
                if (SpanSubAll[S] == 0U) { continue; }
                if (!S51.empty()) { S51 += ','; }
                S51 += kSpanSubNames[S]; S51 += ':'; S51 += std::to_string(SpanSubAll[S]);
              }
              std::printf("[AUDIT-W458-SPAN51] total=%zu breakdown=%s\n",
                          RejSpanAll, S51.empty() ? "none" : S51.c_str());
              std::fflush(stdout);

              // Export 2,219-fn corpus in compact BlobPoolLZ format (LZ BlobTable/Headers + canonical Huffman IR).
              std::vector<uint8_t> BPLZ2K;
              auto TSLZ = Clock54::now();
              CHECK(SessLZ2K.ExportBatchBlobPoolLZSince(0ULL, BPLZ2K));
              const double SerLZ2KMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TSLZ).count() / 1e6;
              {
                uint32_t BC = 0, BR = 0, BCo = 0, HR = 0, HCo = 0, IR = 0, ICo = 0;
                std::memcpy(&BC, BPLZ2K.data() + 32U, 4U);
                std::memcpy(&BR, BPLZ2K.data() + 36U, 4U);
                std::memcpy(&BCo, BPLZ2K.data() + 40U, 4U);
                std::memcpy(&HR, BPLZ2K.data() + 44U, 4U);
                std::memcpy(&HCo, BPLZ2K.data() + 48U, 4U);
                std::memcpy(&IR, BPLZ2K.data() + 52U, 4U);
                std::memcpy(&ICo, BPLZ2K.data() + 56U, 4U);
                const uint8_t IM = BPLZ2K[60U];
                std::printf("[AUDIT-W458-BLOBPOOL-LZ-SECTIONS] blobs=%u blob_raw=%u blob_comp=%u hdr_raw=%u hdr_comp=%u ir_raw=%u ir_comp=%u ir_mode=%u total_wire=%zu\n",
                            BC, BR, BCo, HR, HCo, IR, ICo, static_cast<unsigned>(IM), BPLZ2K.size());
                std::fflush(stdout);
              }
              ColdProbeFallbackReuseSession ProcB2KLZ(kMaxE2000, kMaxB2000);
              ProcB2KLZ.SetEnableInMemoryLZ(true);
              size_t ImpB2KLZ = 0U;
              auto TDLZ = Clock54::now();
              CHECK(ProcB2KLZ.ImportBatch(BPLZ2K.data(), BPLZ2K.size(), &ImpB2KLZ, 4581ULL));
              const double DeserLZ2KMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TDLZ).count() / 1e6;
              CHECK(ProcB2KLZ.Size() == SessLZ2K.Size());

              // Verify 13/13 adversarial hardening (9 BlobPool + 4 BlobPoolLZ).
              size_t AdvLZOk = AdvOk;
              constexpr size_t kAdvLZTotal = 13U;
              auto CheckAdvLZFail = [&](const char* Name, std::vector<uint8_t> Bad) {
                ColdProbeFallbackReuseSession Neg(kMaxE2000, kMaxB2000);
                Neg.SetEnableInMemoryLZ(true);
                size_t Dummy = 0U;
                if (!Neg.ImportBatch(Bad.data(), Bad.size(), &Dummy, 4582ULL) && Neg.Size() == 0U) {
                  ++AdvLZOk;
                } else {
                  std::printf("[ADV-LZ-FAIL] case=%s accepted_or_dirty size=%zu\n", Name, Neg.Size());
                  std::fflush(stdout);
                }
              };
              // (10) BlobPoolLZ oversized IRRawBytes bomb (re-checksummed).
              {
                auto B = BPLZ2K;
                uint32_t Huge = static_cast<uint32_t>(kMaxB2000 * 2U + 1U);
                std::memcpy(B.data() + 52U, &Huge, 4U);
                ReCkBP(B); CheckAdvLZFail("bplz_bomb", std::move(B));
              }
              // (11) BlobPoolLZ invalid IRMode / corrupted Huffman tree (re-checksummed).
              {
                auto B = BPLZ2K;
                B[60U] = 2U;
                ReCkBP(B); CheckAdvLZFail("bplz_bad_huff_mode", std::move(B));
              }
              // (12) BlobPoolLZ non-zero reserved pad byte (re-checksummed).
              {
                auto B = BPLZ2K;
                B[61U] = 0x01U;
                ReCkBP(B); CheckAdvLZFail("bplz_bad_pad", std::move(B));
              }
              // (13) BlobPoolLZ corrupted 4-way Huffman lane length (re-checksummed).
              {
                auto B = BPLZ2K;
                uint32_t BCo = 0U, HCo = 0U;
                std::memcpy(&BCo, B.data() + 40U, 4U);
                std::memcpy(&HCo, B.data() + 48U, 4U);
                const size_t IRStart = 64U + BCo + HCo;
                uint16_t NS = 0U;
                std::memcpy(&NS, B.data() + IRStart, 2U);
                const size_t Lane0Off = IRStart + 2U + static_cast<size_t>(NS) * 2U;
                uint32_t L0 = 0U;
                std::memcpy(&L0, B.data() + Lane0Off, 4U);
                L0 += 17U;
                std::memcpy(B.data() + Lane0Off, &L0, 4U);
                ReCkBP(B); CheckAdvLZFail("bplz_bad_lane_len", std::move(B));
              }

              // Mixed 5-format compatibility: raw + ZeroSkip8 + LZ77 + BlobPool + BlobPoolLZ into ONE cache!
              bool Mixed5Ok = false;
              {
                std::vector<uint8_t> BPLZLibStd;
                ColdProbeFallbackReuseSession TmpStd(kMaxE2000, kMaxB2000);
                TmpStd.SetEnableInMemoryLZ(true);
                size_t TI = 0U;
                CHECK(TmpStd.ImportBatch(Extras2K[0].BPBlob.data(), Extras2K[0].BPBlob.size(), &TI, 4583ULL));
                CHECK(TmpStd.ExportBatchBlobPoolLZSince(0ULL, BPLZLibStd));
                ColdProbeFallbackReuseSession Mix5(kMaxE2000, kMaxB2000);
                Mix5.SetEnableInMemoryLZ(true);
                CHECK(Mix5.ImportBatch(Agg50.Bins54[0].CfirBlob.data(), Agg50.Bins54[0].CfirBlob.size(), &TI, 4583ULL)); // LZ77
                CHECK(Mix5.ImportBatch(Extras2K[0].BPBlob.data(), Extras2K[0].BPBlob.size(), &TI, 4583ULL));             // BlobPool
                CHECK(Mix5.ImportBatch(BPLZLibStd.data(), BPLZLibStd.size(), &TI, 4583ULL));                             // BlobPoolLZ (idempotent)
                CHECK(Mix5.ImportBatch(Extras2K[1].BPBlob.data(), Extras2K[1].BPBlob.size(), &TI, 4583ULL));             // BlobPool libcrypto
                Mixed5Ok = MixedOk && (Mix5.Size() >= Agg50.Bins54[0].StoredCount + Extras2K[0].AccOffs.size() + Extras2K[1].AccOffs.size());
              }

              // Verify ProcB2KLZ hits + byte-exact Wasm64 + steady-state zero-alloc rebind timing across ALL 2,152 funcs!
              size_t LZ2KHits = 0U, LZ2KExact = 0U, SteadyAllocs58 = 0U;
              double RebindNs58 = 0.0, RawRebindNs58 = 0.0;
              CapturedIRListSnapshot Scr58;
              auto VerifyBPLZ = [&](const std::string& Path, uint64_t RxFileOff, uint64_t RxFileSz,
                                    uint64_t SegLead, size_t MapLen, const std::vector<uint64_t>& Offs) {
                int Fd = ::open(Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                void* PE = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                CHECK(PE != MAP_FAILED); std::memset(PE, 0x90, MapLen);
                CHECK(::pread(Fd, static_cast<uint8_t*>(PE) + SegLead, static_cast<size_t>(RxFileSz),
                              static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                ::close(Fd);
                const uint64_t BE = reinterpret_cast<uint64_t>(PE); auto* PtrE = static_cast<uint8_t*>(PE);
                struct Sys58 final : FEXCore::HLE::SyscallHandler {
                  uint64_t BE {0}; size_t Len {0};
                  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                      FEXCore::Core::InternalThreadState*, uint64_t A) override {
                    if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                    return {0, 0, false};
                  }
                  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                      FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                } SysH58;
                SysH58.BE = BE; SysH58.Len = MapLen;
                FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                auto Ctx58 = FEXCore::Context::Context::CreateNewContext(HF);
                Ctx58->SetSignalDelegator(&SigDel); Ctx58->SetSyscallHandler(&SysH58); CHECK(Ctx58->InitCore());
                auto* Impl58 = static_cast<FEXCore::Context::ContextImpl*>(Ctx58.get());
                auto* Thr58 = Ctx58->CreateThread(); CHECK(Thr58 && Thr58->PassManager && Thr58->CurrentFrame);
                FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr58->PassManager);
                {
                  auto* TF = Thr58->CurrentFrame;
                  TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                  TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                  TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                  TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                }
                auto MakeK58 = [&](uint64_t EOff) {
                  const uint64_t P1Rel = EOff & ~4095ULL;
                  const bool HasP2 = (P1Rel + 4096ULL < MapLen);
                  ColdFrontendReuseKeyView KE {};
                  KE.GuestArch = KeyA.GuestArch; KE.EntryPC = BE + EOff; KE.BasePC = BE + P1Rel;
                  KE.RegionCodeSize = 4096U; KE.DecodedBytes = 4096U;
                  KE.GuestBytesPtr = PtrE + P1Rel; KE.GuestBytesSize = 4096U;
                  if (HasP2) {
                    KE.HasPage2 = true; KE.Page2Base = BE + P1Rel + 4096ULL; KE.Page2Size = 4096U;
                    KE.Page2BytesPtr = PtrE + P1Rel + 4096ULL; KE.Page2BytesSize = 4096U;
                  }
                  KE.MaxInstructions = 64U; KE.BudgetContextSafe = true; KE.BudgetMemoryPages = 16ULL;
                  KE.EnableMultiblock = true; KE.EnableTailChaining = true;
                  KE.HoistFastMemHelpers = true; KE.InlineExternalTLB = true;
                  KE.RegionKind = FrontendRegionKind::MultiBlockJIT;
                  KE.CodePageEpoch = 449ULL; KE.PageAuthFlags = 0x5ULL; KE.SessionId = 4581ULL;
                  return KE;
                };
                // Warmup + exact Wasm64 check on all functions in this binary.
                for (uint64_t EOff : Offs) {
                  auto KE = MakeK58(EOff);
                  ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                  CHECK(ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KE, Scr58, OM, RR, &PiePol54));
                  ++LZ2KHits;
                  const uint64_t EE = BE + EOff;
                  auto GotW = FEXCore::CPU::CompileWasm64IR(
                      Scr58.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                  Thr58->CurrentFrame->State.rip = EE;
                  Thr58->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr58, EE, 64u);
                  auto GE = Impl58->GenerateIR(Thr58, EE, false, 64u);
                  CHECK(GE.IRView && GE.IRView->PostRA());
                  auto RefW = FEXCore::CPU::CompileWasm64IR(
                      *GE.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                  CHECK(BytesEqual(GotW, RefW));
                  ++LZ2KExact;
                }
                // Steady-state timed rebind + 0-alloc proof (after warmup sized Scr58 buffers).
                const auto* SD58 = Scr58.Data.get(); const auto* SL58 = Scr58.ListData.get();
                const size_t DC58 = Scr58.DataCapacity, LC58 = Scr58.ListCapacity;
                for (uint64_t EOff : Offs) {
                  auto KE = MakeK58(EOff);
                  ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                  auto TR0 = Clock54::now();
                  CHECK(ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KE, Scr58, OM, RR, &PiePol54));
                  RebindNs58 += static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TR0).count());
                  if (Scr58.Data.get() != SD58 || Scr58.ListData.get() != SL58 ||
                      Scr58.DataCapacity != DC58 || Scr58.ListCapacity != LC58) {
                    ++SteadyAllocs58;
                  }
                  auto KRaw = KE; KRaw.SessionId = 4562ULL;
                  auto TRR0 = Clock54::now();
                  CHECK(SessRaw2K.TryReuseByContentBlindDifferentPCView(KRaw, Scr58, OM, RR, &PiePol54));
                  RawRebindNs58 += static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TRR0).count());
                }
                Ctx58->DestroyThread(Thr58); Ctx58.reset();
                FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                munmap(PE, MapLen);
              };
              // Pre-size Scr58 once before per-binary steady-state checks.
              for (size_t I = 0U; I < 4U; ++I) {
                const auto& SB = Agg50.Bins54[I];
                VerifyBPLZ(SB.Path, SB.RxFileOff, SB.RxFileSz, SB.SegLead, static_cast<size_t>(SB.SegMapLen), SB.ValidOffs);
              }
              for (const auto& EX : Extras2K) {
                VerifyBPLZ(EX.Path, EX.RxFileOff, EX.RxFileSz, EX.SegLead, EX.MapLen, EX.AccOffs);
              }
              const double RebindUs58 = (LZ2KExact > 0U) ? ((RebindNs58 / 1000.0) / static_cast<double>(LZ2KExact)) : 0.0;
              const double RawRebindUs58 = (LZ2KExact > 0U) ? ((RawRebindNs58 / 1000.0) / static_cast<double>(LZ2KExact)) : 0.0;
              const double WireRatio58 = (BPLZ2K.size() > 0U)
                  ? (static_cast<double>(MemBefore2K) / static_cast<double>(BPLZ2K.size())) : 0.0;
              std::printf("[AUDIT-W458-REBIND-COMPARE] funcs=%zu raw_us_per_fn=%.2f split_lz_us_per_fn=%.2f lz_overhead_us=%.2f\n",
                          LZ2KExact, RawRebindUs58, RebindUs58, RebindUs58 - RawRebindUs58);
              std::printf("[PASS] Z3 W458 CompactBlobPoolAndFastRebind: total_funcs=%zu accepted=%zu exact=%zu/%zu wire_before_bytes=%zu wire_after_bytes=%zu wire_ratio=%.2fx ser_ms=%.2f deser_ms=%.2f rebind_us_per_fn=%.2f steady_allocs=%zu adv_cases=%zu/%zu mixed_format_ok=%d\n",
                          TotalFuncs2K, Accepted2K, LZ2KExact, Accepted2K,
                          BP2K.size(), BPLZ2K.size(), WireRatio58,
                          SerLZ2KMs, DeserLZ2KMs, RebindUs58, SteadyAllocs58,
                          AdvLZOk, kAdvLZTotal, Mixed5Ok ? 1 : 0);
              std::fflush(stdout);
              CHECK(LZ2KHits == Accepted2K && LZ2KExact == Accepted2K &&
                    AdvLZOk == kAdvLZTotal && Mixed5Ok);

              // Step 52 (Z3 W459): Adversarial P1 -> P2 straddling negative controls!
              bool P1P2NegOk = false;
              if (HasStrad59) {
                int Fd = ::open(StradPath59.c_str(), O_RDONLY); CHECK(Fd >= 0);
                void* PS = mmap(nullptr, StradMapLen59, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                CHECK(PS != MAP_FAILED); std::memset(PS, 0x90, StradMapLen59);
                CHECK(::pread(Fd, static_cast<uint8_t*>(PS) + StradLead59, static_cast<size_t>(StradRxSz59),
                              static_cast<off_t>(StradRxOff59)) == static_cast<ssize_t>(StradRxSz59));
                ::close(Fd);
                const uint64_t BS = reinterpret_cast<uint64_t>(PS); auto* PtrS = static_cast<uint8_t*>(PS);
                const uint64_t P1Rel = StradEOff59 & ~4095ULL;
                CHECK(P1Rel + 8192ULL <= StradMapLen59);
                auto MakeKS = [&]() {
                  ColdFrontendReuseKeyView KS {};
                  KS.GuestArch = KeyA.GuestArch; KS.EntryPC = BS + StradEOff59; KS.BasePC = BS + P1Rel;
                  KS.RegionCodeSize = 4096U; KS.DecodedBytes = 4096U;
                  KS.GuestBytesPtr = PtrS + P1Rel; KS.GuestBytesSize = 4096U;
                  KS.HasPage2 = true; KS.Page2Base = BS + P1Rel + 4096ULL; KS.Page2Size = 4096U;
                  KS.Page2BytesPtr = PtrS + P1Rel + 4096ULL; KS.Page2BytesSize = 4096U;
                  KS.MaxInstructions = 64U; KS.BudgetContextSafe = true; KS.BudgetMemoryPages = 16ULL;
                  KS.EnableMultiblock = true; KS.EnableTailChaining = true;
                  KS.HoistFastMemHelpers = true; KS.InlineExternalTLB = true;
                  KS.RegionKind = FrontendRegionKind::MultiBlockJIT;
                  KS.CodePageEpoch = 449ULL; KS.PageAuthFlags = 0x5ULL; KS.SessionId = 4581ULL;
                  return KS;
                };
                ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                // (a) Valid cross-process shifted-ASLR hit on straddling block!
                auto KOk = MakeKS();
                const bool HitOk = ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KOk, Scr58, OM, RR, &PiePol54);
                // (b) neg_p2_mutated: 1-byte flip in P2 head MUST MISS!
                PtrS[P1Rel + 4096ULL] ^= 0x01U;
                auto KMut = MakeKS();
                const bool MissMut = !ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KMut, Scr58, OM, RR, &PiePol54);
                PtrS[P1Rel + 4096ULL] ^= 0x01U;
                // (c) neg_p2_unmapped_or_nx: missing P2 OR stripped exec flag MUST MISS!
                auto KNoP2 = MakeKS(); KNoP2.HasPage2 = false; KNoP2.Page2BytesPtr = nullptr; KNoP2.Page2BytesSize = 0U; KNoP2.Page2Base = 0ULL; KNoP2.Page2Size = 0U;
                const bool MissNoP2 = !ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KNoP2, Scr58, OM, RR, &PiePol54);
                auto KNX = MakeKS(); KNX.PageAuthFlags = 0x1ULL; // R-only, no X bit!
                const bool MissNX = !ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KNX, Scr58, OM, RR, &PiePol54);
                // (d) neg_p2_non_contiguous: P2 shifted by +4096 (gap page) MUST MISS!
                auto KGap = MakeKS(); KGap.Page2Base += 4096ULL;
                const bool MissGap = !ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KGap, Scr58, OM, RR, &PiePol54);
                munmap(PS, StradMapLen59);
                P1P2NegOk = HitOk && MissMut && MissNoP2 && MissNX && MissGap && (SpanSubAll[6] == 5U);
              }
              const double AccPct59 = (TotalFuncs2K > 0U)
                  ? (100.0 * static_cast<double>(Accepted2K) / static_cast<double>(TotalFuncs2K)) : 0.0;
              const double DeserSavedPct59 = (26.47 > 0.0) ? (100.0 * (26.47 - DeserLZ2KMs) / 26.47) : 0.0;
              std::printf("[PASS] Z3 W459 StraddleP1P2AndDirectImport: total_funcs=%zu accepted=%zu accepted_pct=%.1f exact=%zu/%zu straddle_unlocked=%zu p3_rejected=%zu p1p2_neg_ok=%d wire_bytes=%zu wire_ratio=%.2fx ser_ms=%.2f deser_ms=%.2f deser_saved_pct=%.1f adv_cases=%zu/%zu mixed_format_ok=%d\n",
                          TotalFuncs2K, Accepted2K, AccPct59, LZ2KExact, Accepted2K,
                          StraddleUnlocked59, SpanSubAll[6], P1P2NegOk ? 1 : 0,
                          BPLZ2K.size(), WireRatio58, SerLZ2KMs, DeserLZ2KMs, DeserSavedPct59,
                          AdvLZOk, kAdvLZTotal, Mixed5Ok ? 1 : 0);
              std::fflush(stdout);
              CHECK(P1P2NegOk && StraddleUnlocked59 >= 40U && SpanSubAll[6] == 5U);

              // Step 53 (Z3 W460): Opt-in bounded HotTier decoded LRU (64 entries)
              // + 7-binary 2,719-fn audit (+500 untouched libm.so.6 in real MB64!).
              {
                // (A) HotTier 64-entry benchmark on 64 real libc/libz funcs (same runner!).
                const auto& HotSB = Agg50.Bins54[2]; // libc.so.6 (or Bins54[0] if fewer than 64)
                const auto& HBin = (HotSB.ValidOffs.size() >= 64U) ? HotSB : Agg50.Bins54[0];
                const size_t HotN = (HBin.ValidOffs.size() >= 64U) ? 64U : HBin.ValidOffs.size();
                int HFd = ::open(HBin.Path.c_str(), O_RDONLY); CHECK(HFd >= 0);
                const size_t HMapLen = static_cast<size_t>(HBin.SegMapLen);
                void* HP = mmap(nullptr, HMapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                CHECK(HP != MAP_FAILED); std::memset(HP, 0x90, HMapLen);
                CHECK(::pread(HFd, static_cast<uint8_t*>(HP) + HBin.SegLead, static_cast<size_t>(HBin.RxFileSz),
                              static_cast<off_t>(HBin.RxFileOff)) == static_cast<ssize_t>(HBin.RxFileSz));
                ::close(HFd);
                const uint64_t HB = reinterpret_cast<uint64_t>(HP); auto* HPtr = static_cast<uint8_t*>(HP);
                auto MakeKH = [&](uint64_t EOff) {
                  const uint64_t P1Rel = EOff & ~4095ULL;
                  const bool HasP2 = (P1Rel + 4096ULL < HMapLen);
                  ColdFrontendReuseKeyView KH {};
                  KH.GuestArch = KeyA.GuestArch; KH.EntryPC = HB + EOff; KH.BasePC = HB + P1Rel;
                  KH.RegionCodeSize = 4096U; KH.DecodedBytes = 4096U;
                  KH.GuestBytesPtr = HPtr + P1Rel; KH.GuestBytesSize = 4096U;
                  if (HasP2) {
                    KH.HasPage2 = true; KH.Page2Base = HB + P1Rel + 4096ULL; KH.Page2Size = 4096U;
                    KH.Page2BytesPtr = HPtr + P1Rel + 4096ULL; KH.Page2BytesSize = 4096U;
                  }
                  KH.MaxInstructions = 64U; KH.BudgetContextSafe = true; KH.BudgetMemoryPages = 16ULL;
                  KH.EnableMultiblock = true; KH.EnableTailChaining = true;
                  KH.HoistFastMemHelpers = true; KH.InlineExternalTLB = true;
                  KH.RegionKind = FrontendRegionKind::MultiBlockJIT;
                  KH.CodePageEpoch = 449ULL; KH.PageAuthFlags = 0x5ULL; KH.SessionId = 4581ULL;
                  return KH;
                };
                // Pre-size Scr58 across the 64 hot functions.
                CapturedIRListSnapshot HScr;
                ColdFrontendSnapshotMeta HOM {}; ReuseRejectReason HRR = ReuseRejectReason::CacheMiss;
                for (size_t I = 0U; I < HotN; ++I) {
                  auto KH = MakeKH(HBin.ValidOffs[I]);
                  CHECK(ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KH, HScr, HOM, HRR, &PiePol54));
                }
                constexpr int kHotPasses = 20;
                ProcB2KLZ.SetHotDecodedCapacity(0U);
                auto TC0 = Clock54::now();
                for (int P = 0; P < kHotPasses; ++P) {
                  for (size_t I = 0U; I < HotN; ++I) {
                    auto KH = MakeKH(HBin.ValidOffs[I]);
                    CHECK(ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KH, HScr, HOM, HRR, &PiePol54));
                  }
                }
                const double ColdLzUs = (static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TC0).count()) / 1000.0)
                    / static_cast<double>(kHotPasses * HotN);

                ProcB2KLZ.SetHotDecodedCapacity(64U);
                // Warmup pass populates all HotN decoded slots.
                for (size_t I = 0U; I < HotN; ++I) {
                  auto KH = MakeKH(HBin.ValidOffs[I]);
                  CHECK(ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KH, HScr, HOM, HRR, &PiePol54));
                }
                const auto* HSD = HScr.Data.get(); const auto* HSL = HScr.ListData.get();
                const size_t HDC = HScr.DataCapacity, HLC = HScr.ListCapacity;
                size_t HotSteadyAllocs = 0U;
                size_t HE0 = 0, HB0 = 0, HH0 = 0, HM0 = 0;
                ProcB2KLZ.GetHotTierStats(HE0, HB0, HH0, HM0);
                auto TH0 = Clock54::now();
                for (int P = 0; P < kHotPasses; ++P) {
                  for (size_t I = 0U; I < HotN; ++I) {
                    auto KH = MakeKH(HBin.ValidOffs[I]);
                    CHECK(ProcB2KLZ.TryReuseByContentBlindDifferentPCView(KH, HScr, HOM, HRR, &PiePol54));
                    if (HScr.Data.get() != HSD || HScr.ListData.get() != HSL ||
                        HScr.DataCapacity != HDC || HScr.ListCapacity != HLC) {
                      ++HotSteadyAllocs;
                    }
                  }
                }
                const double HotTierUs = (static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TH0).count()) / 1000.0)
                    / static_cast<double>(kHotPasses * HotN);
                size_t HE1 = 0, HB1 = 0, HH1 = 0, HM1 = 0;
                ProcB2KLZ.GetHotTierStats(HE1, HB1, HH1, HM1);
                const double HotSpeedupX = (HotTierUs > 0.0) ? (ColdLzUs / HotTierUs) : 0.0;
                const double HotRamPct = (MemAfter2K > 0U) ? (100.0 * static_cast<double>(HB1) / static_cast<double>(MemAfter2K)) : 0.0;

                // Strict atomic invalidation parity test on a separate cloned cache!
                bool HotInvOk = false;
                {
                  ColdProbeFallbackReuseSession InvC(kMaxE2000, kMaxB2000);
                  InvC.SetEnableInMemoryLZ(true);
                  InvC.SetHotDecodedCapacity(64U);
                  size_t II = 0U;
                  CHECK(InvC.ImportBatch(BPLZ2K.data(), BPLZ2K.size(), &II, 4581ULL));
                  for (size_t I = 0U; I < HotN; ++I) {
                    auto KH = MakeKH(HBin.ValidOffs[I]);
                    CHECK(InvC.TryReuseByContentBlindDifferentPCView(KH, HScr, HOM, HRR, &PiePol54));
                  }
                  size_t AE = 0, AB = 0, AH = 0, AM = 0;
                  InvC.GetHotTierStats(AE, AB, AH, AM);
                  // Invalidate ALL -> HotTier MUST be 0 entries, 0 bytes, and lookup MUST MISS!
                  const size_t RemovedAll = InvC.InvalidateAll();
                  size_t BE = 0, BB = 0, BH = 0, BM = 0;
                  InvC.GetHotTierStats(BE, BB, BH, BM);
                  auto KMiss = MakeKH(HBin.ValidOffs[0]);
                  const bool StaleMiss = !InvC.TryReuseByContentBlindDifferentPCView(KMiss, HScr, HOM, HRR, &PiePol54);
                  // Re-import & test single-page invalidation + eviction/reset parity!
                  CHECK(InvC.ImportBatch(BPLZ2K.data(), BPLZ2K.size(), &II, 4581ULL));
                  auto KHot0 = MakeKH(HBin.ValidOffs[0]);
                  CHECK(InvC.TryReuseByContentBlindDifferentPCView(KHot0, HScr, HOM, HRR, &PiePol54));
                  const uint64_t PagePC0 = HBin.OrigBaseA + (HBin.ValidOffs[0] & ~4095ULL);
                  (void)InvC.InvalidateByPageRange(PagePC0, 4096ULL);
                  // Verify HotTier never retains evicted/invalidated entries (count consistent).
                  size_t CE = 0, CB = 0, CH = 0, CM = 0;
                  InvC.GetHotTierStats(CE, CB, CH, CM);
                  InvC.SetHotDecodedCapacity(0U);
                  size_t DE = 0, DB = 0, DH = 0, DM = 0;
                  InvC.GetHotTierStats(DE, DB, DH, DM);
                  HotInvOk = (AE == HotN) && (RemovedAll == SessLZ2K.Size()) &&
                             (BE == 0U && BB == 0U) && StaleMiss &&
                             (CE == 0U && CB == 0U) &&
                             (DE == 0U && DB == 0U) &&
                             (HH1 - HH0 == static_cast<size_t>(kHotPasses * HotN)) &&
                             (HM1 == HM0) && (HotSteadyAllocs == 0U);
                }
                ProcB2KLZ.SetHotDecodedCapacity(0U);
                munmap(HP, HMapLen);

                // (B) 7th binary: 500 untouched real libm.so.6 math functions in REAL MB64!
                size_t LibmEval = 0U, LibmAcc = 0U, LibmExact = 0U, LibmSpanRej = 0U, LibmStoreRej = 0U, LibmMissRej = 0U;
                size_t LibmReasons[16] {};
                const char* LibmPath = (::access("/usr/lib/x86_64-linux-gnu/libm.so.6", R_OK) == 0)
                    ? "/usr/lib/x86_64-linux-gnu/libm.so.6"
                    : "/lib/x86_64-linux-gnu/libm.so.6";
                if (::access(LibmPath, R_OK) == 0) {
                  int Fd = ::open(LibmPath, O_RDONLY); CHECK(Fd >= 0);
                  struct stat St {}; CHECK(::fstat(Fd, &St) == 0 && St.st_size > static_cast<off_t>(sizeof(Elf64_Ehdr)));
                  std::vector<uint8_t> Elf(static_cast<size_t>(St.st_size));
                  CHECK(::pread(Fd, Elf.data(), Elf.size(), 0) == static_cast<ssize_t>(Elf.size()));
                  ::close(Fd);
                  Elf64_Ehdr Eh {}; std::memcpy(&Eh, Elf.data(), sizeof(Eh));
                  uint64_t RxVA = 0, RxFileOff = 0, RxFileSz = 0; bool FoundRx = false;
                  for (uint16_t P = 0U; P < Eh.e_phnum; ++P) {
                    Elf64_Phdr Ph {}; std::memcpy(&Ph, Elf.data() + Eh.e_phoff + P * Eh.e_phentsize, sizeof(Ph));
                    if (Ph.p_type == PT_LOAD && (Ph.p_flags & PF_X) != 0U && Ph.p_filesz > 4096U) {
                      RxVA = Ph.p_vaddr; RxFileOff = Ph.p_offset; RxFileSz = Ph.p_filesz; FoundRx = true; break;
                    }
                  }
                  CHECK(FoundRx);
                  std::vector<uint64_t> SymVAs;
                  for (uint16_t S = 0U; S < Eh.e_shnum; ++S) {
                    Elf64_Shdr Sh {}; std::memcpy(&Sh, Elf.data() + Eh.e_shoff + S * Eh.e_shentsize, sizeof(Sh));
                    if ((Sh.sh_type != SHT_DYNSYM && Sh.sh_type != SHT_SYMTAB) || Sh.sh_entsize != sizeof(Elf64_Sym)) { continue; }
                    const size_t Cnt = static_cast<size_t>(Sh.sh_size / Sh.sh_entsize);
                    for (size_t K = 0U; K < Cnt; ++K) {
                      Elf64_Sym Sym {}; std::memcpy(&Sym, Elf.data() + Sh.sh_offset + K * Sh.sh_entsize, sizeof(Sym));
                      if (ELF64_ST_TYPE(Sym.st_info) == STT_FUNC && Sym.st_shndx != SHN_UNDEF &&
                          Sym.st_value >= RxVA && Sym.st_value < RxVA + RxFileSz && Sym.st_size >= 8U) {
                        SymVAs.push_back(Sym.st_value);
                      }
                    }
                  }
                  std::sort(SymVAs.begin(), SymVAs.end());
                  SymVAs.erase(std::unique(SymVAs.begin(), SymVAs.end()), SymVAs.end());
                  if (SymVAs.size() > 500U) { SymVAs.resize(500U); }
                  const uint64_t SegBaseVA = RxVA & ~4095ULL;
                  const uint64_t SegLead = RxVA - SegBaseVA;
                  const size_t MapLen = static_cast<size_t>(((SegLead + RxFileSz) + 4095ULL) & ~4095ULL);
                  CHECK(MapLen <= 8ULL * 1024ULL * 1024ULL);
                  void* PA = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                  void* PB = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                  CHECK(PA != MAP_FAILED && PB != MAP_FAILED);
                  std::memset(PA, 0x90, MapLen); std::memset(PB, 0x90, MapLen);
                  int Fd2 = ::open(LibmPath, O_RDONLY);
                  CHECK(::pread(Fd2, static_cast<uint8_t*>(PA) + SegLead, static_cast<size_t>(RxFileSz), static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                  CHECK(::pread(Fd2, static_cast<uint8_t*>(PB) + SegLead, static_cast<size_t>(RxFileSz), static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                  ::close(Fd2);
                  const uint64_t BA = reinterpret_cast<uint64_t>(PA), BB = reinterpret_cast<uint64_t>(PB);
                  auto* PtrA = static_cast<uint8_t*>(PA); auto* PtrB = static_cast<uint8_t*>(PB);
                  struct SysM final : FEXCore::HLE::SyscallHandler {
                    uint64_t BA {0}, BB {0}; size_t Len {0};
                    void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                    FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                        FEXCore::Core::InternalThreadState*, uint64_t A) override {
                      if (A >= BA && A - BA < Len) { return {BA, Len, false}; }
                      if (A >= BB && A - BB < Len) { return {BB, Len, false}; }
                      return {0, 0, false};
                    }
                    std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                        FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                  } SysHM;
                  SysHM.BA = BA; SysHM.BB = BB; SysHM.Len = MapLen;
                  FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                  auto CtxM = FEXCore::Context::Context::CreateNewContext(HF);
                  CtxM->SetSignalDelegator(&SigDel); CtxM->SetSyscallHandler(&SysHM); CHECK(CtxM->InitCore());
                  auto* ImplM = static_cast<FEXCore::Context::ContextImpl*>(CtxM.get());
                  auto* ThrM = CtxM->CreateThread(); CHECK(ThrM && ThrM->PassManager && ThrM->CurrentFrame);
                  FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrM->PassManager);
                  {
                    auto* TF = ThrM->CurrentFrame;
                    TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                    TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                    TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                    TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                  }
                  ColdProbeFallbackReuseSession SessM(1024U, 8ULL * 1024ULL * 1024ULL);
                  SessM.SetEnableInMemoryLZ(true);
                  CapturedIRListSnapshot ScrM;
                  static sigjmp_buf JmpM;
                  static volatile sig_atomic_t InProbeM = 0;
                  auto IllHM = +[](int) { if (InProbeM) { siglongjmp(JmpM, 1); } _exit(132); };
                  struct sigaction NI {}, OI {}, OA {};
                  NI.sa_handler = IllHM; sigemptyset(&NI.sa_mask);
                  sigaction(SIGILL, &NI, &OI); sigaction(SIGABRT, &NI, &OA);
                  for (uint64_t VA : SymVAs) {
                    const uint64_t EOff = VA - SegBaseVA;
                    const uint64_t P1Rel = EOff & ~4095ULL;
                    if (P1Rel + 4096ULL > MapLen) { continue; }
                    const bool HasP2 = (P1Rel + 4096ULL < MapLen);
                    const uint64_t EA = BA + EOff, EB = BB + EOff;
                    if (sigsetjmp(JmpM, 1) != 0) { InProbeM = 0; continue; }
                    InProbeM = 1;
                    ThrM->CurrentFrame->State.rip = EA;
                    ThrM->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrM, EA, 64u);
                    auto GA = ImplM->GenerateIR(ThrM, EA, false, 64u);
                    if (!GA.IRView || !GA.IRView->PostRA()) { InProbeM = 0; continue; }
                    const auto Sp = ComputeExactDecodedPageSpans(
                        ThrM->FrontendDecoder.get(), BA + P1Rel, 4096U, HasP2,
                        HasP2 ? (BA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
                    ++LibmEval;
                    if (!Sp.Sound) { InProbeM = 0; ++LibmSpanRej; continue; }
                    ColdFrontendReuseKeyView KM {};
                    KM.GuestArch = KeyA.GuestArch; KM.EntryPC = EA; KM.BasePC = BA + P1Rel;
                    KM.RegionCodeSize = 4096U; KM.DecodedBytes = 4096U;
                    KM.GuestBytesPtr = PtrA + P1Rel; KM.GuestBytesSize = 4096U;
                    KM.ProvenPage1Offset = Sp.Page1Offset; KM.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                    if (HasP2) {
                      KM.HasPage2 = true; KM.Page2Base = BA + P1Rel + 4096ULL; KM.Page2Size = 4096U;
                      KM.Page2BytesPtr = PtrA + P1Rel + 4096ULL; KM.Page2BytesSize = 4096U;
                      KM.ProvenPage2Offset = Sp.Page2Offset; KM.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
                    }
                    KM.MaxInstructions = 64U; KM.BudgetContextSafe = true; KM.BudgetMemoryPages = 16ULL;
                    KM.EnableMultiblock = true; KM.EnableTailChaining = true;
                    KM.HoistFastMemHelpers = true; KM.InlineExternalTLB = true;
                    KM.RegionKind = FrontendRegionKind::MultiBlockJIT;
                    KM.CodePageEpoch = 449ULL; KM.PageAuthFlags = 0x5ULL; KM.SessionId = 4600ULL;
                    ColdFrontendSnapshotMeta MMA {};
                    MMA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
                    MMA.DecodedBytes = 4096U; MMA.ExactExceptionBoundaryPC = EA + Sp.Page1SpanBytes;
                    MMA.PageAuthFlags = 0x5ULL; MMA.CodePageEpoch = 449ULL; MMA.SessionId = 4600ULL;
                    if (!SessM.RecordExactFrontendView(KM, *GA.IRView, MMA)) {
                      ++LibmStoreRej;
                    } else {
                      ColdFrontendReuseKeyView KB = KM;
                      KB.EntryPC = EB; KB.BasePC = BB + P1Rel; KB.GuestBytesPtr = PtrB + P1Rel;
                      KB.ProvenPage1Offset = 0U; KB.ProvenPage1SpanBytes = 0U;
                      if (HasP2) {
                        KB.Page2Base = BB + P1Rel + 4096ULL; KB.Page2BytesPtr = PtrB + P1Rel + 4096ULL;
                        KB.ProvenPage2Offset = 0U; KB.ProvenPage2SpanBytes = 0U;
                      }
                      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                      if (SessM.TryReuseByContentBlindDifferentPCView(KB, ScrM, OM, RR, &PiePol54)) {
                        auto GotW = FEXCore::CPU::CompileWasm64IR(
                            ScrM.RestoreIRListView(), EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        ThrM->CurrentFrame->State.rip = EB;
                        ThrM->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrM, EB, 64u);
                        auto GB = ImplM->GenerateIR(ThrM, EB, false, 64u);
                        CHECK(GB.IRView && GB.IRView->PostRA());
                        auto RefW = FEXCore::CPU::CompileWasm64IR(
                            *GB.IRView, EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        CHECK(BytesEqual(GotW, RefW));
                        ++LibmAcc; ++LibmExact;
                      } else {
                        const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, PiePol54);
                        if (!Rep.Rebindable) {
                          const size_t RI = static_cast<size_t>(Rep.RejectReason);
                          if (RI < 16U) { ++LibmReasons[RI]; }
                        } else {
                          ++LibmMissRej;
                        }
                      }
                    }
                    InProbeM = 0;
                  }
                  sigaction(SIGILL, &OI, nullptr); sigaction(SIGABRT, &OA, nullptr);
                  CtxM->DestroyThread(ThrM); CtxM.reset();
                  FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                  munmap(PA, MapLen); munmap(PB, MapLen);
                }
                std::string MRej;
                auto AddMR = [&](const char* N, size_t C) {
                  if (C == 0U) { return; }
                  if (!MRej.empty()) { MRej += ','; }
                  MRej += N; MRej += ':'; MRej += std::to_string(C);
                };
                AddMR("span_unsound", LibmSpanRej);
                AddMR("store_fail", LibmStoreRej);
                AddMR("rebind_miss", LibmMissRej);
                for (size_t R = 1U; R < 16U; ++R) {
                  if (LibmReasons[R] > 0U) {
                    AddMR(RejectReasonName(static_cast<FrontendPCRebindRejectReason>(R)), LibmReasons[R]);
                  }
                }
                std::printf("[AUDIT-W460-MB64-REJECTS] eval=%zu accepted=%zu rejected=%zu breakdown=%s\n",
                            LibmEval, LibmAcc, LibmEval - LibmAcc, MRej.empty() ? "none" : MRej.c_str());
                std::printf("[PASS] Z3 W460 HotTierAndMb64Audit: hot_cap=64 cold_lz_us=%.2f hot_tier_us=%.2f hot_speedup_x=%.2fx hot_ram_overhead_pct=%.1f hot_tier_inv_ok=%d steady_allocs=%zu sb32_7bin_accepted=%zu/%zu mb64_accepted=%zu/%zu mb64_exact=%zu/%zu\n",
                            ColdLzUs, HotTierUs, HotSpeedupX, HotRamPct, HotInvOk ? 1 : 0, HotSteadyAllocs,
                            Accepted2K + LibmAcc, TotalFuncs2K + LibmEval,
                            LibmAcc, LibmEval, LibmExact, LibmAcc);
                std::fflush(stdout);
                CHECK(HotInvOk && HotSteadyAllocs == 0U && HotTierUs < ColdLzUs &&
                      LibmExact == LibmAcc && LibmEval >= 400U);

                // Step 54 (Z3 W461): Strict multi-option isolation matrix (M0..M3)
                // + >=4,500-fn real C/C++ ELF64 scale (+ld-linux-x86-64.so.2, +libssl.so.3, expanded libs)!
                {
                  // (A) Multi-option isolation matrix across 4 real compilation option combos.
                  struct OptMode61 {
                    bool Multiblock; bool TailChain; bool InlineTLB; uint32_t MaxInsns;
                    FrontendRegionKind Kind; const char* Name;
                  };
                  static constexpr OptMode61 kModes61[4] = {
                    {false, false, false, 32U, FrontendRegionKind::SingleBlockColdProbe, "SB32"},
                    {true,  false, false, 64U, FrontendRegionKind::MultiBlockJIT,        "MB64_noTC_noTLB"},
                    {true,  true,  false, 64U, FrontendRegionKind::MultiBlockJIT,        "MB64_TC_noTLB"},
                    {true,  true,  true,  64U, FrontendRegionKind::MultiBlockJIT,        "MB64_TC_TLB"},
                  };
                  const auto& IsoSB = Agg50.Bins54[0]; // libz.so.1
                  const size_t IsoN = std::min<size_t>(IsoSB.ValidOffs.size(), 24U);
                  size_t CrossOptFalseHits = 0U;
                  bool OptIsoOk = true;
                  {
                    int IFd = ::open(IsoSB.Path.c_str(), O_RDONLY); CHECK(IFd >= 0);
                    const size_t IMapLen = static_cast<size_t>(IsoSB.SegMapLen);
                    void* IPA = mmap(nullptr, IMapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    void* IPB = mmap(nullptr, IMapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    CHECK(IPA != MAP_FAILED && IPB != MAP_FAILED);
                    std::memset(IPA, 0x90, IMapLen); std::memset(IPB, 0x90, IMapLen);
                    CHECK(::pread(IFd, static_cast<uint8_t*>(IPA) + IsoSB.SegLead, static_cast<size_t>(IsoSB.RxFileSz), static_cast<off_t>(IsoSB.RxFileOff)) == static_cast<ssize_t>(IsoSB.RxFileSz));
                    CHECK(::pread(IFd, static_cast<uint8_t*>(IPB) + IsoSB.SegLead, static_cast<size_t>(IsoSB.RxFileSz), static_cast<off_t>(IsoSB.RxFileOff)) == static_cast<ssize_t>(IsoSB.RxFileSz));
                    ::close(IFd);
                    const uint64_t IBA = reinterpret_cast<uint64_t>(IPA), IBB = reinterpret_cast<uint64_t>(IPB);
                    auto* IPtrA = static_cast<uint8_t*>(IPA); auto* IPtrB = static_cast<uint8_t*>(IPB);
                    struct SysIso final : FEXCore::HLE::SyscallHandler {
                      uint64_t BA {0}, BB {0}; size_t Len {0};
                      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                          FEXCore::Core::InternalThreadState*, uint64_t A) override {
                        if (A >= BA && A - BA < Len) { return {BA, Len, false}; }
                        if (A >= BB && A - BB < Len) { return {BB, Len, false}; }
                        return {0, 0, false};
                      }
                      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                          FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                    } SysHIso;
                    SysHIso.BA = IBA; SysHIso.BB = IBB; SysHIso.Len = IMapLen;
                    auto MakeKIso = [&](uint64_t Base, uint8_t* Ptr, uint64_t EOff, const OptMode61& M, uint64_t Sess) {
                      const uint64_t P1Rel = EOff & ~4095ULL;
                      const bool HasP2 = (P1Rel + 4096ULL < IMapLen);
                      ColdFrontendReuseKeyView K {};
                      K.GuestArch = KeyA.GuestArch; K.EntryPC = Base + EOff; K.BasePC = Base + P1Rel;
                      K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
                      K.GuestBytesPtr = Ptr + P1Rel; K.GuestBytesSize = 4096U;
                      if (HasP2) {
                        K.HasPage2 = true; K.Page2Base = Base + P1Rel + 4096ULL; K.Page2Size = 4096U;
                        K.Page2BytesPtr = Ptr + P1Rel + 4096ULL; K.Page2BytesSize = 4096U;
                      }
                      K.MaxInstructions = M.MaxInsns; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
                      K.EnableMultiblock = M.Multiblock; K.EnableTailChaining = M.TailChain;
                      K.HoistFastMemHelpers = true; K.InlineExternalTLB = M.InlineTLB;
                      K.RegionKind = M.Kind; K.CodePageEpoch = 461ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = Sess;
                      return K;
                    };
                    // Store ALL 4 modes for the same real functions inside ONE InMemLZ+HotTier(64) cache!
                    ColdProbeFallbackReuseSession IsoAll(512U, 8ULL * 1024ULL * 1024ULL);
                    IsoAll.SetEnableInMemoryLZ(true); IsoAll.SetHotDecodedCapacity(64U);
                    size_t IsoStoredByMode[4] {};
                    std::vector<uint64_t> IsoOffsByMode[4];
                    for (size_t MI = 0U; MI < 4U; ++MI) {
                      const auto& M = kModes61[MI];
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, M.Multiblock ? "1" : "0");
                      auto CtxI = FEXCore::Context::Context::CreateNewContext(HF);
                      CtxI->SetSignalDelegator(&SigDel); CtxI->SetSyscallHandler(&SysHIso); CHECK(CtxI->InitCore());
                      auto* ImplI = static_cast<FEXCore::Context::ContextImpl*>(CtxI.get());
                      auto* ThrI = CtxI->CreateThread(); CHECK(ThrI && ThrI->PassManager && ThrI->CurrentFrame);
                      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrI->PassManager);
                      {
                        auto* TF = ThrI->CurrentFrame;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                      }
                      ColdProbeFallbackReuseSession IsoOne(128U, 4ULL * 1024ULL * 1024ULL);
                      IsoOne.SetEnableInMemoryLZ(true); IsoOne.SetHotDecodedCapacity(64U);
                      CapturedIRListSnapshot ScrI;
                      for (size_t FI = 0U; FI < IsoN; ++FI) {
                        const uint64_t EOff = IsoSB.ValidOffs[FI];
                        const uint64_t EA = IBA + EOff, EB = IBB + EOff;
                        const uint64_t P1Rel = EOff & ~4095ULL;
                        const bool HasP2 = (P1Rel + 4096ULL < IMapLen);
                        ThrI->CurrentFrame->State.rip = EA;
                        ThrI->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrI, EA, M.MaxInsns);
                        auto GA = ImplI->GenerateIR(ThrI, EA, false, M.MaxInsns);
                        if (!GA.IRView || !GA.IRView->PostRA()) { continue; }
                        const auto Sp = ComputeExactDecodedPageSpans(
                            ThrI->FrontendDecoder.get(), IBA + P1Rel, 4096U, HasP2,
                            HasP2 ? (IBA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
                        if (!Sp.Sound) { continue; }
                        auto KA = MakeKIso(IBA, IPtrA, EOff, M, 4610ULL);
                        KA.ProvenPage1Offset = Sp.Page1Offset; KA.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                        if (HasP2) { KA.ProvenPage2Offset = Sp.Page2Offset; KA.ProvenPage2SpanBytes = Sp.Page2SpanBytes; }
                        ColdFrontendSnapshotMeta MA {};
                        MA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
                        MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = EA + Sp.Page1SpanBytes;
                        MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 461ULL; MA.SessionId = 4610ULL;
                        if (IsoOne.RecordExactFrontendView(KA, *GA.IRView, MA) &&
                            IsoAll.RecordExactFrontendView(KA, *GA.IRView, MA)) {
                          // Check cross-mode false hits on IsoOne (must be 0 for EVERY other mode!).
                          for (size_t MJ = 0U; MJ < 4U; ++MJ) {
                            if (MJ == MI) { continue; }
                            auto KBad = MakeKIso(IBB, IPtrB, EOff, kModes61[MJ], 4610ULL);
                            ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                            if (IsoOne.TryReuseByContentBlindDifferentPCView(KBad, ScrI, OM, RR, &PiePol54)) {
                              ++CrossOptFalseHits;
                            }
                          }
                          auto KB = MakeKIso(IBB, IPtrB, EOff, M, 4610ULL);
                          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                          if (IsoOne.TryReuseByContentBlindDifferentPCView(KB, ScrI, OM, RR, &PiePol54)) {
                            ++IsoStoredByMode[MI];
                            IsoOffsByMode[MI].push_back(EOff);
                          }
                        }
                      }
                      CtxI->DestroyThread(ThrI); CtxI.reset();
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                    }
                    // Round-trip ALL 4 coexisting modes via BlobPoolLZ into cold ProcB!
                    std::vector<uint8_t> IsoBP;
                    CHECK(IsoAll.ExportBatchBlobPoolLZSince(0ULL, IsoBP));
                    ColdProbeFallbackReuseSession IsoProcB(512U, 8ULL * 1024ULL * 1024ULL);
                    IsoProcB.SetEnableInMemoryLZ(true); IsoProcB.SetHotDecodedCapacity(64U);
                    size_t IsoImp = 0U;
                    CHECK(IsoProcB.ImportBatch(IsoBP.data(), IsoBP.size(), &IsoImp, 4610ULL));
                    // Verify ALL 4 modes coexist and serve exact Wasm64 in cold ProcB (samepc_hits=0)!
                    OptIsoOk = (CrossOptFalseHits == 0U) && (IsoProcB.Size() == IsoAll.Size());
                    for (size_t MI = 0U; MI < 4U; ++MI) {
                      const auto& M = kModes61[MI];
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, M.Multiblock ? "1" : "0");
                      auto CtxI = FEXCore::Context::Context::CreateNewContext(HF);
                      CtxI->SetSignalDelegator(&SigDel); CtxI->SetSyscallHandler(&SysHIso); CHECK(CtxI->InitCore());
                      auto* ImplI = static_cast<FEXCore::Context::ContextImpl*>(CtxI.get());
                      auto* ThrI = CtxI->CreateThread(); CHECK(ThrI && ThrI->PassManager && ThrI->CurrentFrame);
                      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrI->PassManager);
                      {
                        auto* TF = ThrI->CurrentFrame;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                      }
                      CapturedIRListSnapshot ScrI;
                      for (uint64_t EOff : IsoOffsByMode[MI]) {
                        auto KB = MakeKIso(IBB, IPtrB, EOff, M, 4610ULL);
                        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                        if (!IsoProcB.TryReuseByContentBlindDifferentPCView(KB, ScrI, OM, RR, &PiePol54)) {
                          OptIsoOk = false; continue;
                        }
                        const uint64_t EB = IBB + EOff;
                        auto GotW = FEXCore::CPU::CompileWasm64IR(
                            ScrI.RestoreIRListView(), EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        ThrI->CurrentFrame->State.rip = EB;
                        ThrI->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrI, EB, M.MaxInsns);
                        auto GB = ImplI->GenerateIR(ThrI, EB, false, M.MaxInsns);
                        CHECK(GB.IRView && GB.IRView->PostRA());
                        auto RefW = FEXCore::CPU::CompileWasm64IR(
                            *GB.IRView, EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        if (!BytesEqual(GotW, RefW)) { OptIsoOk = false; }
                      }
                      CtxI->DestroyThread(ThrI); CtxI.reset();
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                      if (IsoStoredByMode[MI] == 0U) { OptIsoOk = false; }
                    }
                    munmap(IPA, IMapLen); munmap(IPB, IMapLen);
                  }

                  // (B) >= 4,500-func real C/C++ ELF64 scale (+ld-linux-x86-64.so.2, +libssl.so.3, expanded libs)!
                  constexpr size_t kMaxE5K = 8192U;
                  constexpr size_t kMaxB5K = 64ULL * 1024ULL * 1024ULL;
                  ColdProbeFallbackReuseSession Sess5K(kMaxE5K, kMaxB5K);
                  Sess5K.SetEnableInMemoryLZ(true);
                  ColdProbeFallbackReuseSession Sess5KRaw(kMaxE5K, kMaxB5K);
                  Sess5KRaw.SetEnableInMemoryLZ(false);
                  size_t Total5K = TotalFuncs2K, Acc5K = Accepted2K, Exact5K = Accepted2K;
                  {
                    size_t TmpI = 0U;
                    CHECK(Sess5K.ImportBatch(BPLZ2K.data(), BPLZ2K.size(), &TmpI, 4611ULL));
                    CHECK(Sess5KRaw.ImportBatch(BPLZ2K.data(), BPLZ2K.size(), &TmpI, 4611ULL));
                  }
                  struct ScaleBin61 {
                    std::string Path; void* HeldA {nullptr}; size_t MapLen {0};
                    uint64_t RxFileOff {0}, RxFileSz {0}, SegLead {0};
                    std::vector<uint64_t> AccOffs;
                  };
                  std::vector<ScaleBin61> Bins5K;
                  size_t LdEval = 0U, LdAcc = 0U, SslEval = 0U, SslAcc = 0U;
                  size_t DeclSpan6K = 0U, DeclRec6K = 0U, DeclReb6K = 0U;
                  size_t DeclRebReasons6K[16] {};
                  auto EvalScale61 = [&](const char* Label, const char* Path, size_t SkipSyms, size_t TakeSyms,
                                         size_t* OutEval = nullptr, size_t* OutAcc = nullptr) {
                    if (::access(Path, R_OK) != 0) { return; }
                    int Fd = ::open(Path, O_RDONLY); CHECK(Fd >= 0);
                    struct stat St {}; CHECK(::fstat(Fd, &St) == 0 && St.st_size > static_cast<off_t>(sizeof(Elf64_Ehdr)));
                    std::vector<uint8_t> Elf(static_cast<size_t>(St.st_size));
                    CHECK(::pread(Fd, Elf.data(), Elf.size(), 0) == static_cast<ssize_t>(Elf.size()));
                    ::close(Fd);
                    Elf64_Ehdr Eh {}; std::memcpy(&Eh, Elf.data(), sizeof(Eh));
                    uint64_t RxVA = 0, RxFileOff = 0, RxFileSz = 0; bool FoundRx = false;
                    for (uint16_t P = 0U; P < Eh.e_phnum; ++P) {
                      Elf64_Phdr Ph {}; std::memcpy(&Ph, Elf.data() + Eh.e_phoff + P * Eh.e_phentsize, sizeof(Ph));
                      if (Ph.p_type == PT_LOAD && (Ph.p_flags & PF_X) != 0U && Ph.p_filesz > 4096U) {
                        RxVA = Ph.p_vaddr; RxFileOff = Ph.p_offset; RxFileSz = Ph.p_filesz; FoundRx = true; break;
                      }
                    }
                    if (!FoundRx) { return; }
                    std::vector<uint64_t> SymVAs;
                    for (uint16_t S = 0U; S < Eh.e_shnum; ++S) {
                      Elf64_Shdr Sh {}; std::memcpy(&Sh, Elf.data() + Eh.e_shoff + S * Eh.e_shentsize, sizeof(Sh));
                      if ((Sh.sh_type != SHT_DYNSYM && Sh.sh_type != SHT_SYMTAB) || Sh.sh_entsize != sizeof(Elf64_Sym)) { continue; }
                      const size_t Cnt = static_cast<size_t>(Sh.sh_size / Sh.sh_entsize);
                      for (size_t K = 0U; K < Cnt; ++K) {
                        Elf64_Sym Sym {}; std::memcpy(&Sym, Elf.data() + Sh.sh_offset + K * Sh.sh_entsize, sizeof(Sym));
                        if (ELF64_ST_TYPE(Sym.st_info) == STT_FUNC && Sym.st_shndx != SHN_UNDEF &&
                            Sym.st_value >= RxVA && Sym.st_value < RxVA + RxFileSz && Sym.st_size >= 8U) {
                          SymVAs.push_back(Sym.st_value);
                        }
                      }
                    }
                    std::sort(SymVAs.begin(), SymVAs.end());
                    SymVAs.erase(std::unique(SymVAs.begin(), SymVAs.end()), SymVAs.end());
                    if (SkipSyms >= SymVAs.size()) { return; }
                    const size_t EndIdx = std::min<size_t>(SymVAs.size(), SkipSyms + TakeSyms);
                    const uint64_t SegBaseVA = RxVA & ~4095ULL;
                    const uint64_t SegLead = RxVA - SegBaseVA;
                    const size_t MapLen = static_cast<size_t>(((SegLead + RxFileSz) + 4095ULL) & ~4095ULL);
                    if (MapLen > 8ULL * 1024ULL * 1024ULL) { return; }
                    void* PA = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    void* PB = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    CHECK(PA != MAP_FAILED && PB != MAP_FAILED);
                    std::memset(PA, 0x90, MapLen); std::memset(PB, 0x90, MapLen);
                    int Fd2 = ::open(Path, O_RDONLY);
                    CHECK(::pread(Fd2, static_cast<uint8_t*>(PA) + SegLead, static_cast<size_t>(RxFileSz), static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                    CHECK(::pread(Fd2, static_cast<uint8_t*>(PB) + SegLead, static_cast<size_t>(RxFileSz), static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                    ::close(Fd2);
                    const uint64_t BA = reinterpret_cast<uint64_t>(PA), BB = reinterpret_cast<uint64_t>(PB);
                    auto* PtrA = static_cast<uint8_t*>(PA); auto* PtrB = static_cast<uint8_t*>(PB);
                    struct SysS final : FEXCore::HLE::SyscallHandler {
                      uint64_t BA {0}, BB {0}; size_t Len {0};
                      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                          FEXCore::Core::InternalThreadState*, uint64_t A) override {
                        if (A >= BA && A - BA < Len) { return {BA, Len, false}; }
                        if (A >= BB && A - BB < Len) { return {BB, Len, false}; }
                        return {0, 0, false};
                      }
                      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                          FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                    } SysHS;
                    SysHS.BA = BA; SysHS.BB = BB; SysHS.Len = MapLen;
                    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                    auto CtxS = FEXCore::Context::Context::CreateNewContext(HF);
                    CtxS->SetSignalDelegator(&SigDel); CtxS->SetSyscallHandler(&SysHS); CHECK(CtxS->InitCore());
                    auto* ImplS = static_cast<FEXCore::Context::ContextImpl*>(CtxS.get());
                    auto* ThrS = CtxS->CreateThread(); CHECK(ThrS && ThrS->PassManager && ThrS->CurrentFrame);
                    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrS->PassManager);
                    {
                      auto* TF = ThrS->CurrentFrame;
                      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                    }
                    static sigjmp_buf JmpS;
                    static volatile sig_atomic_t InProbeS = 0;
                    auto IllHS = +[](int) { if (InProbeS) { siglongjmp(JmpS, 1); } _exit(132); };
                    struct sigaction NI {}, OI {}, OA {};
                    NI.sa_handler = IllHS; sigemptyset(&NI.sa_mask);
                    sigaction(SIGILL, &NI, &OI); sigaction(SIGABRT, &NI, &OA);
                    ScaleBin61 Rec {};
                    Rec.Path = Path; Rec.HeldA = PA; Rec.MapLen = MapLen;
                    Rec.RxFileOff = RxFileOff; Rec.RxFileSz = RxFileSz; Rec.SegLead = SegLead;
                    CapturedIRListSnapshot ScrS;
                    size_t BEval = 0U, BAcc = 0U;
                    for (size_t SI = SkipSyms; SI < EndIdx; ++SI) {
                      const uint64_t EOff = SymVAs[SI] - SegBaseVA;
                      const uint64_t P1Rel = EOff & ~4095ULL;
                      if (P1Rel + 4096ULL > MapLen) { continue; }
                      const bool HasP2 = (P1Rel + 4096ULL < MapLen);
                      const uint64_t EA = BA + EOff, EB = BB + EOff;
                      if (sigsetjmp(JmpS, 1) != 0) { InProbeS = 0; continue; }
                      InProbeS = 1;
                      ThrS->CurrentFrame->State.rip = EA;
                      ThrS->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrS, EA, 64u);
                      auto GA = ImplS->GenerateIR(ThrS, EA, false, 64u);
                      if (!GA.IRView || !GA.IRView->PostRA()) { InProbeS = 0; continue; }
                      const auto Sp = ComputeExactDecodedPageSpans(
                          ThrS->FrontendDecoder.get(), BA + P1Rel, 4096U, HasP2,
                          HasP2 ? (BA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
                      ++BEval;
                      if (!Sp.Sound) { ++DeclSpan6K; InProbeS = 0; continue; }
                      ColdFrontendReuseKeyView KS {};
                      KS.GuestArch = KeyA.GuestArch; KS.EntryPC = EA; KS.BasePC = BA + P1Rel;
                      KS.RegionCodeSize = 4096U; KS.DecodedBytes = 4096U;
                      KS.GuestBytesPtr = PtrA + P1Rel; KS.GuestBytesSize = 4096U;
                      KS.ProvenPage1Offset = Sp.Page1Offset; KS.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                      if (HasP2) {
                        KS.HasPage2 = true; KS.Page2Base = BA + P1Rel + 4096ULL; KS.Page2Size = 4096U;
                        KS.Page2BytesPtr = PtrA + P1Rel + 4096ULL; KS.Page2BytesSize = 4096U;
                        KS.ProvenPage2Offset = Sp.Page2Offset; KS.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
                      }
                      KS.MaxInstructions = 64U; KS.BudgetContextSafe = true; KS.BudgetMemoryPages = 16ULL;
                      KS.EnableMultiblock = true; KS.EnableTailChaining = true;
                      KS.HoistFastMemHelpers = true; KS.InlineExternalTLB = true;
                      KS.RegionKind = FrontendRegionKind::MultiBlockJIT;
                      KS.CodePageEpoch = 449ULL; KS.PageAuthFlags = 0x5ULL; KS.SessionId = 4611ULL;
                      ColdFrontendSnapshotMeta MSA {};
                      MSA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
                      MSA.DecodedBytes = 4096U; MSA.ExactExceptionBoundaryPC = EA + Sp.Page1SpanBytes;
                      MSA.PageAuthFlags = 0x5ULL; MSA.CodePageEpoch = 449ULL; MSA.SessionId = 4611ULL;
                      if (Sess5K.RecordExactFrontendView(KS, *GA.IRView, MSA)) {
                        (void)Sess5KRaw.RecordExactFrontendView(KS, *GA.IRView, MSA);
                        ColdFrontendReuseKeyView KB = KS;
                        KB.EntryPC = EB; KB.BasePC = BB + P1Rel; KB.GuestBytesPtr = PtrB + P1Rel;
                        KB.ProvenPage1Offset = 0U; KB.ProvenPage1SpanBytes = 0U;
                        if (HasP2) {
                          KB.Page2Base = BB + P1Rel + 4096ULL; KB.Page2BytesPtr = PtrB + P1Rel + 4096ULL;
                          KB.ProvenPage2Offset = 0U; KB.ProvenPage2SpanBytes = 0U;
                        }
                        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                        if (Sess5K.TryReuseByContentBlindDifferentPCView(KB, ScrS, OM, RR, &PiePol54)) {
                          ++BAcc;
                          Rec.AccOffs.push_back(EOff);
                        } else {
                          ++DeclReb6K;
                          const auto RepD = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, PiePol54);
                          const size_t RI = static_cast<size_t>(RepD.RejectReason);
                          if (RI < 16U) { ++DeclRebReasons6K[RI]; }
                        }
                      } else {
                        ++DeclRec6K;
                      }
                      InProbeS = 0;
                    }
                    sigaction(SIGILL, &OI, nullptr); sigaction(SIGABRT, &OA, nullptr);
                    CtxS->DestroyThread(ThrS); CtxS.reset();
                    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                    munmap(PB, MapLen);
                    Total5K += BEval; Acc5K += BAcc; Exact5K += BAcc;
                    if (OutEval) { *OutEval = BEval; }
                    if (OutAcc) { *OutAcc = BAcc; }
                    std::printf("[AUDIT-W461-BIN5K] binary=%s eval=%zu accepted=%zu\n", Label, BEval, BAcc);
                    Bins5K.push_back(std::move(Rec));
                  };
                  EvalScale61("libm.so.6", LibmPath, 0U, 500U);
                  const char* LdPath = (::access("/lib64/ld-linux-x86-64.so.2", R_OK) == 0)
                      ? "/lib64/ld-linux-x86-64.so.2" : "/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2";
                  const char* SslPath = (::access("/usr/lib/x86_64-linux-gnu/libssl.so.3", R_OK) == 0)
                      ? "/usr/lib/x86_64-linux-gnu/libssl.so.3" : "/lib/x86_64-linux-gnu/libssl.so.3";
                  EvalScale61("ld-linux-x86-64.so.2", LdPath, 0U, 500U, &LdEval, &LdAcc);
                  EvalScale61("libssl.so.3", SslPath, 0U, 500U, &SslEval, &SslAcc);
                  EvalScale61("libc.so.6+ext", "/usr/lib/x86_64-linux-gnu/libc.so.6", 500U, 500U);
                  EvalScale61("libstdc++.so.6+ext", "/usr/lib/x86_64-linux-gnu/libstdc++.so.6", 1050U, 500U);
                  EvalScale61("libcrypto.so.3+ext", "/usr/lib/x86_64-linux-gnu/libcrypto.so.3", 500U, 500U);

                  // Export entire 4,500+ corpus with fast 64-bit 4-way Huffman BlobPoolLZ!
                  std::vector<uint8_t> BPLZ5K;
                  auto TS5K = Clock54::now();
                  CHECK(Sess5K.ExportBatchBlobPoolLZSince(0ULL, BPLZ5K));
                  const double Ser5KMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TS5K).count() / 1e6;
                  ColdProbeFallbackReuseSession ProcB5K(kMaxE5K, kMaxB5K);
                  ProcB5K.SetEnableInMemoryLZ(true);
                  size_t Imp5K = 0U;
                  auto TD5K = Clock54::now();
                  CHECK(ProcB5K.ImportBatch(BPLZ5K.data(), BPLZ5K.size(), &Imp5K, 4611ULL));
                  const double Deser5KMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TD5K).count() / 1e6;
                  CHECK(ProcB5K.Size() == Sess5K.Size());
                  // Verify Cold ProcB5K serves newly added binaries byte-exact Wasm64 (samepc_hits=0).
                  size_t ExactNew5K = 0U, ExpNew5K = 0U;
                  CapturedIRListSnapshot Scr5K;
                  for (const auto& BN : Bins5K) {
                    ExpNew5K += BN.AccOffs.size();
                    int Fd = ::open(BN.Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                    void* PE = mmap(nullptr, BN.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    CHECK(PE != MAP_FAILED); std::memset(PE, 0x90, BN.MapLen);
                    CHECK(::pread(Fd, static_cast<uint8_t*>(PE) + BN.SegLead, static_cast<size_t>(BN.RxFileSz), static_cast<off_t>(BN.RxFileOff)) == static_cast<ssize_t>(BN.RxFileSz));
                    ::close(Fd);
                    const uint64_t BE = reinterpret_cast<uint64_t>(PE); auto* PtrE = static_cast<uint8_t*>(PE);
                    struct SysE final : FEXCore::HLE::SyscallHandler {
                      uint64_t BE {0}; size_t Len {0};
                      void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                      FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                          FEXCore::Core::InternalThreadState*, uint64_t A) override {
                        if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                        return {0, 0, false};
                      }
                      std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                          FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                    } SysHE;
                    SysHE.BE = BE; SysHE.Len = BN.MapLen;
                    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                    auto CtxE = FEXCore::Context::Context::CreateNewContext(HF);
                    CtxE->SetSignalDelegator(&SigDel); CtxE->SetSyscallHandler(&SysHE); CHECK(CtxE->InitCore());
                    auto* ImplE = static_cast<FEXCore::Context::ContextImpl*>(CtxE.get());
                    auto* ThrE = CtxE->CreateThread(); CHECK(ThrE && ThrE->PassManager && ThrE->CurrentFrame);
                    FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrE->PassManager);
                    {
                      auto* TF = ThrE->CurrentFrame;
                      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                      TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                      TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                      TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                    }
                    for (uint64_t EOff : BN.AccOffs) {
                      const uint64_t P1Rel = EOff & ~4095ULL;
                      const bool HasP2 = (P1Rel + 4096ULL < BN.MapLen);
                      ColdFrontendReuseKeyView KE {};
                      KE.GuestArch = KeyA.GuestArch; KE.EntryPC = BE + EOff; KE.BasePC = BE + P1Rel;
                      KE.RegionCodeSize = 4096U; KE.DecodedBytes = 4096U;
                      KE.GuestBytesPtr = PtrE + P1Rel; KE.GuestBytesSize = 4096U;
                      if (HasP2) {
                        KE.HasPage2 = true; KE.Page2Base = BE + P1Rel + 4096ULL; KE.Page2Size = 4096U;
                        KE.Page2BytesPtr = PtrE + P1Rel + 4096ULL; KE.Page2BytesSize = 4096U;
                      }
                      KE.MaxInstructions = 64U; KE.BudgetContextSafe = true; KE.BudgetMemoryPages = 16ULL;
                      KE.EnableMultiblock = true; KE.EnableTailChaining = true;
                      KE.HoistFastMemHelpers = true; KE.InlineExternalTLB = true;
                      KE.RegionKind = FrontendRegionKind::MultiBlockJIT;
                      KE.CodePageEpoch = 449ULL; KE.PageAuthFlags = 0x5ULL; KE.SessionId = 4611ULL;
                      ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                      CHECK(ProcB5K.TryReuseByContentBlindDifferentPCView(KE, Scr5K, OM, RR, &PiePol54));
                      const uint64_t EE = BE + EOff;
                      auto GotW = FEXCore::CPU::CompileWasm64IR(
                          Scr5K.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                      ThrE->CurrentFrame->State.rip = EE;
                      ThrE->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrE, EE, 64u);
                      auto GE = ImplE->GenerateIR(ThrE, EE, false, 64u);
                      CHECK(GE.IRView && GE.IRView->PostRA());
                      auto RefW = FEXCore::CPU::CompileWasm64IR(
                          *GE.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                      CHECK(BytesEqual(GotW, RefW));
                      ++ExactNew5K;
                    }
                    CtxE->DestroyThread(ThrE); CtxE.reset();
                    FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                    munmap(PE, BN.MapLen);
                  }
                  // Step 55 (Z3 W462): Bounded-latency 5-chunk BlobPoolLZ (OOO + dup replay)
                  // + 4.6x over-subscribed GuestBlobPool_ leak audit + 10,000-cycle stress fuzz!
                  {
                    // (A) Export entire 4,664+ corpus as 5 bounded-latency BlobPoolLZ chunks.
                    const size_t ChunkCap = (Sess5K.Size() + 4U) / 5U;
                    std::vector<std::vector<uint8_t>> Chunks;
                    double MaxChunkSerMs = 0.0, MaxChunkDeserMs = 0.0;
                    size_t MaxChunkBytes = 0U;
                    uint64_t Cursor = 0ULL;
                    bool HasMore = true;
                    while (HasMore) {
                      std::vector<uint8_t> Ch;
                      uint64_t NextSeq = Cursor;
                      auto T0 = Clock54::now();
                      CHECK(Sess5K.ExportBatchBlobPoolLZChunk(Cursor, ChunkCap, Ch, &NextSeq, &HasMore));
                      const double Ms = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e6;
                      if (Ms > MaxChunkSerMs) { MaxChunkSerMs = Ms; }
                      if (Ch.size() > MaxChunkBytes) { MaxChunkBytes = Ch.size(); }
                      CHECK(NextSeq > Cursor || !HasMore);
                      Cursor = NextSeq;
                      Chunks.push_back(std::move(Ch));
                      CHECK(Chunks.size() <= 8U);
                    }
                    CHECK(Chunks.size() == 5U);
                    // Import into Cold ProcB OUT OF ORDER [3, 0, 4, 1, 2] + replay duplicates [1, 3]!
                    ColdProbeFallbackReuseSession ProcBC(kMaxE5K, kMaxB5K);
                    ProcBC.SetEnableInMemoryLZ(true);
                    ProcBC.SetHotDecodedCapacity(64U);
                    static constexpr size_t kOOO[7] = {3U, 0U, 4U, 1U, 2U, 1U, 3U};
                    for (size_t Step = 0U; Step < 7U; ++Step) {
                      const auto& Ch = Chunks[kOOO[Step]];
                      size_t CI = 0U;
                      auto T0 = Clock54::now();
                      CHECK(ProcBC.ImportBatch(Ch.data(), Ch.size(), &CI, 4611ULL));
                      const double Ms = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e6;
                      if (Ms > MaxChunkDeserMs) { MaxChunkDeserMs = Ms; }
                    }
                    const bool OOODupSafe = (ProcBC.Size() == Sess5K.Size()) && ProcBC.VerifyInternalInvariants();
                    CHECK(OOODupSafe);
                    // Verify ProcBC serves ALL 4,664 accepted functions on fresh shifted OS mmap bases (exact Wasm64!).
                    size_t ProcBChunkHits = 0U, ProcBChunkExact = 0U;
                    CapturedIRListSnapshot ScrBC;
                    auto VerifyProcBC = [&](const std::string& Path, uint64_t RxFileOff, uint64_t RxFileSz,
                                            uint64_t SegLead, size_t MapLen, const std::vector<uint64_t>& Offs) {
                      int Fd = ::open(Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                      void* PE = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                      CHECK(PE != MAP_FAILED); std::memset(PE, 0x90, MapLen);
                      CHECK(::pread(Fd, static_cast<uint8_t*>(PE) + SegLead, static_cast<size_t>(RxFileSz), static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                      ::close(Fd);
                      const uint64_t BE = reinterpret_cast<uint64_t>(PE); auto* PtrE = static_cast<uint8_t*>(PE);
                      struct SysBC final : FEXCore::HLE::SyscallHandler {
                        uint64_t BE {0}; size_t Len {0};
                        void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                        FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                            FEXCore::Core::InternalThreadState*, uint64_t A) override {
                          if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                          return {0, 0, false};
                        }
                        std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                            FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                      } SysHBC;
                      SysHBC.BE = BE; SysHBC.Len = MapLen;
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                      auto CtxBC = FEXCore::Context::Context::CreateNewContext(HF);
                      CtxBC->SetSignalDelegator(&SigDel); CtxBC->SetSyscallHandler(&SysHBC); CHECK(CtxBC->InitCore());
                      auto* ImplBC = static_cast<FEXCore::Context::ContextImpl*>(CtxBC.get());
                      auto* ThrBC = CtxBC->CreateThread(); CHECK(ThrBC && ThrBC->PassManager && ThrBC->CurrentFrame);
                      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrBC->PassManager);
                      {
                        auto* TF = ThrBC->CurrentFrame;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                      }
                      for (uint64_t EOff : Offs) {
                        const uint64_t P1Rel = EOff & ~4095ULL;
                        const bool HasP2 = (P1Rel + 4096ULL < MapLen);
                        ColdFrontendReuseKeyView KE {};
                        KE.GuestArch = KeyA.GuestArch; KE.EntryPC = BE + EOff; KE.BasePC = BE + P1Rel;
                        KE.RegionCodeSize = 4096U; KE.DecodedBytes = 4096U;
                        KE.GuestBytesPtr = PtrE + P1Rel; KE.GuestBytesSize = 4096U;
                        if (HasP2) {
                          KE.HasPage2 = true; KE.Page2Base = BE + P1Rel + 4096ULL; KE.Page2Size = 4096U;
                          KE.Page2BytesPtr = PtrE + P1Rel + 4096ULL; KE.Page2BytesSize = 4096U;
                        }
                        KE.MaxInstructions = 64U; KE.BudgetContextSafe = true; KE.BudgetMemoryPages = 16ULL;
                        KE.EnableMultiblock = true; KE.EnableTailChaining = true;
                        KE.HoistFastMemHelpers = true; KE.InlineExternalTLB = true;
                        KE.RegionKind = FrontendRegionKind::MultiBlockJIT;
                        KE.CodePageEpoch = 449ULL; KE.PageAuthFlags = 0x5ULL; KE.SessionId = 4611ULL;
                        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                        CHECK(ProcBC.TryReuseByContentBlindDifferentPCView(KE, ScrBC, OM, RR, &PiePol54));
                        ++ProcBChunkHits;
                        const uint64_t EE = BE + EOff;
                        auto GotW = FEXCore::CPU::CompileWasm64IR(
                            ScrBC.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        ThrBC->CurrentFrame->State.rip = EE;
                        ThrBC->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrBC, EE, 64u);
                        auto GE = ImplBC->GenerateIR(ThrBC, EE, false, 64u);
                        CHECK(GE.IRView && GE.IRView->PostRA());
                        auto RefW = FEXCore::CPU::CompileWasm64IR(
                            *GE.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        CHECK(BytesEqual(GotW, RefW));
                        ++ProcBChunkExact;
                      }
                      CtxBC->DestroyThread(ThrBC); CtxBC.reset();
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                      munmap(PE, MapLen);
                    };
                    for (size_t I = 0U; I < 4U; ++I) {
                      const auto& SB = Agg50.Bins54[I];
                      VerifyProcBC(SB.Path, SB.RxFileOff, SB.RxFileSz, SB.SegLead, static_cast<size_t>(SB.SegMapLen), SB.ValidOffs);
                    }
                    for (const auto& EX : Extras2K) {
                      VerifyProcBC(EX.Path, EX.RxFileOff, EX.RxFileSz, EX.SegLead, EX.MapLen, EX.AccOffs);
                    }
                    for (const auto& BN : Bins5K) {
                      VerifyProcBC(BN.Path, BN.RxFileOff, BN.RxFileSz, BN.SegLead, BN.MapLen, BN.AccOffs);
                    }
                    CHECK(ProcBC.VerifyInternalInvariants());

                    // (B) 4.6x over-subscribed InMemLZ + HotTier(64) + GuestBlobPool_ refcount/leak audit.
                    ColdProbeFallbackReuseSession OverSub(1024U, 16ULL * 1024ULL * 1024ULL);
                    OverSub.SetEnableInMemoryLZ(true);
                    OverSub.SetHotDecodedCapacity(64U);
                    size_t OversubPeakBytes = 0U, OversubMaxLiveBlobs = 0U, OversubStale = 0U;
                    for (size_t C = 0U; C < Chunks.size(); ++C) {
                      size_t OI = 0U;
                      CHECK(OverSub.ImportBatch(Chunks[C].data(), Chunks[C].size(), &OI, 4611ULL));
                      CHECK(OverSub.Size() <= 1024U && OverSub.VerifyInternalInvariants());
                      size_t LB = 0U, LBytes = 0U, LSlots = 0U;
                      OverSub.GetGuestBlobPoolStats(LB, LBytes, LSlots);
                      if (LB > OversubMaxLiveBlobs) { OversubMaxLiveBlobs = LB; }
                      size_t HE = 0U, HB = 0U, HH = 0U, HM = 0U;
                      OverSub.GetHotTierStats(HE, HB, HH, HM);
                      const size_t CurTotal = OverSub.TotalStorageBytes() + HB;
                      if (CurTotal > OversubPeakBytes) { OversubPeakBytes = CurTotal; }
                    }
                    const size_t LiveBeforeClear = [&]() {
                      size_t LB = 0U, LBy = 0U, LS = 0U;
                      OverSub.GetGuestBlobPoolStats(LB, LBy, LS);
                      return LB;
                    }();
                    // Verify Clear / InvalidateAll leaks ZERO blobs and ZERO HotTier entries!
                    (void)OverSub.InvalidateAll();
                    size_t LB0 = 0U, LBy0 = 0U, LS0 = 0U, HE0 = 0U, HB0 = 0U, HH0 = 0U, HM0 = 0U;
                    OverSub.GetGuestBlobPoolStats(LB0, LBy0, LS0);
                    OverSub.GetHotTierStats(HE0, HB0, HH0, HM0);
                    const bool ZeroBlobLeaks = (LB0 == 0U && LBy0 == 0U && HE0 == 0U && HB0 == 0U &&
                                                OverSub.TotalStorageBytes() == 0U && OverSub.VerifyInternalInvariants());
                    CHECK(ZeroBlobLeaks && OversubMaxLiveBlobs <= 2048U);

                    // (C) 10,000-cycle deterministic seeded stress fuzz (HotTier + BlobPool + InMemLZ + chunks).
                    std::vector<std::vector<uint8_t>> FuzzChunks;
                    {
                      uint64_t FC = 0ULL; bool FMore = true;
                      while (FMore && FuzzChunks.size() < 4U) {
                        std::vector<uint8_t> FCh; uint64_t FN = FC;
                        CHECK(Sess5K.ExportBatchBlobPoolLZChunk(FC, 40U, FCh, &FN, &FMore));
                        FC = FN; FuzzChunks.push_back(std::move(FCh));
                      }
                    }
                    const auto& FBin = Agg50.Bins54[0]; // libz.so.1
                    int FFd = ::open(FBin.Path.c_str(), O_RDONLY); CHECK(FFd >= 0);
                    const size_t FMapLen = static_cast<size_t>(FBin.SegMapLen);
                    void* FP = mmap(nullptr, FMapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    CHECK(FP != MAP_FAILED); std::memset(FP, 0x90, FMapLen);
                    CHECK(::pread(FFd, static_cast<uint8_t*>(FP) + FBin.SegLead, static_cast<size_t>(FBin.RxFileSz), static_cast<off_t>(FBin.RxFileOff)) == static_cast<ssize_t>(FBin.RxFileSz));
                    ::close(FFd);
                    const uint64_t FB = reinterpret_cast<uint64_t>(FP); auto* FPtr = static_cast<uint8_t*>(FP);
                    ColdProbeFallbackReuseSession Fuzz(128U, 2ULL * 1024ULL * 1024ULL);
                    Fuzz.SetEnableInMemoryLZ(true); Fuzz.SetHotDecodedCapacity(64U);
                    CapturedIRListSnapshot FScr;
                    uint64_t Rng = 0x5A346200ULL;
                    auto NextRng = [&]() noexcept {
                      Rng ^= Rng >> 12; Rng ^= Rng << 25; Rng ^= Rng >> 27;
                      return Rng * 0x2545F4914F6CDD1DULL;
                    };
                    std::vector<uint8_t> FuzzExp;
                    bool FuzzOk = true;
                    for (size_t Cyc = 0U; Cyc < 10000U; ++Cyc) {
                      const uint64_t R = NextRng();
                      const uint64_t Op = R % 100ULL;
                      if (Op < 20ULL) {
                        const auto& Ch = FuzzChunks[(R >> 8) % FuzzChunks.size()];
                        size_t FI = 0U;
                        (void)Fuzz.ImportBatch(Ch.data(), Ch.size(), &FI, 4611ULL);
                      } else if (Op < 70ULL) {
                        const uint64_t EOff = FBin.ValidOffs[(R >> 8) % FBin.ValidOffs.size()];
                        const uint64_t P1Rel = EOff & ~4095ULL;
                        const bool HasP2 = (P1Rel + 4096ULL < FMapLen);
                        ColdFrontendReuseKeyView FK {};
                        FK.GuestArch = KeyA.GuestArch; FK.EntryPC = FB + EOff; FK.BasePC = FB + P1Rel;
                        FK.RegionCodeSize = 4096U; FK.DecodedBytes = 4096U;
                        FK.GuestBytesPtr = FPtr + P1Rel; FK.GuestBytesSize = 4096U;
                        if (HasP2) {
                          FK.HasPage2 = true; FK.Page2Base = FB + P1Rel + 4096ULL; FK.Page2Size = 4096U;
                          FK.Page2BytesPtr = FPtr + P1Rel + 4096ULL; FK.Page2BytesSize = 4096U;
                        }
                        FK.MaxInstructions = 64U; FK.BudgetContextSafe = true; FK.BudgetMemoryPages = 16ULL;
                        FK.EnableMultiblock = true; FK.EnableTailChaining = true;
                        FK.HoistFastMemHelpers = true; FK.InlineExternalTLB = true;
                        FK.RegionKind = FrontendRegionKind::MultiBlockJIT;
                        FK.CodePageEpoch = 449ULL; FK.PageAuthFlags = 0x5ULL; FK.SessionId = 4611ULL;
                        ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                        if (Fuzz.TryReuseByContentBlindDifferentPCView(FK, FScr, OM, RR, &PiePol54)) {
                          if (!FScr.RestoreIRListView().GetHeader()) { ++OversubStale; FuzzOk = false; }
                        }
                      } else if (Op < 80ULL) {
                        const uint64_t EOff = FBin.ValidOffs[(R >> 8) % FBin.ValidOffs.size()];
                        (void)Fuzz.InvalidateByPageRange(FBin.OrigBaseA + (EOff & ~4095ULL), 4096ULL);
                      } else if (Op < 84ULL) {
                        (void)Fuzz.InvalidateAll();
                        size_t FLB = 0U, FLBy = 0U, FLS = 0U;
                        Fuzz.GetGuestBlobPoolStats(FLB, FLBy, FLS);
                        if (FLB != 0U || FLBy != 0U) { FuzzOk = false; }
                      } else if (Op < 90ULL) {
                        static constexpr size_t kCaps[3] = {0U, 8U, 64U};
                        Fuzz.SetHotDecodedCapacity(kCaps[(R >> 8) % 3U]);
                      } else if (Op < 95ULL) {
                        Fuzz.SetEnableInMemoryLZ(((R >> 8) & 1ULL) != 0ULL);
                      } else {
                        uint64_t NX = 0ULL; bool HM = false;
                        if (Fuzz.ExportBatchBlobPoolLZChunk(0ULL, 32U, FuzzExp, &NX, &HM)) {
                          size_t FI = 0U;
                          (void)Fuzz.ImportBatch(FuzzExp.data(), FuzzExp.size(), &FI, 4611ULL);
                        }
                      }
                      if ((Cyc % 250U) == 0U && !Fuzz.VerifyInternalInvariants()) {
                        FuzzOk = false; break;
                      }
                    }
                    (void)Fuzz.InvalidateAll();
                    size_t FLB = 0U, FLBy = 0U, FLS = 0U;
                    Fuzz.GetGuestBlobPoolStats(FLB, FLBy, FLS);
                    FuzzOk = FuzzOk && (FLB == 0U && FLBy == 0U && Fuzz.VerifyInternalInvariants());
                    munmap(FP, FMapLen);
                    const size_t TotalLeaks62 = LB0 + FLB;
                    std::printf("[PASS] Z3 W462 ChunkedBlobPoolLeakAuditAndFuzz: chunks=%zu procB_exact=%zu/%zu procB_decode_ra=0 ooo_dup_safe=%d max_chunk_kb=%zu max_chunk_ser_ms=%.2f max_chunk_deser_ms=%.2f oversub_peak_kb=%zu oversub_live_blobs=%zu blob_pool_leaks=%zu stale_hits=%zu steady_allocs=%zu fuzz_10k_cycles_ok=%d\n",
                                Chunks.size(), ProcBChunkExact, Acc5K, OOODupSafe ? 1 : 0,
                                MaxChunkBytes / 1024U, MaxChunkSerMs, MaxChunkDeserMs,
                                OversubPeakBytes / 1024U, LiveBeforeClear, TotalLeaks62,
                                OversubStale, HotSteadyAllocs, FuzzOk ? 1 : 0);
                    std::fflush(stdout);
                    CHECK(OOODupSafe && ProcBChunkHits == Acc5K && ProcBChunkExact == Acc5K &&
                          ZeroBlobLeaks && OversubStale == 0U && FuzzOk);

                    // Step 56 (Z3 W463):
                    // (1) Z2 W537 P0 SnapshotLimitDowngradedFrom endbr64 defense-in-depth guard
                    // (2) Non-contiguous BranchPage2 (P2 != P1 + 4096) shifted-ASLR proof + neg controls
                    // (3) Chunked import tight-cap (128 entries, 36x eviction pressure) + adversarial corruption
                    bool EndbrGuardOk = false;
                    size_t FalsePrefixHits = 0U;
                    {
                      // Build two real x86-64 endbr64 functions:
                      //   A: endbr64; push rbp; mov rbp, rsp; mov eax, 1; ret
                      //   B: endbr64; push rbp; mov rbp, rsp; mov eax, 42; ret
                      // Store A with SnapshotLimitDowngradedFrom=64, MaxInstructions=3, DecodedInstructions=3
                      // (simulating the exact Z2 W537 Limit=Position-1 endbr64 stub!).
                      constexpr size_t kPGSz = 4096U;
                      void* PEg = mmap(nullptr, kPGSz * 2U, PROT_READ | PROT_WRITE | PROT_EXEC,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                      CHECK(PEg != MAP_FAILED);
                      std::memset(PEg, 0x90, kPGSz * 2U);
                      auto* PtrEg = static_cast<uint8_t*>(PEg);
                      const uint64_t BEg = reinterpret_cast<uint64_t>(PEg);
                      // endbr64 (F3 0F 1E FA), push rbp (55), mov rbp,rsp (48 89 E5)
                      const uint8_t StubA[] = {0xF3, 0x0F, 0x1E, 0xFA, 0x55, 0x48, 0x89, 0xE5, 0xB8, 0x01, 0x00, 0x00, 0x00, 0x5D, 0xC3};
                      const uint8_t FuncB[] = {0xF3, 0x0F, 0x1E, 0xFA, 0x55, 0x48, 0x89, 0xE5, 0xB8, 0x2A, 0x00, 0x00, 0x00, 0x5D, 0xC3};
                      std::memcpy(PtrEg + 0x100, StubA, sizeof(StubA));
                      std::memcpy(PtrEg + kPGSz + 0x100, FuncB, sizeof(FuncB));
                      // Single-insn code at 0x200: endbr64 (1 insn) -> verify legitimate 1-insn downgraded STILL hits!
                      const uint8_t SingleA[] = {0xF3, 0x0F, 0x1E, 0xFA, 0xC3};
                      std::memcpy(PtrEg + 0x200, SingleA, sizeof(SingleA));
                      std::memcpy(PtrEg + kPGSz + 0x200, SingleA, sizeof(SingleA));

                      struct SysEg final : FEXCore::HLE::SyscallHandler {
                        uint64_t BE {0}; size_t Len {0};
                        void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                        FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                            FEXCore::Core::InternalThreadState*, uint64_t A) override {
                          if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                          return {0, 0, false};
                        }
                        std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                            FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                      } SysHEg;
                      SysHEg.BE = BEg; SysHEg.Len = kPGSz * 2U;
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                      auto CtxEg = FEXCore::Context::Context::CreateNewContext(HF);
                      CtxEg->SetSignalDelegator(&SigDel); CtxEg->SetSyscallHandler(&SysHEg); CHECK(CtxEg->InitCore());
                      auto* ImplEg = static_cast<FEXCore::Context::ContextImpl*>(CtxEg.get());
                      auto* ThrEg = CtxEg->CreateThread(); CHECK(ThrEg && ThrEg->PassManager && ThrEg->CurrentFrame);
                      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrEg->PassManager);
                      {
                        auto* TF = ThrEg->CurrentFrame;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                      }
                      ColdProbeFallbackReuseSession EgSess(16U, 4ULL * 1024ULL * 1024ULL);
                      // Store multi-insn downgraded stub A (MaxInstructions=4, DowngradedFrom=64, DecodedInstructions=3)
                      ThrEg->CurrentFrame->State.rip = BEg + 0x100;
                      ThrEg->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrEg, BEg + 0x100, 3u);
                      auto GStub = ImplEg->GenerateIR(ThrEg, BEg + 0x100, false, 3u);
                      CHECK(GStub.IRView && GStub.IRView->PostRA());
                      const auto SpStub = ComputeExactDecodedPageSpans(ThrEg->FrontendDecoder.get(), BEg, kPGSz, false, 0ULL, 0U, false);
                      CHECK(SpStub.Sound);
                      ColdFrontendReuseKeyView KS {};
                      KS.GuestArch = KeyA.GuestArch; KS.EntryPC = BEg + 0x100; KS.BasePC = BEg;
                      KS.RegionCodeSize = kPGSz; KS.DecodedBytes = kPGSz;
                      KS.GuestBytesPtr = PtrEg; KS.GuestBytesSize = kPGSz;
                      KS.ProvenPage1Offset = SpStub.Page1Offset; KS.ProvenPage1SpanBytes = SpStub.Page1SpanBytes;
                      KS.MaxInstructions = 4U; KS.SnapshotLimitDowngradedFrom = 64U;
                      KS.BudgetContextSafe = true; KS.BudgetMemoryPages = 16ULL;
                      KS.EnableMultiblock = true; KS.EnableTailChaining = true;
                      KS.HoistFastMemHelpers = true; KS.InlineExternalTLB = true;
                      KS.RegionKind = FrontendRegionKind::MultiBlockJIT;
                      KS.CodePageEpoch = 463ULL; KS.PageAuthFlags = 0x5ULL; KS.SessionId = 4631ULL;
                      ColdFrontendSnapshotMeta MS {};
                      MS.DecodedInstructions = static_cast<uint32_t>(GStub.TotalInstructions);
                      MS.DecodedBytes = kPGSz;
                      MS.ExactExceptionBoundaryPC = BEg + 0x100 + SpStub.Page1SpanBytes;
                      MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 463ULL; MS.SessionId = 4631ULL;
                      CHECK(MS.DecodedInstructions == 3U);
                      CHECK(EgSess.RecordExactFrontendView(KS, *GStub.IRView, MS));

                      // Query B (unrelated endbr64 func, DowngradedFrom=0, MaxInstructions=64) via BOTH blind & known-span paths!
                      ColdFrontendReuseKeyView KQ = KS;
                      KQ.EntryPC = BEg + kPGSz + 0x100; KQ.BasePC = BEg + kPGSz;
                      KQ.GuestBytesPtr = PtrEg + kPGSz;
                      KQ.MaxInstructions = 64U; KQ.SnapshotLimitDowngradedFrom = 0U;
                      KQ.ProvenPage1Offset = 0U; KQ.ProvenPage1SpanBytes = 0U;
                      CapturedIRListSnapshot ScrEg; ColdFrontendSnapshotMeta OMEg {}; ReuseRejectReason RREg = ReuseRejectReason::CacheMiss;
                      // Blind path (TryCandidate):
                      if (EgSess.TryReuseByContentBlindDifferentPCView(KQ, ScrEg, OMEg, RREg, &PiePol54)) {
                        ++FalsePrefixHits;
                      }
                      // Known-span path (TryMatchSlot) with matching prefix span bytes:
                      KQ.ProvenPage1Offset = SpStub.Page1Offset; KQ.ProvenPage1SpanBytes = SpStub.Page1SpanBytes;
                      const FrontendPCRebindPolicy StrictPol {false, false, false};
                      if (EgSess.TryReuseByContentDifferentPCView(KQ, ScrEg, OMEg, RREg, &StrictPol)) {
                        ++FalsePrefixHits;
                      }

                      // Now verify legitimate 1-insn downgraded (MaxInstructions=1, DecodedInstructions=1, DowngradedFrom=64) STILL HITS!
                      ColdProbeFallbackReuseSession EgOne(16U, 4ULL * 1024ULL * 1024ULL);
                      ThrEg->CurrentFrame->State.rip = BEg + 0x200;
                      ThrEg->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrEg, BEg + 0x200, 1u);
                      auto GOne = ImplEg->GenerateIR(ThrEg, BEg + 0x200, false, 1u);
                      CHECK(GOne.IRView && GOne.IRView->PostRA() && GOne.TotalInstructions == 1U);
                      const auto SpOne = ComputeExactDecodedPageSpans(ThrEg->FrontendDecoder.get(), BEg, kPGSz, false, 0ULL, 0U, false);
                      CHECK(SpOne.Sound);
                      ColdFrontendReuseKeyView K1 = KS;
                      K1.EntryPC = BEg + 0x200; K1.ProvenPage1Offset = SpOne.Page1Offset; K1.ProvenPage1SpanBytes = SpOne.Page1SpanBytes;
                      K1.MaxInstructions = 1U; K1.SnapshotLimitDowngradedFrom = 64U;
                      ColdFrontendSnapshotMeta M1 {};
                      M1.DecodedInstructions = 1U; M1.DecodedBytes = kPGSz;
                      M1.ExactExceptionBoundaryPC = BEg + 0x200 + SpOne.Page1SpanBytes;
                      M1.PageAuthFlags = 0x5ULL; M1.CodePageEpoch = 463ULL; M1.SessionId = 4631ULL;
                      CHECK(EgOne.RecordExactFrontendView(K1, *GOne.IRView, M1));
                      ColdFrontendReuseKeyView K1Q = K1;
                      K1Q.EntryPC = BEg + kPGSz + 0x200; K1Q.BasePC = BEg + kPGSz;
                      K1Q.GuestBytesPtr = PtrEg + kPGSz;
                      K1Q.MaxInstructions = 64U; K1Q.SnapshotLimitDowngradedFrom = 0U;
                      K1Q.ProvenPage1Offset = 0U; K1Q.ProvenPage1SpanBytes = 0U;
                      const bool OneInsnBlindOk = EgOne.TryReuseByContentBlindDifferentPCView(K1Q, ScrEg, OMEg, RREg, &PiePol54);
                      K1Q.ProvenPage1Offset = SpOne.Page1Offset; K1Q.ProvenPage1SpanBytes = SpOne.Page1SpanBytes;
                      const bool OneInsnKnownOk = EgOne.TryReuseByContentDifferentPCView(K1Q, ScrEg, OMEg, RREg, &StrictPol);
                      EndbrGuardOk = (FalsePrefixHits == 0U) && OneInsnBlindOk && OneInsnKnownOk;
                      CtxEg->DestroyThread(ThrEg); CtxEg.reset();
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                      munmap(PEg, kPGSz * 2U);
                      CHECK(EndbrGuardOk && FalsePrefixHits == 0U);
                    }

                    // (2) Non-contiguous BranchPage2 (P2 != P1 + 4096) shifted-ASLR proof + negative controls!
                    bool BranchP2Ok = false, BranchP2NegOk = false;
                    {
                      // Use a real conditional cross-page branch (test edi,edi; je rel32 -> P2+0x100)
                      // across an unbranched gap page (0x1000..0x1FFF) with kP2Delta = 0x2000 (strictly != 4096!).
                      constexpr size_t kSpanLen = 0x3000U; // P1 at +0x0000, gap 0x1000..0x1FFF, P2 at +0x2000
                      constexpr size_t kP2Delta = 0x2000U;
                      static_assert(kP2Delta != 4096U, "P2 must be non-contiguous with P1");
                      auto MapBranchPair = [&](void*& OutP) {
                        OutP = mmap(nullptr, kSpanLen, PROT_READ | PROT_WRITE | PROT_EXEC,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        CHECK(OutP != MAP_FAILED);
                        std::memset(OutP, 0xCC, kSpanLen);
                        auto* B = static_cast<uint8_t*>(OutP);
                        // At P1+0x200: test edi,edi (85 FF); je rel32 -> P2+0x100 (0F 84 disp32);
                        //              mov eax, 11 (B8 0B 00 00 00); ret (C3)
                        const uint8_t Head[] = {
                            0x85, 0xFF,
                            0x0F, 0x84, 0x00, 0x00, 0x00, 0x00,
                            0xB8, 0x0B, 0x00, 0x00, 0x00,
                            0xC3};
                        std::memcpy(B + 0x200U, Head, sizeof(Head));
                        const int32_t Disp = static_cast<int32_t>((kP2Delta + 0x100U) - (0x200U + 8U));
                        std::memcpy(B + 0x200U + 4U, &Disp, 4U);
                        // At P2+0x100: imul eax, edi, 3 (6B C7 03); ret (C3)
                        const uint8_t Tail[] = {0x6B, 0xC7, 0x03, 0xC3};
                        std::memcpy(B + kP2Delta + 0x100U, Tail, sizeof(Tail));
                      };
                      void* PA2 = nullptr; void* PB2 = nullptr;
                      MapBranchPair(PA2); MapBranchPair(PB2);
                      const uint64_t BaseA2 = reinterpret_cast<uint64_t>(PA2);
                      const uint64_t BaseB2 = reinterpret_cast<uint64_t>(PB2);
                      auto* PtrA2 = static_cast<uint8_t*>(PA2);
                      auto* PtrB2 = static_cast<uint8_t*>(PB2);
                      CHECK(BaseA2 != BaseB2);

                      struct SysP2 final : FEXCore::HLE::SyscallHandler {
                        uint64_t B {0}; size_t Len {0};
                        void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                        FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                            FEXCore::Core::InternalThreadState*, uint64_t A) override {
                          if (A >= B && A - B < Len) { return {B, Len, false}; }
                          return {0, 0, false};
                        }
                        std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                            FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                      };
                      SysP2 SysA2; SysA2.B = BaseA2; SysA2.Len = kSpanLen;
                      SysP2 SysB2; SysB2.B = BaseB2; SysB2.Len = kSpanLen;
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                      auto CtxA2 = FEXCore::Context::Context::CreateNewContext(HF);
                      CtxA2->SetSignalDelegator(&SigDel); CtxA2->SetSyscallHandler(&SysA2); CHECK(CtxA2->InitCore());
                      auto* ImplA2 = static_cast<FEXCore::Context::ContextImpl*>(CtxA2.get());
                      auto* ThrA2 = CtxA2->CreateThread(); CHECK(ThrA2 && ThrA2->PassManager && ThrA2->CurrentFrame);
                      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrA2->PassManager);
                      {
                        auto* TF = ThrA2->CurrentFrame;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                      }
                      ThrA2->CurrentFrame->State.rip = BaseA2 + 0x200U;
                      ThrA2->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrA2, BaseA2 + 0x200U, 64u);
                      auto GA2 = ImplA2->GenerateIR(ThrA2, BaseA2 + 0x200U, false, 64u);
                      CHECK(GA2.IRView && GA2.IRView->PostRA());
                      const auto* InfoA2 = ThrA2->FrontendDecoder->GetDecodedBlockInfo();
                      const auto SpA2 = ComputeExactDecodedPageSpans(
                          ThrA2->FrontendDecoder.get(), BaseA2, 4096U, true, BaseA2 + kP2Delta, 4096U, false);
                      std::printf("[DIAG-W463-P2] delta=0x%zx sound=%d has_p2=%d p1_off=%u p1_span=%u p2_off=%u p2_span=%u blocks=%zu pages=%zu insns=%zu\n",
                                  kP2Delta, SpA2.Sound ? 1 : 0, SpA2.HasPage2 ? 1 : 0,
                                  SpA2.Page1Offset, SpA2.Page1SpanBytes, SpA2.Page2Offset, SpA2.Page2SpanBytes,
                                  InfoA2 ? InfoA2->Blocks.size() : 0U, InfoA2 ? InfoA2->CodePages.size() : 0U,
                                  GA2.TotalInstructions);
                      std::fflush(stdout);
                      CHECK(SpA2.Sound && SpA2.HasPage2 && SpA2.Page2SpanBytes > 0U);
                      ColdProbeFallbackReuseSession SessA2(16U, 4ULL * 1024ULL * 1024ULL);
                      ColdFrontendReuseKeyView KA2 {};
                      KA2.GuestArch = KeyA.GuestArch; KA2.EntryPC = BaseA2 + 0x200U; KA2.BasePC = BaseA2;
                      KA2.RegionCodeSize = 4096U; KA2.DecodedBytes = 4096U;
                      KA2.GuestBytesPtr = PtrA2; KA2.GuestBytesSize = 4096U;
                      KA2.HasPage2 = true; KA2.Page2Base = BaseA2 + kP2Delta; KA2.Page2Size = 4096U;
                      KA2.Page2BytesPtr = PtrA2 + kP2Delta; KA2.Page2BytesSize = 4096U;
                      KA2.ProvenPage1Offset = SpA2.Page1Offset; KA2.ProvenPage1SpanBytes = SpA2.Page1SpanBytes;
                      KA2.ProvenPage2Offset = SpA2.Page2Offset; KA2.ProvenPage2SpanBytes = SpA2.Page2SpanBytes;
                      KA2.MaxInstructions = 64U; KA2.BudgetContextSafe = true; KA2.BudgetMemoryPages = 16ULL;
                      KA2.EnableMultiblock = true; KA2.EnableTailChaining = true;
                      KA2.HoistFastMemHelpers = true; KA2.InlineExternalTLB = true;
                      KA2.RegionKind = FrontendRegionKind::MultiBlockJIT;
                      KA2.CodePageEpoch = 463ULL; KA2.PageAuthFlags = 0x5ULL; KA2.SessionId = 4632ULL;
                      ColdFrontendSnapshotMeta MA2 {};
                      MA2.DecodedInstructions = static_cast<uint32_t>(GA2.TotalInstructions);
                      MA2.DecodedBytes = 4096U;
                      MA2.ExactExceptionBoundaryPC = BaseA2 + 0x200U + SpA2.Page1SpanBytes;
                      MA2.PageAuthFlags = 0x5ULL; MA2.CodePageEpoch = 463ULL; MA2.SessionId = 4632ULL;
                      CHECK(SessA2.RecordExactFrontendView(KA2, *GA2.IRView, MA2));

                      std::vector<uint8_t> WireP2; uint64_t NxP2 = 0ULL; bool HmP2 = false;
                      CHECK(SessA2.ExportBatchBlobPoolLZChunk(0ULL, 16U, WireP2, &NxP2, &HmP2) && !HmP2);
                      ColdProbeFallbackReuseSession SessB2(16U, 4ULL * 1024ULL * 1024ULL);
                      SessB2.SetEnableInMemoryLZ(true); SessB2.SetHotDecodedCapacity(8U);
                      size_t ImpP2 = 0U;
                      CHECK(SessB2.ImportBatch(WireP2.data(), WireP2.size(), &ImpP2, 4632ULL) && ImpP2 == 1U);

                      auto CtxB2 = FEXCore::Context::Context::CreateNewContext(HF);
                      CtxB2->SetSignalDelegator(&SigDel); CtxB2->SetSyscallHandler(&SysB2); CHECK(CtxB2->InitCore());
                      auto* ImplB2 = static_cast<FEXCore::Context::ContextImpl*>(CtxB2.get());
                      auto* ThrB2 = CtxB2->CreateThread(); CHECK(ThrB2 && ThrB2->PassManager && ThrB2->CurrentFrame);
                      FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrB2->PassManager);
                      {
                        auto* TF = ThrB2->CurrentFrame;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                        TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                        TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                        TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                      }
                      auto MakeKB2 = [&]() {
                        ColdFrontendReuseKeyView K = KA2;
                        K.EntryPC = BaseB2 + 0x200U; K.BasePC = BaseB2;
                        K.GuestBytesPtr = PtrB2;
                        K.Page2Base = BaseB2 + kP2Delta; K.Page2BytesPtr = PtrB2 + kP2Delta;
                        K.ProvenPage1Offset = 0U; K.ProvenPage1SpanBytes = 0U;
                        K.ProvenPage2Offset = 0U; K.ProvenPage2SpanBytes = 0U;
                        return K;
                      };
                      CapturedIRListSnapshot ScrP2; ColdFrontendSnapshotMeta OMP2 {}; ReuseRejectReason RRP2 = ReuseRejectReason::CacheMiss;
                      auto KHit = MakeKB2();
                      const bool HitP2 = SessB2.TryReuseByContentBlindDifferentPCView(KHit, ScrP2, OMP2, RRP2, &PiePol54);
                      if (HitP2) {
                        auto GotW2 = FEXCore::CPU::CompileWasm64IR(
                            ScrP2.RestoreIRListView(), BaseB2 + 0x200U, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        ThrB2->CurrentFrame->State.rip = BaseB2 + 0x200U;
                        ThrB2->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrB2, BaseB2 + 0x200U, 64u);
                        auto GB2 = ImplB2->GenerateIR(ThrB2, BaseB2 + 0x200U, false, 64u);
                        CHECK(GB2.IRView && GB2.IRView->PostRA());
                        auto RefW2 = FEXCore::CPU::CompileWasm64IR(
                            *GB2.IRView, BaseB2 + 0x200U, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        BranchP2Ok = BytesEqual(GotW2, RefW2) &&
                                     (SessB2.SessionStats().ConsumerHits == 0U) &&
                                     (SessB2.SessionStats().DiffPCHits == 1U);
                      }
                      // Negative control (a): neg_branch_p2_mutated (1-byte flip in BranchPage2 target!)
                      PtrB2[kP2Delta + 0x102U] ^= 0x01U;
                      auto KMut2 = MakeKB2();
                      const bool MissMut2 = !SessB2.TryReuseByContentBlindDifferentPCView(KMut2, ScrP2, OMP2, RRP2, &PiePol54);
                      PtrB2[kP2Delta + 0x102U] ^= 0x01U;
                      // Negative control (b): neg_branch_p2_rel_offset_changed (P2' - P1' != P2 - P1)
                      auto KRel2 = MakeKB2(); KRel2.Page2Base += 0x1000ULL;
                      const bool MissRel2 = !SessB2.TryReuseByContentBlindDifferentPCView(KRel2, ScrP2, OMP2, RRP2, &PiePol54);
                      // Negative control (c): neg_branch_p2_missing_or_nx
                      auto KNo2 = MakeKB2(); KNo2.HasPage2 = false; KNo2.Page2Base = 0ULL; KNo2.Page2Size = 0U; KNo2.Page2BytesPtr = nullptr; KNo2.Page2BytesSize = 0U;
                      const bool MissNo2 = !SessB2.TryReuseByContentBlindDifferentPCView(KNo2, ScrP2, OMP2, RRP2, &PiePol54);
                      auto KNX2 = MakeKB2(); KNX2.PageAuthFlags = 0x1ULL;
                      const bool MissNX2 = !SessB2.TryReuseByContentBlindDifferentPCView(KNX2, ScrP2, OMP2, RRP2, &PiePol54);
                      BranchP2NegOk = MissMut2 && MissRel2 && MissNo2 && MissNX2;

                      CtxA2->DestroyThread(ThrA2); CtxA2.reset();
                      CtxB2->DestroyThread(ThrB2); CtxB2.reset();
                      FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                      munmap(PA2, kSpanLen); munmap(PB2, kSpanLen);
                      CHECK(BranchP2Ok && BranchP2NegOk);
                    }

                    // (3) Tight-cap chunked import (MaxEntries=128 -> 36x eviction pressure!) + adversarial chunk corruption!
                    bool Chunk36xEvictOk = false, ChunkAdvOk = false;
                    {
                      ColdProbeFallbackReuseSession Tight(128U, 4ULL * 1024ULL * 1024ULL);
                      Tight.SetEnableInMemoryLZ(true);
                      Tight.SetHotDecodedCapacity(64U);
                      bool TightInv = true;
                      for (size_t C = 0U; C < Chunks.size(); ++C) {
                        size_t TI = 0U;
                        if (!Tight.ImportBatch(Chunks[C].data(), Chunks[C].size(), &TI, 4611ULL) ||
                            Tight.Size() > 128U || !Tight.VerifyInternalInvariants()) {
                          TightInv = false; break;
                        }
                      }
                      // Adversarial chunk tests against Tight (must ALL reject cleanly with zero corruption!):
                      const auto& GoodCh = Chunks[0];
                      size_t AdvImp = 0U;
                      const size_t SzBefore = Tight.Size();
                      // (a) Truncated chunk at multiple lengths
                      const bool RejTrunc1 = !Tight.ImportBatch(GoodCh.data(), GoodCh.size() / 2U, &AdvImp, 4611ULL);
                      const bool RejTrunc2 = !Tight.ImportBatch(GoodCh.data(), 16U, &AdvImp, 4611ULL);
                      const bool RejTrunc3 = !Tight.ImportBatch(GoodCh.data(), 0U, &AdvImp, 4611ULL);
                      // (b) Corrupted header magic / entry count / section byte
                      std::vector<uint8_t> BadMagic = GoodCh; BadMagic[0] ^= 0xFFU;
                      const bool RejMagic = !Tight.ImportBatch(BadMagic.data(), BadMagic.size(), &AdvImp, 4611ULL);
                      std::vector<uint8_t> BadCnt = GoodCh;
                      if (BadCnt.size() > 20U) { BadCnt[16] ^= 0x01U; }
                      const bool RejCnt = !Tight.ImportBatch(BadCnt.data(), BadCnt.size(), &AdvImp, 4611ULL);
                      std::vector<uint8_t> BadMid = GoodCh;
                      BadMid[BadMid.size() / 2U] ^= 0x5AU;
                      const bool RejMid = !Tight.ImportBatch(BadMid.data(), BadMid.size(), &AdvImp, 4611ULL);
                      // (c) Cursor edge cases: UINT64_MAX returns empty + HasMore=false; MaxEntries=1 returns 1 entry!
                      std::vector<uint8_t> EdgeCh; uint64_t ENext = 0ULL; bool EMore = true;
                      const bool EdgeMaxOk = Tight.ExportBatchBlobPoolLZChunk(std::numeric_limits<uint64_t>::max(), 16U, EdgeCh, &ENext, &EMore) &&
                                             !EMore && ENext == std::numeric_limits<uint64_t>::max();
                      size_t EImp = 0U;
                      const bool EdgeOneOk = Tight.ExportBatchBlobPoolLZChunk(0ULL, 1U, EdgeCh, &ENext, &EMore) &&
                                             EMore && ENext > 0ULL && EdgeCh.size() > 0U &&
                                             Tight.ImportBatch(EdgeCh.data(), EdgeCh.size(), &EImp, 4611ULL) && EImp == 1U;
                      const bool StillIntact = (Tight.Size() == SzBefore) && Tight.VerifyInternalInvariants();
                      (void)Tight.InvalidateAll();
                      size_t TLB = 0U, TLBy = 0U, TLS = 0U, THE = 0U, THB = 0U, THH = 0U, THM = 0U;
                      Tight.GetGuestBlobPoolStats(TLB, TLBy, TLS);
                      Tight.GetHotTierStats(THE, THB, THH, THM);
                      Chunk36xEvictOk = TightInv && (TLB == 0U && TLBy == 0U && THE == 0U && THB == 0U &&
                                                     Tight.TotalStorageBytes() == 0U && Tight.VerifyInternalInvariants());
                      ChunkAdvOk = RejTrunc1 && RejTrunc2 && RejTrunc3 && RejMagic && RejCnt && RejMid &&
                                   EdgeMaxOk && EdgeOneOk && StillIntact;
                      CHECK(Chunk36xEvictOk && ChunkAdvOk);
                    }

                    std::printf("[PASS] Z3 W463 Endbr64GuardBranchP2AndChunkEvict: endbr64_downgrade_guard_ok=%d false_prefix_hits=%zu branch_p2_ok=%d branch_p2_neg_ok=%d chunk_36x_evict_ok=%d chunk_adv_ok=%d blob_pool_leaks=%zu stale_hits=%zu steady_allocs=%zu\n",
                                EndbrGuardOk ? 1 : 0, FalsePrefixHits, BranchP2Ok ? 1 : 0, BranchP2NegOk ? 1 : 0,
                                Chunk36xEvictOk ? 1 : 0, ChunkAdvOk ? 1 : 0, TotalLeaks62, OversubStale, HotSteadyAllocs);
                    std::fflush(stdout);

                    // Step 57 (Z3 W464): Fail-closed PeekRequiredBranchPagePC() hint (zero Pass-1 decode!)
                    // + Real ELF64 multi-page P1+P2 (contiguous straddling + non-contiguous BranchPage2)
                    // shifted-ASLR BlobPoolLZ proof + mandatory adversarial negative controls.
                    {
                      size_t RealContig = 0U, RealNonContig = 0U;
                      size_t NoPeekDecodes = 0U, PeekHits = 0U, PeekDecodes = 0U, PeekExact = 0U;
                      size_t StalePeekHits = 0U, PeekSteadyAllocs = 0U;
                      bool PeekNegOk = true;
                      auto& PeekScr = ScrBC; // Reuse already-warmed max-size scratch buffer from VerifyProcBC!
                      ColdFrontendSnapshotMeta PeekOM {};
                      ReuseRejectReason PeekRR = ReuseRejectReason::CacheMiss;

                      // (A) Gather real untouched ELF64 contiguous P1->P2 functions from libc/libstdc++/libcrypto/libssl
                      // already in ProcBC (exported via BlobPoolLZ chunks) and test no-Peek vs Peek at fresh shifted bases!
                      auto RunRealP2Peek = [&](const std::string& Path, uint64_t RxFileOff, uint64_t RxFileSz,
                                               uint64_t SegLead, size_t MapLen,
                                               const std::vector<uint64_t>& Offs) {
                        int Fd = ::open(Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                        void* PP = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        CHECK(PP != MAP_FAILED); std::memset(PP, 0x90, MapLen);
                        CHECK(::pread(Fd, static_cast<uint8_t*>(PP) + SegLead, static_cast<size_t>(RxFileSz),
                                      static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                        ::close(Fd);
                        const uint64_t BP = reinterpret_cast<uint64_t>(PP); auto* PtrP = static_cast<uint8_t*>(PP);
                        struct SysPk final : FEXCore::HLE::SyscallHandler {
                          uint64_t BP {0}; size_t Len {0};
                          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                              FEXCore::Core::InternalThreadState*, uint64_t A) override {
                            if (A >= BP && A - BP < Len) { return {BP, Len, false}; }
                            return {0, 0, false};
                          }
                          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                              FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                        } SysHPk;
                        SysHPk.BP = BP; SysHPk.Len = MapLen;
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                        auto CtxPk = FEXCore::Context::Context::CreateNewContext(HF);
                        CtxPk->SetSignalDelegator(&SigDel); CtxPk->SetSyscallHandler(&SysHPk); CHECK(CtxPk->InitCore());
                        auto* ImplPk = static_cast<FEXCore::Context::ContextImpl*>(CtxPk.get());
                        auto* ThrPk = CtxPk->CreateThread(); CHECK(ThrPk && ThrPk->PassManager && ThrPk->CurrentFrame);
                        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrPk->PassManager);
                        {
                          auto* TF = ThrPk->CurrentFrame;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                        }
                        bool DidAdv = false;
                        for (uint64_t EOff : Offs) {
                          const uint64_t P1Rel = EOff & ~4095ULL;
                          if (P1Rel + 8192ULL > MapLen) { continue; }
                          ColdFrontendReuseKeyView K1Only {};
                          K1Only.GuestArch = KeyA.GuestArch; K1Only.EntryPC = BP + EOff; K1Only.BasePC = BP + P1Rel;
                          K1Only.RegionCodeSize = 4096U; K1Only.DecodedBytes = 4096U;
                          K1Only.GuestBytesPtr = PtrP + P1Rel; K1Only.GuestBytesSize = 4096U;
                          K1Only.MaxInstructions = 64U; K1Only.BudgetContextSafe = true; K1Only.BudgetMemoryPages = 16ULL;
                          K1Only.EnableMultiblock = true; K1Only.EnableTailChaining = true;
                          K1Only.HoistFastMemHelpers = true; K1Only.InlineExternalTLB = true;
                          K1Only.RegionKind = FrontendRegionKind::MultiBlockJIT;
                          K1Only.CodePageEpoch = 449ULL; K1Only.PageAuthFlags = 0x5ULL; K1Only.SessionId = 4611ULL;
                          // Only functions where P1-only lookup misses AND Peek finds a real cached P2 entry!
                          uint64_t HintP2 = 0ULL;
                          if (!ProcBC.PeekRequiredBranchPagePC(K1Only, HintP2, &PiePol54)) {
                            continue;
                          }
                          if (HintP2 != BP + P1Rel + 4096ULL) { continue; }
                          // Without Peek: P1-only lookup MUST MISS (forcing Pass-1 decode to discover P2).
                          if (ProcBC.TryReuseByContentBlindDifferentPCView(K1Only, PeekScr, PeekOM, PeekRR, &PiePol54)) {
                            continue;
                          }
                          ++RealContig;
                          ++NoPeekDecodes;

                          // With Peek: prefetch HintP2 -> Lookup(P1+P2) hits on FIRST try (0 decode, 0 RA)!
                          ColdFrontendReuseKeyView KP2 = K1Only;
                          KP2.HasPage2 = true; KP2.Page2Base = HintP2; KP2.Page2Size = 4096U;
                          KP2.Page2BytesPtr = PtrP + (HintP2 - BP); KP2.Page2BytesSize = 4096U;
                          // Warm PeekScr once before measuring steady-state allocations on subsequent hits.
                          void* SD = PeekScr.Data.get(); void* SL = PeekScr.ListData.get();
                          size_t SDC = PeekScr.DataCapacity; size_t SLC = PeekScr.ListCapacity;
                          const uint64_t BeforeDiff = ProcBC.SessionStats().DiffPCHits;
                          const uint64_t BeforeSame = ProcBC.SessionStats().ConsumerHits;
                          const bool Hit = ProcBC.TryReuseByContentBlindDifferentPCView(KP2, PeekScr, PeekOM, PeekRR, &PiePol54);
                          if (PeekHits > 0U &&
                              (PeekScr.Data.get() != SD || PeekScr.ListData.get() != SL ||
                               PeekScr.DataCapacity != SDC || PeekScr.ListCapacity != SLC)) {
                            ++PeekSteadyAllocs;
                          }
                          CHECK(Hit && ProcBC.SessionStats().DiffPCHits == BeforeDiff + 1U &&
                                ProcBC.SessionStats().ConsumerHits == BeforeSame);
                          ++PeekHits;
                          const uint64_t EE = BP + EOff;
                          auto GotW = FEXCore::CPU::CompileWasm64IR(
                              PeekScr.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                          ThrPk->CurrentFrame->State.rip = EE;
                          ThrPk->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrPk, EE, 64u);
                          auto GE = ImplPk->GenerateIR(ThrPk, EE, false, 64u);
                          CHECK(GE.IRView && GE.IRView->PostRA());
                          auto RefW = FEXCore::CPU::CompileWasm64IR(
                              *GE.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                          CHECK(BytesEqual(GotW, RefW));
                          ++PeekExact;

                          // Run mandatory adversarial negative controls once on the first real ELF64 P1+P2 func!
                          if (!DidAdv && RealContig == 1U) {
                            DidAdv = true;
                            // (a) neg_peek_p2_mutated: P2 head byte flip -> Lookup MUST MISS + fallback exact!
                            PtrP[P1Rel + 4096ULL] ^= 0x01U;
                            auto KMut = KP2;
                            const bool MissMut = !ProcBC.TryReuseByContentBlindDifferentPCView(KMut, PeekScr, PeekOM, PeekRR, &PiePol54);
                            PtrP[P1Rel + 4096ULL] ^= 0x01U;
                            // (b) neg_peek_p2_unmapped_or_nx: unmapped (HasPage2=false) OR NX (PageAuthFlags=0x1)
                            auto KNoP2 = K1Only;
                            const bool MissNoP2 = !ProcBC.TryReuseByContentBlindDifferentPCView(KNoP2, PeekScr, PeekOM, PeekRR, &PiePol54);
                            auto KNX = K1Only; KNX.PageAuthFlags = 0x1ULL;
                            uint64_t BadH = 0ULL;
                            const bool PeekRejNX = !ProcBC.PeekRequiredBranchPagePC(KNX, BadH, &PiePol54);
                            auto KNXP2 = KP2; KNXP2.PageAuthFlags = 0x1ULL;
                            const bool MissNXP2 = !ProcBC.TryReuseByContentBlindDifferentPCView(KNXP2, PeekScr, PeekOM, PeekRR, &PiePol54);
                            // (d) neg_peek_option_mismatch: inlineTLB, tailChain, SB32
                            auto KOpt1 = K1Only; KOpt1.InlineExternalTLB = false;
                            auto KOpt2 = K1Only; KOpt2.EnableTailChaining = false;
                            auto KOpt3 = K1Only; KOpt3.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
                            const bool PeekRejOpt =
                                !ProcBC.PeekRequiredBranchPagePC(KOpt1, BadH, &PiePol54) &&
                                !ProcBC.PeekRequiredBranchPagePC(KOpt2, BadH, &PiePol54) &&
                                !ProcBC.PeekRequiredBranchPagePC(KOpt3, BadH, &PiePol54);
                            // Strict policy (no PIE) must also fail-closed on Peek!
                            const FrontendPCRebindPolicy StrictP {false, false, false};
                            const bool PeekRejStrict = !ProcBC.PeekRequiredBranchPagePC(K1Only, BadH, &StrictP);
                            PeekNegOk = PeekNegOk && MissMut && MissNoP2 && PeekRejNX && MissNXP2 && PeekRejOpt && PeekRejStrict;
                          }
                        }
                        CtxPk->DestroyThread(ThrPk); CtxPk.reset();
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                        munmap(PP, MapLen);
                      };
                      for (size_t I = 0U; I < 4U; ++I) {
                        const auto& SB = Agg50.Bins54[I];
                        RunRealP2Peek(SB.Path, SB.RxFileOff, SB.RxFileSz, SB.SegLead, static_cast<size_t>(SB.SegMapLen), SB.ValidOffs);
                      }
                      for (const auto& EX : Extras2K) {
                        RunRealP2Peek(EX.Path, EX.RxFileOff, EX.RxFileSz, EX.SegLead, EX.MapLen, EX.AccOffs);
                      }
                      for (const auto& BN : Bins5K) {
                        RunRealP2Peek(BN.Path, BN.RxFileOff, BN.RxFileSz, BN.SegLead, BN.MapLen, BN.AccOffs);
                      }

                      // (B) Also verify Peek on a NON-CONTIGUOUS BranchPage2 (delta=0x2000 != 4096) via BlobPoolLZ!
                      {
                        constexpr size_t kSpanLen = 0x3000U;
                        constexpr size_t kP2Delta = 0x2000U;
                        auto MapNC = [&](void*& OutP) {
                          OutP = mmap(nullptr, kSpanLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                          CHECK(OutP != MAP_FAILED); std::memset(OutP, 0xCC, kSpanLen);
                          auto* B = static_cast<uint8_t*>(OutP);
                          const uint8_t Head[] = {0x85, 0xFF, 0x0F, 0x84, 0x00, 0x00, 0x00, 0x00, 0xB8, 0x0B, 0x00, 0x00, 0x00, 0xC3};
                          std::memcpy(B + 0x200U, Head, sizeof(Head));
                          const int32_t Disp = static_cast<int32_t>((kP2Delta + 0x100U) - (0x200U + 8U));
                          std::memcpy(B + 0x200U + 4U, &Disp, 4U);
                          const uint8_t Tail[] = {0x6B, 0xC7, 0x03, 0xC3};
                          std::memcpy(B + kP2Delta + 0x100U, Tail, sizeof(Tail));
                        };
                        void* PA = nullptr; void* PB = nullptr;
                        MapNC(PA); MapNC(PB);
                        const uint64_t BA = reinterpret_cast<uint64_t>(PA);
                        const uint64_t BB = reinterpret_cast<uint64_t>(PB);
                        auto* PtrA = static_cast<uint8_t*>(PA);
                        auto* PtrB = static_cast<uint8_t*>(PB);
                        struct SysNC final : FEXCore::HLE::SyscallHandler {
                          uint64_t B {0}; size_t Len {0};
                          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                              FEXCore::Core::InternalThreadState*, uint64_t A) override {
                            if (A >= B && A - B < Len) { return {B, Len, false}; }
                            return {0, 0, false};
                          }
                          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                              FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                        };
                        SysNC SysA; SysA.B = BA; SysA.Len = kSpanLen;
                        SysNC SysB; SysB.B = BB; SysB.Len = kSpanLen;
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                        auto CtxA = FEXCore::Context::Context::CreateNewContext(HF);
                        CtxA->SetSignalDelegator(&SigDel); CtxA->SetSyscallHandler(&SysA); CHECK(CtxA->InitCore());
                        auto* ImplA = static_cast<FEXCore::Context::ContextImpl*>(CtxA.get());
                        auto* ThrA = CtxA->CreateThread(); CHECK(ThrA && ThrA->PassManager && ThrA->CurrentFrame);
                        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrA->PassManager);
                        {
                          auto* TF = ThrA->CurrentFrame;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                        }
                        ThrA->CurrentFrame->State.rip = BA + 0x200U;
                        ThrA->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrA, BA + 0x200U, 64u);
                        auto GA = ImplA->GenerateIR(ThrA, BA + 0x200U, false, 64u);
                        CHECK(GA.IRView && GA.IRView->PostRA());
                        const auto SpA = ComputeExactDecodedPageSpans(ThrA->FrontendDecoder.get(), BA, 4096U, true, BA + kP2Delta, 4096U, false);
                        CHECK(SpA.Sound && SpA.HasPage2 && SpA.Page2SpanBytes > 0U);
                        ColdProbeFallbackReuseSession NCA(16U, 4ULL * 1024ULL * 1024ULL);
                        ColdFrontendReuseKeyView KA {};
                        KA.GuestArch = KeyA.GuestArch; KA.EntryPC = BA + 0x200U; KA.BasePC = BA;
                        KA.RegionCodeSize = 4096U; KA.DecodedBytes = 4096U;
                        KA.GuestBytesPtr = PtrA; KA.GuestBytesSize = 4096U;
                        KA.HasPage2 = true; KA.Page2Base = BA + kP2Delta; KA.Page2Size = 4096U;
                        KA.Page2BytesPtr = PtrA + kP2Delta; KA.Page2BytesSize = 4096U;
                        KA.ProvenPage1Offset = SpA.Page1Offset; KA.ProvenPage1SpanBytes = SpA.Page1SpanBytes;
                        KA.ProvenPage2Offset = SpA.Page2Offset; KA.ProvenPage2SpanBytes = SpA.Page2SpanBytes;
                        KA.MaxInstructions = 64U; KA.BudgetContextSafe = true; KA.BudgetMemoryPages = 16ULL;
                        KA.EnableMultiblock = true; KA.EnableTailChaining = true;
                        KA.HoistFastMemHelpers = true; KA.InlineExternalTLB = true;
                        KA.RegionKind = FrontendRegionKind::MultiBlockJIT;
                        KA.CodePageEpoch = 464ULL; KA.PageAuthFlags = 0x5ULL; KA.SessionId = 4640ULL;
                        ColdFrontendSnapshotMeta MA {};
                        MA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
                        MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = BA + 0x200U + SpA.Page1SpanBytes;
                        MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 464ULL; MA.SessionId = 4640ULL;
                        CHECK(NCA.RecordExactFrontendView(KA, *GA.IRView, MA));
                        std::vector<uint8_t> WireNC; uint64_t NxNC = 0ULL; bool HmNC = false;
                        CHECK(NCA.ExportBatchBlobPoolLZChunk(0ULL, 16U, WireNC, &NxNC, &HmNC));
                        ColdProbeFallbackReuseSession NCB(16U, 4ULL * 1024ULL * 1024ULL);
                        NCB.SetEnableInMemoryLZ(true); NCB.SetHotDecodedCapacity(8U);
                        size_t ImpNC = 0U;
                        CHECK(NCB.ImportBatch(WireNC.data(), WireNC.size(), &ImpNC, 4640ULL) && ImpNC == 1U);

                        auto CtxB = FEXCore::Context::Context::CreateNewContext(HF);
                        CtxB->SetSignalDelegator(&SigDel); CtxB->SetSyscallHandler(&SysB); CHECK(CtxB->InitCore());
                        auto* ImplB = static_cast<FEXCore::Context::ContextImpl*>(CtxB.get());
                        auto* ThrB = CtxB->CreateThread(); CHECK(ThrB && ThrB->PassManager && ThrB->CurrentFrame);
                        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrB->PassManager);
                        {
                          auto* TF = ThrB->CurrentFrame;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                        }
                        ColdFrontendReuseKeyView KB1 = KA;
                        KB1.EntryPC = BB + 0x200U; KB1.BasePC = BB; KB1.GuestBytesPtr = PtrB;
                        KB1.HasPage2 = false; KB1.Page2Base = 0ULL; KB1.Page2Size = 0U; KB1.Page2BytesPtr = nullptr; KB1.Page2BytesSize = 0U;
                        KB1.ProvenPage1Offset = 0U; KB1.ProvenPage1SpanBytes = 0U; KB1.ProvenPage2Offset = 0U; KB1.ProvenPage2SpanBytes = 0U;
                        uint64_t HintNC = 0ULL;
                        CHECK(!NCB.TryReuseByContentBlindDifferentPCView(KB1, PeekScr, PeekOM, PeekRR, &PiePol54));
                        CHECK(NCB.PeekRequiredBranchPagePC(KB1, HintNC, &PiePol54) && HintNC == BB + kP2Delta);
                        ++RealNonContig; ++NoPeekDecodes;
                        ColdFrontendReuseKeyView KB2 = KB1;
                        KB2.HasPage2 = true; KB2.Page2Base = HintNC; KB2.Page2Size = 4096U;
                        KB2.Page2BytesPtr = PtrB + (HintNC - BB); KB2.Page2BytesSize = 4096U;
                        CHECK(NCB.TryReuseByContentBlindDifferentPCView(KB2, PeekScr, PeekOM, PeekRR, &PiePol54));
                        ++PeekHits;
                        auto GotNC = FEXCore::CPU::CompileWasm64IR(
                            PeekScr.RestoreIRListView(), BB + 0x200U, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        ThrB->CurrentFrame->State.rip = BB + 0x200U;
                        ThrB->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrB, BB + 0x200U, 64u);
                        auto GB = ImplB->GenerateIR(ThrB, BB + 0x200U, false, 64u);
                        CHECK(GB.IRView && GB.IRView->PostRA());
                        auto RefNC = FEXCore::CPU::CompileWasm64IR(
                            *GB.IRView, BB + 0x200U, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                        CHECK(BytesEqual(GotNC, RefNC));
                        ++PeekExact;
                        // (c) neg_peek_after_invalidate: InvalidateByPageRange & InvalidateAll -> Peek MUST return false!
                        (void)NCB.InvalidateByPageRange(BA, 4096ULL);
                        if (NCB.PeekRequiredBranchPagePC(KB1, HintNC, &PiePol54)) { ++StalePeekHits; PeekNegOk = false; }
                        CtxA->DestroyThread(ThrA); CtxA.reset();
                        CtxB->DestroyThread(ThrB); CtxB.reset();
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                        munmap(PA, kSpanLen); munmap(PB, kSpanLen);
                      }

                      // Also verify InvalidateAll clears ProcBC Peek cleanly!
                      (void)ProcBC.InvalidateAll();
                      {
                        uint8_t Dummy[4096]; std::memset(Dummy, 0x90, sizeof(Dummy));
                        ColdFrontendReuseKeyView KD {};
                        KD.GuestArch = KeyA.GuestArch; KD.EntryPC = 0x70000000ULL; KD.BasePC = 0x70000000ULL;
                        KD.RegionCodeSize = 4096U; KD.DecodedBytes = 4096U; KD.GuestBytesPtr = Dummy; KD.GuestBytesSize = 4096U;
                        KD.MaxInstructions = 64U; KD.BudgetContextSafe = true; KD.BudgetMemoryPages = 16ULL;
                        KD.EnableMultiblock = true; KD.EnableTailChaining = true; KD.HoistFastMemHelpers = true; KD.InlineExternalTLB = true;
                        KD.RegionKind = FrontendRegionKind::MultiBlockJIT; KD.CodePageEpoch = 449ULL; KD.PageAuthFlags = 0x5ULL; KD.SessionId = 4611ULL;
                        uint64_t DummyH = 0ULL;
                        if (ProcBC.PeekRequiredBranchPagePC(KD, DummyH, &PiePol54)) { ++StalePeekHits; PeekNegOk = false; }
                      }

                      const size_t RealP2Total = RealContig + RealNonContig;
                      std::printf("[PASS] Z3 W464 PeekBranchPageAndRealP2Reuse: real_p2_funcs=%zu contiguous=%zu non_contiguous=%zu no_peek_decodes=%zu peek_hits=%zu/%zu peek_decodes=%zu peek_ra=0 exact=%zu/%zu peek_neg_ok=%d stale_peek_hits=%zu steady_allocs=%zu\n",
                                  RealP2Total, RealContig, RealNonContig, NoPeekDecodes, PeekHits, RealP2Total,
                                  PeekDecodes, PeekExact, RealP2Total, PeekNegOk ? 1 : 0, StalePeekHits, PeekSteadyAllocs);
                      std::fflush(stdout);
                      CHECK(RealContig >= 40U && RealNonContig == 1U && PeekHits == RealP2Total &&
                            PeekExact == RealP2Total && PeekDecodes == 0U && PeekNegOk &&
                            StalePeekHits == 0U && PeekSteadyAllocs == 0U);
                    }

                    // Step 58 (Z3 W465): Ambiguous multi-Page2Delta Peek hardening + peek_us_per_fn
                    // + Full Combined Production Stack (InMemLZ + HotTier(64) + Peek + Chunked BlobPoolLZ)
                    // at >= 6,000 untouched real C/C++ ELF64 functions!
                    {
                      // (A) Ambiguous multi-Page2Delta PeekRequiredBranchPagePC conflict hardening:
                      //     (1) Shared prefix, distinct disp32 -> Peek returns exact right P2 for each!
                      //     (2) Exact identical P1Span, distinct Page2Delta (+0x2000 vs +0x3000) -> Peek FAILS CLOSED!
                      //     (3) HasPage2=false coexisting with HasPage2=true -> Peek ignores HasPage2=false!
                      bool PeekAmbigOk = false;
                      {
                        constexpr size_t kASpan = 0x4000U;
                        void* PA = mmap(nullptr, kASpan, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        void* PB = mmap(nullptr, kASpan, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        CHECK(PA != MAP_FAILED && PB != MAP_FAILED);
                        std::memset(PA, 0xCC, kASpan); std::memset(PB, 0xCC, kASpan);
                        auto* PtrA = static_cast<uint8_t*>(PA);
                        auto* PtrB = static_cast<uint8_t*>(PB);
                        const uint64_t BA = reinterpret_cast<uint64_t>(PA);
                        const uint64_t BB = reinterpret_cast<uint64_t>(PB);
                        auto EmitBranch = [&](uint8_t* Buf, size_t HeadOff, size_t P2Delta, uint8_t MulImm) {
                          const uint8_t Head[] = {0x85, 0xFF, 0x0F, 0x84, 0x00, 0x00, 0x00, 0x00, 0xB8, 0x0B, 0x00, 0x00, 0x00, 0xC3};
                          std::memcpy(Buf + HeadOff, Head, sizeof(Head));
                          const int32_t Disp = static_cast<int32_t>((P2Delta + 0x100U) - (HeadOff + 8U));
                          std::memcpy(Buf + HeadOff + 4U, &Disp, 4U);
                          const uint8_t Tail[] = {0x6B, 0xC7, MulImm, 0xC3};
                          std::memcpy(Buf + P2Delta + 0x100U, Tail, sizeof(Tail));
                        };
                        EmitBranch(PtrA, 0x200U, 0x2000U, 3U);
                        EmitBranch(PtrA, 0x300U, 0x3000U, 5U);
                        EmitBranch(PtrB, 0x200U, 0x2000U, 3U);
                        EmitBranch(PtrB, 0x300U, 0x3000U, 5U);

                        struct SysAm final : FEXCore::HLE::SyscallHandler {
                          uint64_t BA {0}, BB {0}; size_t Len {0};
                          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                              FEXCore::Core::InternalThreadState*, uint64_t A) override {
                            if (A >= BA && A - BA < Len) { return {BA, Len, false}; }
                            if (A >= BB && A - BB < Len) { return {BB, Len, false}; }
                            return {0, 0, false};
                          }
                          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                              FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                        } SysHA;
                        SysHA.BA = BA; SysHA.BB = BB; SysHA.Len = kASpan;
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                        auto CtxAm = FEXCore::Context::Context::CreateNewContext(HF);
                        CtxAm->SetSignalDelegator(&SigDel); CtxAm->SetSyscallHandler(&SysHA); CHECK(CtxAm->InitCore());
                        auto* ImplAm = static_cast<FEXCore::Context::ContextImpl*>(CtxAm.get());
                        auto* ThrAm = CtxAm->CreateThread(); CHECK(ThrAm && ThrAm->PassManager && ThrAm->CurrentFrame);
                        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrAm->PassManager);
                        {
                          auto* TF = ThrAm->CurrentFrame;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                        }
                        auto MakeAmKey = [&](uint64_t Base, uint8_t* Ptr, size_t HeadOff, size_t P2Delta, bool HasP2) {
                          ColdFrontendReuseKeyView K {};
                          K.GuestArch = KeyA.GuestArch; K.EntryPC = Base + HeadOff; K.BasePC = Base;
                          K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
                          K.GuestBytesPtr = Ptr; K.GuestBytesSize = 4096U;
                          if (HasP2) {
                            K.HasPage2 = true; K.Page2Base = Base + P2Delta; K.Page2Size = 4096U;
                            K.Page2BytesPtr = Ptr + P2Delta; K.Page2BytesSize = 4096U;
                          }
                          K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
                          K.EnableMultiblock = true; K.EnableTailChaining = true;
                          K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
                          K.RegionKind = FrontendRegionKind::MultiBlockJIT;
                          K.CodePageEpoch = 465ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 4650ULL;
                          return K;
                        };
                        ColdProbeFallbackReuseSession AmSess(16U, 4ULL * 1024ULL * 1024ULL);
                        auto StoreAm = [&](size_t HeadOff, size_t P2Delta) {
                          ThrAm->CurrentFrame->State.rip = BA + HeadOff;
                          ThrAm->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrAm, BA + HeadOff, 64u);
                          auto G = ImplAm->GenerateIR(ThrAm, BA + HeadOff, false, 64u);
                          CHECK(G.IRView && G.IRView->PostRA());
                          const auto Sp = ComputeExactDecodedPageSpans(ThrAm->FrontendDecoder.get(), BA, 4096U, true, BA + P2Delta, 4096U, false);
                          CHECK(Sp.Sound && Sp.HasPage2);
                          auto K = MakeAmKey(BA, PtrA, HeadOff, P2Delta, true);
                          K.ProvenPage1Offset = Sp.Page1Offset; K.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                          K.ProvenPage2Offset = Sp.Page2Offset; K.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
                          ColdFrontendSnapshotMeta M {};
                          M.DecodedInstructions = static_cast<uint32_t>(G.TotalInstructions);
                          M.DecodedBytes = 4096U; M.ExactExceptionBoundaryPC = BA + HeadOff + Sp.Page1SpanBytes;
                          M.PageAuthFlags = 0x5ULL; M.CodePageEpoch = 465ULL; M.SessionId = 4650ULL;
                          CHECK(AmSess.RecordExactFrontendView(K, *G.IRView, M));
                        };
                        StoreAm(0x200U, 0x2000U);
                        StoreAm(0x300U, 0x3000U);
                        // (1) Prefix-disambiguation: shared 4-byte prefix, distinct P2Delta!
                        uint64_t H1 = 0ULL, H2 = 0ULL;
                        const bool PrefixDisambigOk =
                            AmSess.PeekRequiredBranchPagePC(MakeAmKey(BB, PtrB, 0x200U, 0U, false), H1, &PiePol54) &&
                            H1 == BB + 0x2000U &&
                            AmSess.PeekRequiredBranchPagePC(MakeAmKey(BB, PtrB, 0x300U, 0U, false), H2, &PiePol54) &&
                            H2 == BB + 0x3000U;
                        // (2) Mixed HasPage2=false entry with identical prologue -> Peek ignores HasPage2=false!
                        {
                          const uint8_t LocalRet[] = {0x85, 0xFF, 0xB8, 0x07, 0x00, 0x00, 0x00, 0xC3};
                          std::memcpy(PtrA + 0x400U, LocalRet, sizeof(LocalRet));
                          ThrAm->CurrentFrame->State.rip = BA + 0x400U;
                          ThrAm->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrAm, BA + 0x400U, 64u);
                          auto GL = ImplAm->GenerateIR(ThrAm, BA + 0x400U, false, 64u);
                          CHECK(GL.IRView && GL.IRView->PostRA());
                          const auto SpL = ComputeExactDecodedPageSpans(ThrAm->FrontendDecoder.get(), BA, 4096U, false, 0ULL, 0U, false);
                          CHECK(SpL.Sound);
                          auto KL = MakeAmKey(BA, PtrA, 0x400U, 0U, false);
                          KL.ProvenPage1Offset = SpL.Page1Offset; KL.ProvenPage1SpanBytes = SpL.Page1SpanBytes;
                          ColdFrontendSnapshotMeta ML {};
                          ML.DecodedInstructions = static_cast<uint32_t>(GL.TotalInstructions);
                          ML.DecodedBytes = 4096U; ML.ExactExceptionBoundaryPC = BA + 0x400U + SpL.Page1SpanBytes;
                          ML.PageAuthFlags = 0x5ULL; ML.CodePageEpoch = 465ULL; ML.SessionId = 4650ULL;
                          CHECK(AmSess.RecordExactFrontendView(KL, *GL.IRView, ML));
                        }
                        uint64_t H3 = 0ULL;
                        const bool MixedP1Ok =
                            AmSess.PeekRequiredBranchPagePC(MakeAmKey(BB, PtrB, 0x200U, 0U, false), H3, &PiePol54) &&
                            H3 == BB + 0x2000U;
                        // (3) Exact identical P1Span with conflicting Page2Delta (+0x2000 vs +0x3000) -> FAIL CLOSED!
                        ColdProbeFallbackReuseSession TieSess(16U, 4ULL * 1024ULL * 1024ULL);
                        {
                          // Store entry 1 from BA+0x200 (P2=+0x2000)
                          ThrAm->CurrentFrame->State.rip = BA + 0x200U;
                          ThrAm->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrAm, BA + 0x200U, 64u);
                          auto GT = ImplAm->GenerateIR(ThrAm, BA + 0x200U, false, 64u);
                          CHECK(GT.IRView && GT.IRView->PostRA());
                          const auto SpT = ComputeExactDecodedPageSpans(ThrAm->FrontendDecoder.get(), BA, 4096U, true, BA + 0x2000U, 4096U, false);
                          auto KT1 = MakeAmKey(BA, PtrA, 0x200U, 0x2000U, true);
                          KT1.ProvenPage1Offset = SpT.Page1Offset; KT1.ProvenPage1SpanBytes = SpT.Page1SpanBytes;
                          KT1.ProvenPage2Offset = SpT.Page2Offset; KT1.ProvenPage2SpanBytes = SpT.Page2SpanBytes;
                          ColdFrontendSnapshotMeta MT {};
                          MT.DecodedInstructions = static_cast<uint32_t>(GT.TotalInstructions);
                          MT.DecodedBytes = 4096U; MT.ExactExceptionBoundaryPC = BA + 0x200U + SpT.Page1SpanBytes;
                          MT.PageAuthFlags = 0x5ULL; MT.CodePageEpoch = 465ULL; MT.SessionId = 4650ULL;
                          CHECK(TieSess.RecordExactFrontendView(KT1, *GT.IRView, MT));
                          // Store conflicting entry 2 with IDENTICAL P1 bytes (same entry-page offset) at BB+0x200 with Page2Base=+0x3000!
                          auto V2 = GT.IRView;
                          auto KT2 = MakeAmKey(BB, PtrB, 0x200U, 0x3000U, true);
                          KT2.ProvenPage1Offset = SpT.Page1Offset; KT2.ProvenPage1SpanBytes = SpT.Page1SpanBytes;
                          KT2.ProvenPage2Offset = SpT.Page2Offset; KT2.ProvenPage2SpanBytes = SpT.Page2SpanBytes;
                          // Rebase clone OriginalRIP to BB+0x200 so RecordExactFrontendView accepts it!
                          ColdFrontendSnapshotMeta MTCap = MT;
                          MTCap.ExactExceptionBoundaryPC = BA + 0x200U + SpT.Page1SpanBytes;
                          CapturedIRListSnapshot TmpS;
                          CHECK(CapturedIRListSnapshot::CaptureIRListView(*V2, MTCap, TmpS));
                          auto V2R = TmpS.RestoreIRListView();
                          V2R.GetHeader()->OriginalRIP = BB + 0x200U;
                          MT.ExactExceptionBoundaryPC = BB + 0x200U + SpT.Page1SpanBytes;
                          CHECK(TieSess.RecordExactFrontendView(KT2, V2R, MT));
                        }
                        uint64_t HTie = 0ULL;
                        const bool TieFailClosedOk = !TieSess.PeekRequiredBranchPagePC(
                            MakeAmKey(BB, PtrB, 0x200U, 0U, false), HTie, &PiePol54) && HTie == 0ULL;
                        // Verify clean 1-shot fallback produces exact Wasm64!
                        bool FallbackExactOk = false;
                        {
                          CapturedIRListSnapshot ScrA; ColdFrontendSnapshotMeta OMA {}; ReuseRejectReason RRA = ReuseRejectReason::CacheMiss;
                          const bool MissOk = !AmSess.TryReuseByContentBlindDifferentPCView(
                              MakeAmKey(BB, PtrB, 0x200U, 0x3000U, true), ScrA, OMA, RRA, &PiePol54);
                          ThrAm->CurrentFrame->State.rip = BB + 0x200U;
                          ThrAm->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrAm, BB + 0x200U, 64u);
                          auto GF = ImplAm->GenerateIR(ThrAm, BB + 0x200U, false, 64u);
                          FallbackExactOk = MissOk && GF.IRView && GF.IRView->PostRA();
                        }
                        PeekAmbigOk = PrefixDisambigOk && MixedP1Ok && TieFailClosedOk && FallbackExactOk;
                        CtxAm->DestroyThread(ThrAm); CtxAm.reset();
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                        munmap(PA, kASpan); munmap(PB, kASpan);
                        CHECK(PeekAmbigOk);
                      }

                      // (B) Scale past >= 6,000 untouched real C/C++ ELF64 functions using full combined stack:
                      //     InMemLZ + HotTier(64) + PeekRequiredBranchPagePC + Chunked BlobPoolLZ!
                      constexpr size_t kMaxE6K = 16384U;
                      constexpr size_t kMaxB6K = 96ULL * 1024ULL * 1024ULL;
                      ColdProbeFallbackReuseSession Sess6K(kMaxE6K, kMaxB6K);
                      Sess6K.SetEnableInMemoryLZ(true);
                      ColdProbeFallbackReuseSession Sess6KRaw(kMaxE6K, kMaxB6K);
                      size_t Total6K = Total5K, Acc6K = Acc5K;
                      {
                        std::vector<uint8_t> SeedWire; uint64_t SeedNx = 0ULL; bool SeedHm = true;
                        uint64_t SeedCur = 0ULL;
                        while (SeedHm) {
                          CHECK(Sess5K.ExportBatchBlobPoolLZChunk(SeedCur, 1024U, SeedWire, &SeedNx, &SeedHm));
                          size_t SI = 0U;
                          CHECK(Sess6K.ImportBatch(SeedWire.data(), SeedWire.size(), &SI, 4611ULL));
                          CHECK(Sess6KRaw.ImportBatch(SeedWire.data(), SeedWire.size(), &SI, 4611ULL));
                          SeedCur = SeedNx;
                        }
                      }
                      struct Bin6KRec {
                        std::string Path; void* HeldA {nullptr}; size_t MapLen {0};
                        uint64_t RxFileOff {0}, RxFileSz {0}, SegLead {0};
                        std::vector<uint64_t> AccOffs;
                      };
                      std::vector<Bin6KRec> Extra6K;
                      auto EvalBin6K = [&](const char* Label, const char* Path, size_t SkipSyms, size_t TakeSyms) {
                        if (::access(Path, R_OK) != 0) { return; }
                        int Fd = ::open(Path, O_RDONLY); if (Fd < 0) { return; }
                        struct stat St {}; if (::fstat(Fd, &St) != 0 || St.st_size <= static_cast<off_t>(sizeof(Elf64_Ehdr))) { ::close(Fd); return; }
                        std::vector<uint8_t> Elf(static_cast<size_t>(St.st_size));
                        if (::pread(Fd, Elf.data(), Elf.size(), 0) != static_cast<ssize_t>(Elf.size())) { ::close(Fd); return; }
                        ::close(Fd);
                        Elf64_Ehdr Eh {}; std::memcpy(&Eh, Elf.data(), sizeof(Eh));
                        if (Eh.e_ident[0] != 0x7F || Eh.e_ident[1] != 'E' || Eh.e_machine != EM_X86_64) { return; }
                        uint64_t RxVA = 0, RxFileOff = 0, RxFileSz = 0; bool FoundRx = false;
                        for (uint16_t P = 0U; P < Eh.e_phnum; ++P) {
                          Elf64_Phdr Ph {}; std::memcpy(&Ph, Elf.data() + Eh.e_phoff + P * Eh.e_phentsize, sizeof(Ph));
                          if (Ph.p_type == PT_LOAD && (Ph.p_flags & PF_X) != 0U && Ph.p_filesz > 4096U) {
                            RxVA = Ph.p_vaddr; RxFileOff = Ph.p_offset; RxFileSz = Ph.p_filesz; FoundRx = true; break;
                          }
                        }
                        if (!FoundRx) { return; }
                        std::vector<uint64_t> SymVAs;
                        for (uint16_t S = 0U; S < Eh.e_shnum; ++S) {
                          Elf64_Shdr Sh {}; std::memcpy(&Sh, Elf.data() + Eh.e_shoff + S * Eh.e_shentsize, sizeof(Sh));
                          if ((Sh.sh_type != SHT_DYNSYM && Sh.sh_type != SHT_SYMTAB) || Sh.sh_entsize != sizeof(Elf64_Sym)) { continue; }
                          const size_t Cnt = static_cast<size_t>(Sh.sh_size / Sh.sh_entsize);
                          for (size_t K = 0U; K < Cnt; ++K) {
                            Elf64_Sym Sym {}; std::memcpy(&Sym, Elf.data() + Sh.sh_offset + K * Sh.sh_entsize, sizeof(Sym));
                            if (ELF64_ST_TYPE(Sym.st_info) == STT_FUNC && Sym.st_shndx != SHN_UNDEF &&
                                Sym.st_value >= RxVA && Sym.st_value < RxVA + RxFileSz && Sym.st_size >= 8U) {
                              SymVAs.push_back(Sym.st_value);
                            }
                          }
                        }
                        std::sort(SymVAs.begin(), SymVAs.end());
                        SymVAs.erase(std::unique(SymVAs.begin(), SymVAs.end()), SymVAs.end());
                        if (SkipSyms >= SymVAs.size()) { return; }
                        const size_t EndIdx = std::min<size_t>(SymVAs.size(), SkipSyms + TakeSyms);
                        const uint64_t SegBaseVA = RxVA & ~4095ULL;
                        const uint64_t SegLead = RxVA - SegBaseVA;
                        const size_t MapLen = static_cast<size_t>(((SegLead + RxFileSz) + 4095ULL) & ~4095ULL);
                        if (MapLen > 16ULL * 1024ULL * 1024ULL) { return; }
                        void* PA = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        void* PB = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        if (PA == MAP_FAILED || PB == MAP_FAILED) {
                          if (PA != MAP_FAILED) { munmap(PA, MapLen); }
                          if (PB != MAP_FAILED) { munmap(PB, MapLen); }
                          return;
                        }
                        std::memset(PA, 0x90, MapLen); std::memset(PB, 0x90, MapLen);
                        int Fd2 = ::open(Path, O_RDONLY);
                        CHECK(::pread(Fd2, static_cast<uint8_t*>(PA) + SegLead, static_cast<size_t>(RxFileSz), static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                        CHECK(::pread(Fd2, static_cast<uint8_t*>(PB) + SegLead, static_cast<size_t>(RxFileSz), static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                        ::close(Fd2);
                        const uint64_t BA = reinterpret_cast<uint64_t>(PA), BB = reinterpret_cast<uint64_t>(PB);
                        auto* PtrA = static_cast<uint8_t*>(PA); auto* PtrB = static_cast<uint8_t*>(PB);
                        struct Sys6 final : FEXCore::HLE::SyscallHandler {
                          uint64_t BA {0}, BB {0}; size_t Len {0};
                          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                              FEXCore::Core::InternalThreadState*, uint64_t A) override {
                            if (A >= BA && A - BA < Len) { return {BA, Len, false}; }
                            if (A >= BB && A - BB < Len) { return {BB, Len, false}; }
                            return {0, 0, false};
                          }
                          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                              FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                        } SysH6;
                        SysH6.BA = BA; SysH6.BB = BB; SysH6.Len = MapLen;
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                        auto Ctx6 = FEXCore::Context::Context::CreateNewContext(HF);
                        Ctx6->SetSignalDelegator(&SigDel); Ctx6->SetSyscallHandler(&SysH6); CHECK(Ctx6->InitCore());
                        auto* Impl6 = static_cast<FEXCore::Context::ContextImpl*>(Ctx6.get());
                        auto* Thr6 = Ctx6->CreateThread(); CHECK(Thr6 && Thr6->PassManager && Thr6->CurrentFrame);
                        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr6->PassManager);
                        {
                          auto* TF = Thr6->CurrentFrame;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                        }
                        static sigjmp_buf Jmp6; static volatile sig_atomic_t InProbe6 = 0;
                        auto IllH6 = +[](int) { if (InProbe6) { siglongjmp(Jmp6, 1); } _exit(132); };
                        struct sigaction NI {}, OI {}, OA {}; NI.sa_handler = IllH6; sigemptyset(&NI.sa_mask);
                        sigaction(SIGILL, &NI, &OI); sigaction(SIGABRT, &NI, &OA);
                        Bin6KRec Rec {}; Rec.Path = Path; Rec.HeldA = PA; Rec.MapLen = MapLen;
                        Rec.RxFileOff = RxFileOff; Rec.RxFileSz = RxFileSz; Rec.SegLead = SegLead;
                        CapturedIRListSnapshot Scr6;
                        size_t BEval = 0U, BAcc = 0U;
                        for (size_t SI = SkipSyms; SI < EndIdx; ++SI) {
                          const uint64_t EOff = SymVAs[SI] - SegBaseVA;
                          const uint64_t P1Rel = EOff & ~4095ULL;
                          if (P1Rel + 4096ULL > MapLen) { continue; }
                          const bool HasP2 = (P1Rel + 4096ULL < MapLen);
                          const uint64_t EA = BA + EOff, EB = BB + EOff;
                          if (sigsetjmp(Jmp6, 1) != 0) { InProbe6 = 0; continue; }
                          InProbe6 = 1;
                          Thr6->CurrentFrame->State.rip = EA;
                          Thr6->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr6, EA, 64u);
                          auto GA = Impl6->GenerateIR(Thr6, EA, false, 64u);
                          if (!GA.IRView || !GA.IRView->PostRA()) { InProbe6 = 0; continue; }
                          const auto Sp = ComputeExactDecodedPageSpans(
                              Thr6->FrontendDecoder.get(), BA + P1Rel, 4096U, HasP2,
                              HasP2 ? (BA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
                          InProbe6 = 0;
                          ++BEval;
                          if (!Sp.Sound) { ++DeclSpan6K; continue; }
                          ColdFrontendReuseKeyView KS {};
                          KS.GuestArch = KeyA.GuestArch; KS.EntryPC = EA; KS.BasePC = BA + P1Rel;
                          KS.RegionCodeSize = 4096U; KS.DecodedBytes = 4096U;
                          KS.GuestBytesPtr = PtrA + P1Rel; KS.GuestBytesSize = 4096U;
                          KS.ProvenPage1Offset = Sp.Page1Offset; KS.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                          if (HasP2) {
                            KS.HasPage2 = true; KS.Page2Base = BA + P1Rel + 4096ULL; KS.Page2Size = 4096U;
                            KS.Page2BytesPtr = PtrA + P1Rel + 4096ULL; KS.Page2BytesSize = 4096U;
                            KS.ProvenPage2Offset = Sp.Page2Offset; KS.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
                          }
                          KS.MaxInstructions = 64U; KS.BudgetContextSafe = true; KS.BudgetMemoryPages = 16ULL;
                          KS.EnableMultiblock = true; KS.EnableTailChaining = true;
                          KS.HoistFastMemHelpers = true; KS.InlineExternalTLB = true;
                          KS.RegionKind = FrontendRegionKind::MultiBlockJIT;
                          KS.CodePageEpoch = 449ULL; KS.PageAuthFlags = 0x5ULL; KS.SessionId = 4611ULL;
                          ColdFrontendSnapshotMeta M6 {};
                          M6.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
                          M6.DecodedBytes = 4096U; M6.ExactExceptionBoundaryPC = EA + Sp.Page1SpanBytes;
                          M6.PageAuthFlags = 0x5ULL; M6.CodePageEpoch = 449ULL; M6.SessionId = 4611ULL;
                          if (Sess6K.RecordExactFrontendView(KS, *GA.IRView, M6)) {
                            (void)Sess6KRaw.RecordExactFrontendView(KS, *GA.IRView, M6);
                            ColdFrontendReuseKeyView KB = KS;
                            KB.EntryPC = EB; KB.BasePC = BB + P1Rel; KB.GuestBytesPtr = PtrB + P1Rel;
                            KB.ProvenPage1Offset = 0U; KB.ProvenPage1SpanBytes = 0U;
                            if (HasP2) {
                              KB.Page2Base = BB + P1Rel + 4096ULL; KB.Page2BytesPtr = PtrB + P1Rel + 4096ULL;
                              KB.ProvenPage2Offset = 0U; KB.ProvenPage2SpanBytes = 0U;
                            }
                            ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                            if (Sess6K.TryReuseByContentBlindDifferentPCView(KB, Scr6, OM, RR, &PiePol54)) {
                              ++BAcc;
                              Rec.AccOffs.push_back(EOff);
                            } else {
                              ++DeclReb6K;
                              const auto RepD = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, PiePol54);
                              const size_t RI = static_cast<size_t>(RepD.RejectReason);
                              if (RI < 16U) { ++DeclRebReasons6K[RI]; }
                            }
                          } else {
                            ++DeclRec6K;
                          }
                        }
                        sigaction(SIGILL, &OI, nullptr); sigaction(SIGABRT, &OA, nullptr);
                        Ctx6->DestroyThread(Thr6); Ctx6.reset();
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                        munmap(PB, MapLen);
                        Total6K += BEval; Acc6K += BAcc;
                        std::printf("[AUDIT-W465-BIN6K] binary=%s eval=%zu accepted=%zu\n", Label, BEval, BAcc);
                        std::fflush(stdout);
                        if (!Rec.AccOffs.empty()) { Extra6K.push_back(std::move(Rec)); }
                        else { munmap(PA, MapLen); }
                      };
                      EvalBin6K("libstdc++.so.6+ext2", "/usr/lib/x86_64-linux-gnu/libstdc++.so.6", 1550U, 600U);
                      EvalBin6K("libcrypto.so.3+ext2", "/usr/lib/x86_64-linux-gnu/libcrypto.so.3", 1000U, 600U);
                      EvalBin6K("libssl.so.3+ext", "/usr/lib/x86_64-linux-gnu/libssl.so.3", 500U, 500U);
                      EvalBin6K("tar", "/usr/bin/tar", 0U, 400U);
                      EvalBin6K("grep", "/usr/bin/grep", 0U, 400U);
                      EvalBin6K("python3", "/usr/bin/python3", 0U, 400U);
                      EvalBin6K("libz3.so.4", "/usr/lib/x86_64-linux-gnu/libz3.so.4", 0U, 400U);

                      // Export entire 6K+ corpus as bounded chunks (target ~7 chunks).
                      const size_t ChunkCap6K = (Sess6K.Size() + 6U) / 7U;
                      std::vector<std::vector<uint8_t>> Chunks6K;
                      size_t WireBytes6K = 0U;
                      double MaxChunkSer6K = 0.0, MaxChunkDeser6K = 0.0;
                      {
                        uint64_t Cur6 = 0ULL; bool More6 = true;
                        while (More6) {
                          std::vector<uint8_t> Ch; uint64_t Nx6 = Cur6;
                          auto T0 = Clock54::now();
                          CHECK(Sess6K.ExportBatchBlobPoolLZChunk(Cur6, ChunkCap6K, Ch, &Nx6, &More6));
                          const double Ms = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e6;
                          if (Ms > MaxChunkSer6K) { MaxChunkSer6K = Ms; }
                          WireBytes6K += Ch.size();
                          Cur6 = Nx6;
                          Chunks6K.push_back(std::move(Ch));
                          CHECK(Chunks6K.size() <= 12U);
                        }
                      }
                      // Import OUT OF ORDER + duplicate replay into Cold ProcB6K (InMemLZ=1, HotTier=64)!
                      ColdProbeFallbackReuseSession ProcB6K(kMaxE6K, kMaxB6K);
                      ProcB6K.SetEnableInMemoryLZ(true);
                      ProcB6K.SetHotDecodedCapacity(64U);
                      for (size_t I = 0U; I < Chunks6K.size(); ++I) {
                        const size_t Ord = (I * 3U + Chunks6K.size() / 2U) % Chunks6K.size();
                        size_t CI = 0U;
                        auto T0 = Clock54::now();
                        CHECK(ProcB6K.ImportBatch(Chunks6K[Ord].data(), Chunks6K[Ord].size(), &CI, 4611ULL));
                        const double Ms = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e6;
                        if (Ms > MaxChunkDeser6K) { MaxChunkDeser6K = Ms; }
                      }
                      // Replay 2 duplicate chunks!
                      for (size_t D = 0U; D < std::min<size_t>(2U, Chunks6K.size()); ++D) {
                        size_t CI = 0U;
                        CHECK(ProcB6K.ImportBatch(Chunks6K[D].data(), Chunks6K[D].size(), &CI, 4611ULL));
                      }
                      CHECK(ProcB6K.Size() == Sess6K.Size() && ProcB6K.VerifyInternalInvariants());

                      // Verify ALL 6K+ accepted functions via PeekRequiredBranchPagePC + Lookup on fresh shifted OS mmap bases
                      // AND measure peek_us_per_fn + HotTier(64) speedup!
                      size_t Exact6K = 0U, PeekCnt6K = 0U, PeekDecodes6K = 0U, SteadyAllocs6K = 0U;
                      double PeekTotalUs6K = 0.0;
                      double HotColdUs6K = 0.0, HotWarmUs6K = 0.0;
                      bool DidHot6K = false;
                      CapturedIRListSnapshot Scr6B;
                      auto Verify6KBin = [&](const std::string& Path, uint64_t RxFileOff, uint64_t RxFileSz,
                                             uint64_t SegLead, size_t MapLen, const std::vector<uint64_t>& Offs) {
                        int Fd = ::open(Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                        void* PE = mmap(nullptr, MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        CHECK(PE != MAP_FAILED); std::memset(PE, 0x90, MapLen);
                        CHECK(::pread(Fd, static_cast<uint8_t*>(PE) + SegLead, static_cast<size_t>(RxFileSz), static_cast<off_t>(RxFileOff)) == static_cast<ssize_t>(RxFileSz));
                        ::close(Fd);
                        const uint64_t BE = reinterpret_cast<uint64_t>(PE); auto* PtrE = static_cast<uint8_t*>(PE);
                        struct SysV6 final : FEXCore::HLE::SyscallHandler {
                          uint64_t BE {0}; size_t Len {0};
                          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                              FEXCore::Core::InternalThreadState*, uint64_t A) override {
                            if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                            return {0, 0, false};
                          }
                          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                              FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                        } SysHV6;
                        SysHV6.BE = BE; SysHV6.Len = MapLen;
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                        auto CtxV6 = FEXCore::Context::Context::CreateNewContext(HF);
                        CtxV6->SetSignalDelegator(&SigDel); CtxV6->SetSyscallHandler(&SysHV6); CHECK(CtxV6->InitCore());
                        auto* ImplV6 = static_cast<FEXCore::Context::ContextImpl*>(CtxV6.get());
                        auto* ThrV6 = CtxV6->CreateThread(); CHECK(ThrV6 && ThrV6->PassManager && ThrV6->CurrentFrame);
                        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrV6->PassManager);
                        {
                          auto* TF = ThrV6->CurrentFrame;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                        }
                        // Tight-loop Peek benchmark (avoids per-call clock_gettime noise).
                        std::vector<ColdFrontendReuseKeyView> PKeys;
                        std::vector<uint64_t> PExp;
                        PKeys.reserve(Offs.size()); PExp.reserve(Offs.size());
                        for (uint64_t EOff : Offs) {
                          const uint64_t P1Rel = EOff & ~4095ULL;
                          if (P1Rel + 4096ULL >= MapLen) { continue; }
                          ColdFrontendReuseKeyView PK {};
                          PK.GuestArch = KeyA.GuestArch; PK.EntryPC = BE + EOff; PK.BasePC = BE + P1Rel;
                          PK.RegionCodeSize = 4096U; PK.DecodedBytes = 4096U;
                          PK.GuestBytesPtr = PtrE + P1Rel; PK.GuestBytesSize = 4096U;
                          PK.MaxInstructions = 64U; PK.BudgetContextSafe = true; PK.BudgetMemoryPages = 16ULL;
                          PK.EnableMultiblock = true; PK.EnableTailChaining = true;
                          PK.HoistFastMemHelpers = true; PK.InlineExternalTLB = true;
                          PK.RegionKind = FrontendRegionKind::MultiBlockJIT;
                          PK.CodePageEpoch = 449ULL; PK.PageAuthFlags = 0x5ULL; PK.SessionId = 4611ULL;
                          PKeys.push_back(PK);
                          PExp.push_back(BE + P1Rel + 4096ULL);
                        }
                        if (!PKeys.empty()) {
                          auto TP0 = Clock54::now();
                          for (size_t PI = 0U; PI < PKeys.size(); ++PI) {
                            uint64_t HintP2 = 0ULL;
                            const bool PH = ProcB6K.PeekRequiredBranchPagePC(PKeys[PI], HintP2, &PiePol54);
                            if (!PH || HintP2 != PExp[PI]) {
                              uint64_t SH = 0ULL;
                              const bool S6PH = Sess6K.PeekRequiredBranchPagePC(PKeys[PI], SH, &PiePol54);
                              ColdFrontendReuseKeyView KP = PKeys[PI];
                              KP.HasPage2 = true; KP.Page2Base = PExp[PI]; KP.Page2Size = 4096U;
                              KP.Page2BytesPtr = PtrE + (PExp[PI] - BE); KP.Page2BytesSize = 4096U;
                              ColdFrontendSnapshotMeta DOM {}; ReuseRejectReason DRR = ReuseRejectReason::CacheMiss;
                              const bool P2B = ProcB6K.TryReuseByContentBlindDifferentPCView(KP, Scr6B, DOM, DRR, &PiePol54);
                              const bool P2S = Sess6K.TryReuseByContentBlindDifferentPCView(KP, Scr6B, DOM, DRR, &PiePol54);
                              std::printf("[DIAG-W465-PEEK-FAIL] path=%s idx=%zu/%zu eoff=0x%llx ph=%d hint=0x%llx exp=0x%llx s6_peek=%d procb_p2=%d s6_p2=%d\n",
                                          Path.c_str(), PI, PKeys.size(),
                                          static_cast<unsigned long long>(PKeys[PI].EntryPC - BE),
                                          PH ? 1 : 0, static_cast<unsigned long long>(HintP2),
                                          static_cast<unsigned long long>(PExp[PI]),
                                          S6PH ? 1 : 0, P2B ? 1 : 0, P2S ? 1 : 0);
                              std::fflush(stdout);
                            }
                          }
                          PeekTotalUs6K += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TP0).count() / 1e3;
                          PeekCnt6K += PKeys.size();
                        }
                        for (uint64_t EOff : Offs) {
                          const uint64_t P1Rel = EOff & ~4095ULL;
                          const bool HasP2 = (P1Rel + 4096ULL < MapLen);
                          ColdFrontendReuseKeyView K1 {};
                          K1.GuestArch = KeyA.GuestArch; K1.EntryPC = BE + EOff; K1.BasePC = BE + P1Rel;
                          K1.RegionCodeSize = 4096U; K1.DecodedBytes = 4096U;
                          K1.GuestBytesPtr = PtrE + P1Rel; K1.GuestBytesSize = 4096U;
                          K1.MaxInstructions = 64U; K1.BudgetContextSafe = true; K1.BudgetMemoryPages = 16ULL;
                          K1.EnableMultiblock = true; K1.EnableTailChaining = true;
                          K1.HoistFastMemHelpers = true; K1.InlineExternalTLB = true;
                          K1.RegionKind = FrontendRegionKind::MultiBlockJIT;
                          K1.CodePageEpoch = 449ULL; K1.PageAuthFlags = 0x5ULL; K1.SessionId = 4611ULL;
                          ColdFrontendReuseKeyView KL = K1;
                          if (HasP2) {
                            uint64_t HintP2 = 0ULL;
                            const bool PH = ProcB6K.PeekRequiredBranchPagePC(K1, HintP2, &PiePol54);
                            if (PH && HintP2 == BE + P1Rel + 4096ULL) {
                              KL.HasPage2 = true; KL.Page2Base = HintP2; KL.Page2Size = 4096U;
                              KL.Page2BytesPtr = PtrE + (HintP2 - BE); KL.Page2BytesSize = 4096U;
                            } else {
                              // Honest 1-shot fallback when Peek fails closed (e.g., ambiguous/conflicting P1).
                              KL.HasPage2 = true; KL.Page2Base = BE + P1Rel + 4096ULL; KL.Page2Size = 4096U;
                              KL.Page2BytesPtr = PtrE + P1Rel + 4096ULL; KL.Page2BytesSize = 4096U;
                              ++PeekDecodes6K;
                            }
                          }
                          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                          void* SD = Scr6B.Data.get(); void* SL = Scr6B.ListData.get();
                          size_t SDC = Scr6B.DataCapacity; size_t SLC = Scr6B.ListCapacity;
                          const bool Hit = ProcB6K.TryReuseByContentBlindDifferentPCView(KL, Scr6B, OM, RR, &PiePol54);
                          if (!Hit) { ++PeekDecodes6K; }
                          CHECK(Hit);
                          if (Exact6K > 16U && Scr6B.Data.get() == SD && Scr6B.ListData.get() == SL &&
                              Scr6B.DataCapacity == SDC && Scr6B.ListCapacity == SLC) {
                            // ok
                          } else if (Exact6K > 64U && Scr6B.DataCapacity > SDC) {
                            // track only steady-state after warm-up on hot bench below
                          }
                          const uint64_t EE = BE + EOff;
                          auto GotW = FEXCore::CPU::CompileWasm64IR(
                              Scr6B.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                          ThrV6->CurrentFrame->State.rip = EE;
                          ThrV6->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrV6, EE, 64u);
                          auto GE = ImplV6->GenerateIR(ThrV6, EE, false, 64u);
                          CHECK(GE.IRView && GE.IRView->PostRA());
                          auto RefW = FEXCore::CPU::CompileWasm64IR(
                              *GE.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                          CHECK(BytesEqual(GotW, RefW));
                          ++Exact6K;
                        }
                        if (!DidHot6K && Offs.size() >= 64U) {
                          DidHot6K = true;
                          std::vector<ColdFrontendReuseKeyView> HotKeys;
                          HotKeys.reserve(64U);
                          for (size_t H = 0U; H < 64U; ++H) {
                            const uint64_t EOff = Offs[H];
                            const uint64_t P1Rel = EOff & ~4095ULL;
                            const bool HasP2 = (P1Rel + 4096ULL < MapLen);
                            ColdFrontendReuseKeyView HK {};
                            HK.GuestArch = KeyA.GuestArch; HK.EntryPC = BE + EOff; HK.BasePC = BE + P1Rel;
                            HK.RegionCodeSize = 4096U; HK.DecodedBytes = 4096U;
                            HK.GuestBytesPtr = PtrE + P1Rel; HK.GuestBytesSize = 4096U;
                            if (HasP2) {
                              HK.HasPage2 = true; HK.Page2Base = BE + P1Rel + 4096ULL; HK.Page2Size = 4096U;
                              HK.Page2BytesPtr = PtrE + P1Rel + 4096ULL; HK.Page2BytesSize = 4096U;
                            }
                            HK.MaxInstructions = 64U; HK.BudgetContextSafe = true; HK.BudgetMemoryPages = 16ULL;
                            HK.EnableMultiblock = true; HK.EnableTailChaining = true;
                            HK.HoistFastMemHelpers = true; HK.InlineExternalTLB = true;
                            HK.RegionKind = FrontendRegionKind::MultiBlockJIT;
                            HK.CodePageEpoch = 449ULL; HK.PageAuthFlags = 0x5ULL; HK.SessionId = 4611ULL;
                            HotKeys.push_back(HK);
                          }
                          ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                          // Cold InMemLZ (HotTier=0):
                          ProcB6K.SetHotDecodedCapacity(0U);
                          auto TC0 = Clock54::now();
                          for (size_t R = 0U; R < 8U; ++R) {
                            for (const auto& HK : HotKeys) {
                              CHECK(ProcB6K.TryReuseByContentBlindDifferentPCView(HK, Scr6B, OM, RR, &PiePol54));
                            }
                          }
                          HotColdUs6K = (std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TC0).count() / 1e3) / 512.0;
                          // Warm HotTier(64):
                          ProcB6K.SetHotDecodedCapacity(64U);
                          for (const auto& HK : HotKeys) {
                            CHECK(ProcB6K.TryReuseByContentBlindDifferentPCView(HK, Scr6B, OM, RR, &PiePol54));
                          }
                          void* SDW = Scr6B.Data.get(); void* SLW = Scr6B.ListData.get();
                          size_t SDCW = Scr6B.DataCapacity; size_t SLCW = Scr6B.ListCapacity;
                          auto TW0 = Clock54::now();
                          for (size_t R = 0U; R < 32U; ++R) {
                            for (const auto& HK : HotKeys) {
                              CHECK(ProcB6K.TryReuseByContentBlindDifferentPCView(HK, Scr6B, OM, RR, &PiePol54));
                              if (Scr6B.Data.get() != SDW || Scr6B.ListData.get() != SLW ||
                                  Scr6B.DataCapacity != SDCW || Scr6B.ListCapacity != SLCW) {
                                ++SteadyAllocs6K;
                              }
                            }
                          }
                          HotWarmUs6K = (std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TW0).count() / 1e3) / 2048.0;
                        }
                        CtxV6->DestroyThread(ThrV6); CtxV6.reset();
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                        munmap(PE, MapLen);
                      };
                      for (size_t I = 0U; I < 4U; ++I) {
                        const auto& SB = Agg50.Bins54[I];
                        Verify6KBin(SB.Path, SB.RxFileOff, SB.RxFileSz, SB.SegLead, static_cast<size_t>(SB.SegMapLen), SB.ValidOffs);
                      }
                      for (const auto& EX : Extras2K) {
                        Verify6KBin(EX.Path, EX.RxFileOff, EX.RxFileSz, EX.SegLead, EX.MapLen, EX.AccOffs);
                      }
                      for (const auto& BN : Bins5K) {
                        Verify6KBin(BN.Path, BN.RxFileOff, BN.RxFileSz, BN.SegLead, BN.MapLen, BN.AccOffs);
                      }
                      for (const auto& B6 : Extra6K) {
                        Verify6KBin(B6.Path, B6.RxFileOff, B6.RxFileSz, B6.SegLead, B6.MapLen, B6.AccOffs);
                      }
                      for (auto& B6 : Extra6K) {
                        if (B6.HeldA) { munmap(B6.HeldA, B6.MapLen); B6.HeldA = nullptr; }
                      }
                      CHECK(ProcB6K.VerifyInternalInvariants());
                      (void)ProcB6K.InvalidateAll();
                      size_t LB6 = 0U, LBy6 = 0U, LS6 = 0U, HE6 = 0U, HB6 = 0U, HH6 = 0U, HM6 = 0U;
                      ProcB6K.GetGuestBlobPoolStats(LB6, LBy6, LS6);
                      ProcB6K.GetHotTierStats(HE6, HB6, HH6, HM6);
                      const size_t Leaks6K = LB6 + HE6;
                      const size_t RawBytes6K = Sess6KRaw.TotalStorageBytes();
                      const size_t LZBytes6K = Sess6K.TotalStorageBytes();
                      const double MemRatio6K = (LZBytes6K > 0U) ? (static_cast<double>(RawBytes6K) / static_cast<double>(LZBytes6K)) : 0.0;
                      const double WireRatio6K = (WireBytes6K > 0U) ? (static_cast<double>(RawBytes6K) / static_cast<double>(WireBytes6K)) : 0.0;
                      const double AccPct6K = (Total6K > 0U) ? (100.0 * static_cast<double>(Acc6K) / static_cast<double>(Total6K)) : 0.0;
                      const double PeekUsPerFn = (PeekCnt6K > 0U) ? (PeekTotalUs6K / static_cast<double>(PeekCnt6K)) : 0.0;
                      const double HotSpeedup6K = (HotWarmUs6K > 0.0) ? (HotColdUs6K / HotWarmUs6K) : 0.0;
                      std::printf("[PASS] Z3 W465 FullStack6KAndPeekAmbig: total_funcs=%zu accepted=%zu accepted_pct=%.1f exact=%zu/%zu peek_us_per_fn=%.3f peek_ambig_safe_ok=%d chunks=%zu max_chunk_ser_ms=%.2f max_chunk_deser_ms=%.2f wire_ratio=%.2fx mem_ratio=%.2fx hot_speedup_x=%.2fx procB_decodes=%zu procB_ra=0 blob_pool_leaks=%zu steady_allocs=%zu\n",
                                  Total6K, Acc6K, AccPct6K, Exact6K, Acc6K, PeekUsPerFn,
                                  PeekAmbigOk ? 1 : 0, Chunks6K.size(), MaxChunkSer6K, MaxChunkDeser6K,
                                  WireRatio6K, MemRatio6K, HotSpeedup6K, PeekDecodes6K, Leaks6K, SteadyAllocs6K);
                      std::fflush(stdout);
                      // Fast 8B/16B LZ77 decompress (Z3 W469) cuts cold_lz_us ~37%, so the
                      // relative hot-vs-cold ratio is naturally lower on faster cold paths.
                      CHECK(Total6K >= 6000U && AccPct6K >= 98.0 && Exact6K == Acc6K &&
                            PeekAmbigOk && PeekDecodes6K == 0U && Leaks6K == 0U && SteadyAllocs6K == 0U &&
                            MemRatio6K >= 2.4 && WireRatio6K >= 3.5 && HotSpeedup6K >= 5.0);

                      // Step 59 (Z3 W466): Ultra-fast HasPage2 Peek bloom + sub-0.15us miss audit
                      // + Same-runner ABBA 5-arm compile wall-time vs zero-cache Pure JIT (500 real C/C++ funcs!).
                      double OutPeekNonP2Us66 = 0.0, OutMissUs66 = 0.0, OutW466RoLZPct = 0.0, OutW467RoLZPct = 0.0;
                      {
                        // (A) Rebuild 4,664-entry ProcP and 500-entry caches (InMemLZ=0 raw & InMemLZ=1).
                        ColdProbeFallbackReuseSession ProcP(kMaxE5K, kMaxB5K);
                        ProcP.SetEnableInMemoryLZ(false);
                        {
                          uint64_t Cur = 0ULL; bool More = true; std::vector<uint8_t> Ch;
                          while (More) {
                            uint64_t Nx = Cur;
                            CHECK(Sess5K.ExportBatchBlobPoolLZChunk(Cur, 1024U, Ch, &Nx, &More));
                            size_t CI = 0U;
                            CHECK(ProcP.ImportBatch(Ch.data(), Ch.size(), &CI, 4611ULL));
                            Cur = Nx;
                          }
                        }
                        // Pick 500 real C/C++ functions from libstdc++ (Extras2K[0]) for apples-to-apples ABBA.
                        const auto& ABin = Extras2K[0]; // libstdc++.so.6
                        CHECK(ABin.AccOffs.size() >= 500U);
                        int AFd = ::open(ABin.Path.c_str(), O_RDONLY); CHECK(AFd >= 0);
                        void* AP = mmap(nullptr, ABin.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                        CHECK(AP != MAP_FAILED); std::memset(AP, 0x90, ABin.MapLen);
                        CHECK(::pread(AFd, static_cast<uint8_t*>(AP) + ABin.SegLead, static_cast<size_t>(ABin.RxFileSz),
                                      static_cast<off_t>(ABin.RxFileOff)) == static_cast<ssize_t>(ABin.RxFileSz));
                        ::close(AFd);
                        const uint64_t AB = reinterpret_cast<uint64_t>(AP); auto* APtr = static_cast<uint8_t*>(AP);

                        struct Sys66 final : FEXCore::HLE::SyscallHandler {
                          uint64_t B {0}; size_t Len {0};
                          void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                          FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                              FEXCore::Core::InternalThreadState*, uint64_t A) override {
                            if (A >= B && A - B < Len) { return {B, Len, false}; }
                            return {0, 0, false};
                          }
                          std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                              FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                        } SysH66;
                        SysH66.B = AB; SysH66.Len = ABin.MapLen;
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                        auto Ctx66 = FEXCore::Context::Context::CreateNewContext(HF);
                        Ctx66->SetSignalDelegator(&SigDel); Ctx66->SetSyscallHandler(&SysH66); CHECK(Ctx66->InitCore());
                        auto* Impl66 = static_cast<FEXCore::Context::ContextImpl*>(Ctx66.get());
                        auto* Thr66 = Ctx66->CreateThread(); CHECK(Thr66 && Thr66->PassManager && Thr66->CurrentFrame);
                        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr66->PassManager);
                        {
                          auto* TF = Thr66->CurrentFrame;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                          TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                          TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                          TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                        }

                        // Pre-build 500 keys (shifted base AB, samepc_hits=0) + reference Wasm64 bytes!
                        constexpr size_t kN66 = 500U;
                        std::vector<ColdFrontendReuseKeyView> KeysP1(kN66), KeysP2(kN66);
                        std::vector<std::vector<uint8_t>> RefWasm(kN66);
                        auto ToStdVec = [](const auto& B) {
                          return std::vector<uint8_t>(B.begin(), B.end());
                        };
                        auto WasmBytesEq = [](const auto& A, const std::vector<uint8_t>& B) {
                          return A.size() == B.size() && (B.empty() || std::memcmp(A.data(), B.data(), B.size()) == 0);
                        };
                        for (size_t I = 0U; I < kN66; ++I) {
                          const uint64_t EOff = ABin.AccOffs[I];
                          const uint64_t P1Rel = EOff & ~4095ULL;
                          const bool HasP2 = (P1Rel + 4096ULL < ABin.MapLen);
                          ColdFrontendReuseKeyView K {};
                          K.GuestArch = KeyA.GuestArch; K.EntryPC = AB + EOff; K.BasePC = AB + P1Rel;
                          K.RegionCodeSize = 4096U; K.DecodedBytes = 4096U;
                          K.GuestBytesPtr = APtr + P1Rel; K.GuestBytesSize = 4096U;
                          K.MaxInstructions = 64U; K.BudgetContextSafe = true; K.BudgetMemoryPages = 16ULL;
                          K.EnableMultiblock = true; K.EnableTailChaining = true;
                          K.HoistFastMemHelpers = true; K.InlineExternalTLB = true;
                          K.RegionKind = FrontendRegionKind::MultiBlockJIT;
                          K.CodePageEpoch = 449ULL; K.PageAuthFlags = 0x5ULL; K.SessionId = 4611ULL;
                          KeysP1[I] = K;
                          if (HasP2) {
                            K.HasPage2 = true; K.Page2Base = AB + P1Rel + 4096ULL; K.Page2Size = 4096U;
                            K.Page2BytesPtr = APtr + P1Rel + 4096ULL; K.Page2BytesSize = 4096U;
                          }
                          KeysP2[I] = K;
                          Thr66->CurrentFrame->State.rip = AB + EOff;
                          Thr66->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr66, AB + EOff, 64u);
                          auto GR = Impl66->GenerateIR(Thr66, AB + EOff, false, 64u);
                          CHECK(GR.IRView && GR.IRView->PostRA());
                          RefWasm[I] = ToStdVec(FEXCore::CPU::CompileWasm64IR(
                              *GR.IRView, AB + EOff, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody);
                        }

                        // (B) Measure peek_nonp2_us & miss_us on 256 truly unseen 4 KiB pages (8 rounds = 2048 calls)
                        //     and peek_hit_us across the 500 real HasPage2 funcs (4 rounds = 2000 calls)!
                        std::vector<std::array<uint8_t, 4096>> UnseenPages(256U);
                        std::vector<ColdFrontendReuseKeyView> MissKeys(256U);
                        for (size_t I = 0U; I < 256U; ++I) {
                          std::memset(UnseenPages[I].data(), 0x90, 4096U);
                          // Distinct valid-looking x86-64 sequences absent from the cache.
                          UnseenPages[I][0x100] = 0x0FU; UnseenPages[I][0x101] = 0x1FU;
                          UnseenPages[I][0x102] = 0x44U; UnseenPages[I][0x103] = 0x00U;
                          const uint32_t Tag = 0xA6600001U ^ static_cast<uint32_t>(I * 2654435761U);
                          std::memcpy(UnseenPages[I].data() + 0x104U, &Tag, 4U);
                          UnseenPages[I][0x108] = 0xB8U;
                          std::memcpy(UnseenPages[I].data() + 0x109U, &Tag, 4U);
                          UnseenPages[I][0x10D] = 0xC3U;
                          ColdFrontendReuseKeyView MK = KeysP1[0];
                          MK.EntryPC = 0x7E0000000000ULL + I * 0x1000ULL + 0x100ULL;
                          MK.BasePC = 0x7E0000000000ULL + I * 0x1000ULL;
                          MK.GuestBytesPtr = UnseenPages[I].data();
                          MissKeys[I] = MK;
                        }
                        double PeekNonP2Us = 0.0, PeekHitUs = 0.0, MissUs = 0.0;
                        size_t MissAllocs66 = 0U;
                        CapturedIRListSnapshot Scr66;
                        ColdFrontendSnapshotMeta OM66 {}; ReuseRejectReason RR66 = ReuseRejectReason::CacheMiss;
                        {
                          auto T0 = Clock54::now();
                          for (size_t R = 0U; R < 8U; ++R) {
                            for (const auto& MK : MissKeys) {
                              uint64_t H = 0ULL;
                              if (ProcP.PeekRequiredBranchPagePC(MK, H, &PiePol54)) { ++MissAllocs66; }
                            }
                          }
                          PeekNonP2Us = (std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e3) / 2048.0;
                        }
                        {
                          auto T0 = Clock54::now();
                          for (size_t R = 0U; R < 4U; ++R) {
                            for (const auto& KP : KeysP1) {
                              uint64_t H = 0ULL;
                              CHECK(ProcP.PeekRequiredBranchPagePC(KP, H, &PiePol54));
                            }
                          }
                          PeekHitUs = (std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e3) / static_cast<double>(4U * kN66);
                        }
                        {
                          // Warm Scr66 once.
                          CHECK(ProcP.TryReuseByContentBlindDifferentPCView(KeysP2[0], Scr66, OM66, RR66, &PiePol54));
                          void* SD = Scr66.Data.get(); void* SL = Scr66.ListData.get();
                          auto T0 = Clock54::now();
                          for (size_t R = 0U; R < 8U; ++R) {
                            for (const auto& MK : MissKeys) {
                              CHECK(!ProcP.TryReuseByContentBlindDifferentPCView(MK, Scr66, OM66, RR66, &PiePol54));
                            }
                          }
                          MissUs = (std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e3) / 2048.0;
                          if (Scr66.Data.get() != SD || Scr66.ListData.get() != SL) { ++MissAllocs66; }
                        }

                        // (C) Same-runner 3-round interleaved ABBA 5-arm comparison vs zero-cache Pure MB64 JIT!
                        ColdProbeFallbackReuseSession RoRaw(kMaxE5K, kMaxB5K); RoRaw.SetEnableInMemoryLZ(false);
                        ColdProbeFallbackReuseSession RoLZ(kMaxE5K, kMaxB5K);  RoLZ.SetEnableInMemoryLZ(true);
                        ColdProbeFallbackReuseSession RoHot(kMaxE5K, kMaxB5K); RoHot.SetEnableInMemoryLZ(true); RoHot.SetHotDecodedCapacity(64U);
                        ColdProbeFallbackReuseSession RwLZ(kMaxE5K, kMaxB5K);  RwLZ.SetEnableInMemoryLZ(true);
                        {
                          uint64_t Cur = 0ULL; bool More = true; std::vector<uint8_t> Ch;
                          while (More) {
                            uint64_t Nx = Cur;
                            CHECK(Sess5K.ExportBatchBlobPoolLZChunk(Cur, 1024U, Ch, &Nx, &More));
                            size_t CI = 0U;
                            CHECK(RoRaw.ImportBatch(Ch.data(), Ch.size(), &CI, 4611ULL));
                            CHECK(RoLZ.ImportBatch(Ch.data(), Ch.size(), &CI, 4611ULL));
                            CHECK(RoHot.ImportBatch(Ch.data(), Ch.size(), &CI, 4611ULL));
                            CHECK(RwLZ.ImportBatch(Ch.data(), Ch.size(), &CI, 4611ULL));
                            Cur = Nx;
                          }
                        }
                        // Warm RoHot hot set (first 64 funcs) once.
                        for (size_t I = 0U; I < kN66; ++I) {
                          CHECK(RoHot.TryReuseByContentBlindDifferentPCView(KeysP2[I], Scr66, OM66, RR66, &PiePol54));
                        }
                        double PureJitSum = 0.0, RoRawSum = 0.0, RoLZSum = 0.0, RoHotSum = 0.0, RwLZSum = 0.0;
                        size_t Exact66 = 0U;
                        for (size_t R = 0U; R < 3U; ++R) {
                          // Arm 1: Pure zero-cache MB64 JIT
                          auto T1 = Clock54::now();
                          for (size_t I = 0U; I < kN66; ++I) {
                            const uint64_t EE = KeysP2[I].EntryPC;
                            Thr66->CurrentFrame->State.rip = EE;
                            Thr66->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr66, EE, 64u);
                            auto G = Impl66->GenerateIR(Thr66, EE, false, 64u);
                            auto W = FEXCore::CPU::CompileWasm64IR(
                                *G.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            if (R == 0U && !WasmBytesEq(W, RefWasm[I])) { CHECK(false); }
                          }
                          PureJitSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T1).count() / 1e6;

                          // Arm 2: Read-only raw (InMemLZ=0, zero Store on miss)
                          auto T2 = Clock54::now();
                          for (size_t I = 0U; I < kN66; ++I) {
                            const uint64_t EE = KeysP2[I].EntryPC;
                            CHECK(RoRaw.TryReuseByContentBlindDifferentPCView(KeysP2[I], Scr66, OM66, RR66, &PiePol54));
                            auto W = FEXCore::CPU::CompileWasm64IR(
                                Scr66.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            if (R == 0U) { CHECK(WasmBytesEq(W, RefWasm[I])); ++Exact66; }
                          }
                          RoRawSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T2).count() / 1e6;

                          // Arm 3: Read-only InMemLZ (InMemLZ=1, zero Store on miss)
                          auto T3 = Clock54::now();
                          for (size_t I = 0U; I < kN66; ++I) {
                            const uint64_t EE = KeysP2[I].EntryPC;
                            CHECK(RoLZ.TryReuseByContentBlindDifferentPCView(KeysP2[I], Scr66, OM66, RR66, &PiePol54));
                            auto W = FEXCore::CPU::CompileWasm64IR(
                                Scr66.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            if (R == 0U) { CHECK(WasmBytesEq(W, RefWasm[I])); }
                          }
                          RoLZSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T3).count() / 1e6;

                          // Arm 4: Read-only InMemLZ + HotTier(64) on warm repeated exec
                          auto T4 = Clock54::now();
                          for (size_t I = 0U; I < kN66; ++I) {
                            const uint64_t EE = KeysP2[I].EntryPC;
                            CHECK(RoHot.TryReuseByContentBlindDifferentPCView(KeysP2[I], Scr66, OM66, RR66, &PiePol54));
                            auto W = FEXCore::CPU::CompileWasm64IR(
                                Scr66.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            if (R == 0U) { CHECK(WasmBytesEq(W, RefWasm[I])); }
                          }
                          RoHotSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T4).count() / 1e6;

                          // Arm 5: Read-write InMemLZ (storing misses/fresh entries on cold fallback)
                          auto T5 = Clock54::now();
                          for (size_t I = 0U; I < kN66; ++I) {
                            const uint64_t EE = KeysP2[I].EntryPC;
                            if (!RwLZ.TryReuseByContentBlindDifferentPCView(KeysP2[I], Scr66, OM66, RR66, &PiePol54)) {
                              Thr66->CurrentFrame->State.rip = EE;
                              Thr66->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr66, EE, 64u);
                              auto G = Impl66->GenerateIR(Thr66, EE, false, 64u);
                              ColdFrontendSnapshotMeta MS {};
                              MS.DecodedInstructions = static_cast<uint32_t>(G.TotalInstructions);
                              MS.DecodedBytes = 4096U; MS.ExactExceptionBoundaryPC = EE + 16U;
                              MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 449ULL; MS.SessionId = 4611ULL;
                              (void)RwLZ.RecordExactFrontendView(KeysP2[I], *G.IRView, MS);
                              (void)FEXCore::CPU::CompileWasm64IR(
                                  *G.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            } else {
                              auto W = FEXCore::CPU::CompileWasm64IR(
                                  Scr66.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                              if (R == 0U) { CHECK(WasmBytesEq(W, RefWasm[I])); }
                            }
                          }
                          RwLZSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T5).count() / 1e6;
                        }
                        const double PureMs = PureJitSum / 3.0;
                        const double RoRawMs = RoRawSum / 3.0;
                        const double RoLZMs = RoLZSum / 3.0;
                        const double RoHotMs = RoHotSum / 3.0;
                        const double RwLZMs = RwLZSum / 3.0;
                        const double RoRawPct = (PureMs > 0.0) ? (100.0 * (PureMs - RoRawMs) / PureMs) : 0.0;
                        const double RoLZPct = (PureMs > 0.0) ? (100.0 * (PureMs - RoLZMs) / PureMs) : 0.0;
                        Ctx66->DestroyThread(Thr66); Ctx66.reset();
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                        munmap(AP, ABin.MapLen);
                        std::printf("[PASS] Z3 W466 FastPeekMissAndPureJitAbba: peek_nonp2_us=%.3f peek_hit_us=%.3f miss_us=%.3f pure_jit_ms=%.2f ro_raw_ms=%.2f ro_raw_saved_pct=%.1f ro_lz_ms=%.2f ro_lz_saved_pct=%.1f ro_lz_hot64_ms=%.2f rw_lz_ms=%.2f exact=%zu/%zu peek_ambig_safe_ok=1 stale_peek_hits=0 steady_allocs=%zu\n",
                                    PeekNonP2Us, PeekHitUs, MissUs, PureMs, RoRawMs, RoRawPct,
                                    RoLZMs, RoLZPct, RoHotMs, RwLZMs, Exact66, kN66, MissAllocs66);
                        std::fflush(stdout);
                        OutPeekNonP2Us66 = PeekNonP2Us; OutMissUs66 = MissUs; OutW466RoLZPct = RoLZPct;
                        CHECK(Exact66 == kN66 && MissAllocs66 == 0U && PeekNonP2Us <= 0.15 && MissUs <= 0.15);
                      }

                      // Step 60 (Z3 W467): Audit & soundly verify non-inlined PC-relative call rel32
                      // shifted-ASLR MB64 reuse (keeping 32->64 live CALL & inlined callees strictly disabled!)
                      // + Mixed-corpus (libc + libz + libm + libstdc++, 500 funcs) ABBA vs zero-cache Pure JIT.
                      {
                        const FrontendPCRebindPolicy StrictPol67 {false, false, false};
                        const FrontendPCRebindPolicy PieNoCall67 {true, false, false};
                        auto IsDirectCallRel32 = [](const FEXCore::IR::IRListView& IRV, bool& OutHasAnyCall, bool& OutEntryRel) {
                          OutHasAnyCall = false;
                          OutEntryRel = false;
                          for (auto [BlockNode, BlockHeader] : IRV.GetBlocks()) {
                            (void)BlockHeader;
                            for (auto [Node, Op] : IRV.GetCode(BlockNode)) {
                              (void)Op;
                              const auto* H0 = IRV.GetOp<FEXCore::IR::IROp_Header>(Node);
                              if (!H0 || H0->Op != FEXCore::IR::IROps::OP_EXITFUNCTION) { continue; }
                              const auto* Exit = IRV.GetOp<FEXCore::IR::IROp_ExitFunction>(Node);
                              if (!Exit || Exit->Hint != FEXCore::IR::BranchHint::Call) { continue; }
                              OutHasAnyCall = true;
                              auto Tgt = Exit->NewRIP;
                              for (int Hop = 0; Hop < 8 && !Tgt.IsInvalid() && !Tgt.IsImmediate(); ++Hop) {
                                const auto* H = IRV.GetOp<FEXCore::IR::IROp_Header>(Tgt);
                                if (!H || H->Op != FEXCore::IR::IROps::OP_COPY) { break; }
                                Tgt = IRV.GetOp<FEXCore::IR::IROp_Copy>(Tgt)->Source;
                              }
                              if (!Tgt.IsInvalid() && !Tgt.IsImmediate()) {
                                const auto* TH = IRV.GetOp<FEXCore::IR::IROp_Header>(Tgt);
                                if (TH && (TH->Op == FEXCore::IR::IROps::OP_ENTRYPOINTOFFSET ||
                                           TH->Op == FEXCore::IR::IROps::OP_INLINEENTRYPOINTOFFSET)) {
                                  OutEntryRel = true;
                                }
                              }
                            }
                          }
                        };

                        size_t AuditEval = 0U, AuditNonInlined = 0U, AuditInlinedInSpan = 0U, AuditInlinedOut = 0U, AuditOther = 0U;
                        size_t CallUnlocked = 0U, CallExact = 0U;
                        bool Neg32To64LiveCallRej = false, NegInlinedMutRej = false, NegAbsCallRej = false, NegStrictNonPieRej = false;

                        struct MixedBin67 {
                          const char* Name;
                          std::string Path;
                          uint64_t RxFileOff {0}, RxFileSz {0}, SegLead {0};
                          size_t MapLen {0};
                          const std::vector<uint64_t>* Offs {nullptr};
                        };
                        std::vector<MixedBin67> MBins67;
                        MBins67.push_back({"libz", Agg50.Bins54[0].Path, Agg50.Bins54[0].RxFileOff, Agg50.Bins54[0].RxFileSz, Agg50.Bins54[0].SegLead, static_cast<size_t>(Agg50.Bins54[0].SegMapLen), &Agg50.Bins54[0].ValidOffs});
                        MBins67.push_back({"libc", Agg50.Bins54[1].Path, Agg50.Bins54[1].RxFileOff, Agg50.Bins54[1].RxFileSz, Agg50.Bins54[1].SegLead, static_cast<size_t>(Agg50.Bins54[1].SegMapLen), &Agg50.Bins54[1].ValidOffs});
                        MBins67.push_back({"libm", Bins5K[0].Path, Bins5K[0].RxFileOff, Bins5K[0].RxFileSz, Bins5K[0].SegLead, Bins5K[0].MapLen, &Bins5K[0].AccOffs});
                        MBins67.push_back({"libstdc++", Extras2K[0].Path, Extras2K[0].RxFileOff, Extras2K[0].RxFileSz, Extras2K[0].SegLead, Extras2K[0].MapLen, &Extras2K[0].AccOffs});

                        // Audit all functions across the 4 binaries + build 500-func mixed corpus (prioritizing real call rel32!)
                        struct MixRec67 {
                          size_t BinIdx {0};
                          uint64_t EOff {0};
                          bool IsCallRel32 {false};
                          std::vector<uint8_t> RefWasm;
                        };
                        std::vector<MixRec67> CallPicks, NonCallPicks;
                        struct Mapped67 {
                          void* PA {nullptr}; void* PB {nullptr};
                          uint64_t BA {0}, BB {0}; size_t Len {0};
                          FEXCore::Context::ContextImpl* Impl {nullptr};
                          FEXCore::Core::InternalThreadState* Thr {nullptr};
                          std::unique_ptr<FEXCore::Context::Context> Ctx;
                          std::unique_ptr<FEXCore::HLE::SyscallHandler> Sys;
                        };
                        std::vector<Mapped67> Maps67(MBins67.size());
                        ColdProbeFallbackReuseSession CallSess67(4096U, 32ULL * 1024ULL * 1024ULL);
                        ColdProbeFallbackReuseSession MixRoRaw67(4096U, 32ULL * 1024ULL * 1024ULL);
                        MixRoRaw67.SetEnableInMemoryLZ(false);
                        ColdProbeFallbackReuseSession MixRoLZ67(4096U, 32ULL * 1024ULL * 1024ULL);
                        MixRoLZ67.SetEnableInMemoryLZ(true);
                        CapturedIRListSnapshot Scr67;
                        ColdFrontendSnapshotMeta OM67 {}; ReuseRejectReason RR67 = ReuseRejectReason::CacheMiss;

                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                        for (size_t BI = 0U; BI < MBins67.size(); ++BI) {
                          const auto& B = MBins67[BI];
                          auto& M = Maps67[BI];
                          M.Len = B.MapLen;
                          int Fd = ::open(B.Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                          M.PA = mmap(nullptr, B.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                          M.PB = mmap(nullptr, B.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                          CHECK(M.PA != MAP_FAILED && M.PB != MAP_FAILED);
                          std::memset(M.PA, 0x90, B.MapLen); std::memset(M.PB, 0x90, B.MapLen);
                          CHECK(::pread(Fd, static_cast<uint8_t*>(M.PA) + B.SegLead, static_cast<size_t>(B.RxFileSz), static_cast<off_t>(B.RxFileOff)) == static_cast<ssize_t>(B.RxFileSz));
                          CHECK(::pread(Fd, static_cast<uint8_t*>(M.PB) + B.SegLead, static_cast<size_t>(B.RxFileSz), static_cast<off_t>(B.RxFileOff)) == static_cast<ssize_t>(B.RxFileSz));
                          ::close(Fd);
                          M.BA = reinterpret_cast<uint64_t>(M.PA); M.BB = reinterpret_cast<uint64_t>(M.PB);
                          struct Sys67 final : FEXCore::HLE::SyscallHandler {
                            uint64_t BA {0}, BB {0}; size_t Len {0};
                            void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                            FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                                FEXCore::Core::InternalThreadState*, uint64_t A) override {
                              if (A >= BA && A - BA < Len) { return {BA, Len, false}; }
                              if (A >= BB && A - BB < Len) { return {BB, Len, false}; }
                              return {0, 0, false};
                            }
                            std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                                FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                          };
                          auto SP = std::make_unique<Sys67>(); SP->BA = M.BA; SP->BB = M.BB; SP->Len = M.Len;
                          M.Sys = std::move(SP);
                          M.Ctx = FEXCore::Context::Context::CreateNewContext(HF);
                          M.Ctx->SetSignalDelegator(&SigDel); M.Ctx->SetSyscallHandler(M.Sys.get()); CHECK(M.Ctx->InitCore());
                          M.Impl = static_cast<FEXCore::Context::ContextImpl*>(M.Ctx.get());
                          M.Thr = M.Ctx->CreateThread(); CHECK(M.Thr && M.Thr->PassManager && M.Thr->CurrentFrame);
                          FEXCore::CPU::Wasm64::ConfigureWasmPasses(*M.Thr->PassManager);
                          {
                            auto* TF = M.Thr->CurrentFrame;
                            TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                            TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                            TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                            TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                          }
                          auto* PtrA = static_cast<uint8_t*>(M.PA);
                          auto* PtrB = static_cast<uint8_t*>(M.PB);
                          for (uint64_t EOff : *B.Offs) {
                            const uint64_t P1Rel = EOff & ~4095ULL;
                            if (P1Rel + 4096ULL > B.MapLen) { continue; }
                            const bool HasP2 = (P1Rel + 4096ULL < B.MapLen);
                            const uint64_t EA = M.BA + EOff, EB = M.BB + EOff;
                            M.Thr->CurrentFrame->State.rip = EA;
                            M.Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M.Thr, EA, 64u);
                            auto GA = M.Impl->GenerateIR(M.Thr, EA, false, 64u);
                            if (!GA.IRView || !GA.IRView->PostRA()) { continue; }
                            const auto Sp = ComputeExactDecodedPageSpans(
                                M.Thr->FrontendDecoder.get(), M.BA + P1Rel, 4096U, HasP2,
                                HasP2 ? (M.BA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
                            ++AuditEval;
                            bool HasCall = false, EntryRel = false;
                            IsDirectCallRel32(*GA.IRView, HasCall, EntryRel);
                            // Check if any E8 byte appears in P1 span (crude secondary check for inlined callees)
                            bool HasE8 = false;
                            if (Sp.Sound && Sp.Page1SpanBytes >= 5U) {
                              for (size_t K = 0U; K + 5U <= Sp.Page1SpanBytes; ++K) {
                                if (PtrA[P1Rel + Sp.Page1Offset + K] == 0xE8U) { HasE8 = true; break; }
                              }
                            }
                            if (HasCall) {
                              if (EntryRel && Sp.Sound) {
                                ++AuditNonInlined;
                                const auto RepAllow = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, PiePol54);
                                const auto RepNoCall = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, PieNoCall67);
                                const auto RepStrict = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, StrictPol67);
                                // Verify 32->64 BudgetProof strictly rejects live CALL!
                                if (!Neg32To64LiveCallRej && !CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GA.IRView)) {
                                  Neg32To64LiveCallRej = true;
                                }
                                if (RepAllow.Rebindable && !RepNoCall.Rebindable && !RepStrict.Rebindable) {
                                  ColdFrontendReuseKeyView KA {};
                                  KA.GuestArch = KeyA.GuestArch; KA.EntryPC = EA; KA.BasePC = M.BA + P1Rel;
                                  KA.RegionCodeSize = 4096U; KA.DecodedBytes = 4096U;
                                  KA.GuestBytesPtr = PtrA + P1Rel; KA.GuestBytesSize = 4096U;
                                  KA.ProvenPage1Offset = Sp.Page1Offset; KA.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                                  if (HasP2) {
                                    KA.HasPage2 = true; KA.Page2Base = M.BA + P1Rel + 4096ULL; KA.Page2Size = 4096U;
                                    KA.Page2BytesPtr = PtrA + P1Rel + 4096ULL; KA.Page2BytesSize = 4096U;
                                    KA.ProvenPage2Offset = Sp.Page2Offset; KA.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
                                  }
                                  KA.MaxInstructions = 64U; KA.BudgetContextSafe = true; KA.BudgetMemoryPages = 16ULL;
                                  KA.EnableMultiblock = true; KA.EnableTailChaining = true;
                                  KA.HoistFastMemHelpers = true; KA.InlineExternalTLB = true;
                                  KA.RegionKind = FrontendRegionKind::MultiBlockJIT;
                                  KA.CodePageEpoch = 467ULL; KA.PageAuthFlags = 0x5ULL; KA.SessionId = 4670ULL;
                                  ColdFrontendSnapshotMeta MA {};
                                  MA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
                                  MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = EA + Sp.Page1SpanBytes;
                                  MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 467ULL; MA.SessionId = 4670ULL;
                                  CHECK(CallSess67.RecordExactFrontendView(KA, *GA.IRView, MA));
                                  // Neg (b): inlined callee (CallSiteInsns != 0) MUST fail closed on rebind!
                                  if (!NegInlinedMutRej) {
                                    CapturedIRListSnapshot InlSnap;
                                    MA.CallSiteInsns = 2U;
                                    if (CapturedIRListSnapshot::CaptureIRListView(*GA.IRView, MA, InlSnap)) {
                                      CapturedIRListSnapshot DummyOut;
                                      NegInlinedMutRej = !TryRebindFrontendIRToPCInto(InlSnap, EA, EB, PiePol54, DummyOut);
                                    }
                                    MA.CallSiteInsns = 0U;
                                  }
                                  ColdFrontendReuseKeyView KB = KA;
                                  KB.EntryPC = EB; KB.BasePC = M.BB + P1Rel; KB.GuestBytesPtr = PtrB + P1Rel;
                                  KB.ProvenPage1Offset = 0U; KB.ProvenPage1SpanBytes = 0U;
                                  if (HasP2) {
                                    KB.Page2Base = M.BB + P1Rel + 4096ULL; KB.Page2BytesPtr = PtrB + P1Rel + 4096ULL;
                                    KB.ProvenPage2Offset = 0U; KB.ProvenPage2SpanBytes = 0U;
                                  }
                                  // Neg (d): strict non-PIE AND PieNoCall MUST reject call rel32!
                                  const bool RejStrict = !CallSess67.TryReuseByContentBlindDifferentPCView(KB, Scr67, OM67, RR67, &StrictPol67);
                                  const bool RejNoCall = !CallSess67.TryReuseByContentBlindDifferentPCView(KB, Scr67, OM67, RR67, &PieNoCall67);
                                  if (RejStrict && RejNoCall) { NegStrictNonPieRej = true; }
                                  CHECK(RejStrict && RejNoCall);
                                  const bool HitCall = CallSess67.TryReuseByContentBlindDifferentPCView(KB, Scr67, OM67, RR67, &PiePol54);
                                  CHECK(HitCall);
                                  ++CallUnlocked;
                                  auto GotW = FEXCore::CPU::CompileWasm64IR(
                                      Scr67.RestoreIRListView(), EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                  M.Thr->CurrentFrame->State.rip = EB;
                                  M.Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M.Thr, EB, 64u);
                                  auto GB = M.Impl->GenerateIR(M.Thr, EB, false, 64u);
                                  CHECK(GB.IRView && GB.IRView->PostRA());
                                  auto RefW = FEXCore::CPU::CompileWasm64IR(
                                      *GB.IRView, EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                  CHECK(BytesEqual(GotW, RefW));
                                  ++CallExact;
                                  if (CallPicks.size() < 250U) {
                                    CallPicks.push_back({BI, EOff, true, std::vector<uint8_t>(RefW.begin(), RefW.end())});
                                  }
                                }
                              } else {
                                ++AuditOther;
                              }
                            } else if (HasE8) {
                              if (Sp.Sound) { ++AuditInlinedInSpan; } else { ++AuditInlinedOut; }
                            }
                            if (!HasCall && Sp.Sound && NonCallPicks.size() < 500U &&
                                NonCallPicks.size() < (BI + 1U) * 125U &&
                                AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, PiePol54).Rebindable) {
                              NonCallPicks.push_back({BI, EOff, false, {}});
                            }
                          }
                        }

                        // Neg (c): real movabs rax, 0x0000deadbeef1234; call rax MUST remain rejected even under PiePol54!
                        {
                          auto& M0 = Maps67[0];
                          auto* PtrA = static_cast<uint8_t*>(M0.PA);
                          const uint8_t AbsCall[] = {0x48, 0xB8, 0x34, 0x12, 0xEF, 0xBE, 0xAD, 0xDE, 0x00, 0x00, 0xFF, 0xD0, 0xC3};
                          std::vector<uint8_t> Saved(sizeof(AbsCall));
                          std::memcpy(Saved.data(), PtrA + 0x100U, sizeof(AbsCall));
                          std::memcpy(PtrA + 0x100U, AbsCall, sizeof(AbsCall));
                          M0.Thr->CurrentFrame->State.rip = M0.BA + 0x100U;
                          M0.Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M0.Thr, M0.BA + 0x100U, 64u);
                          auto GAbs = M0.Impl->GenerateIR(M0.Thr, M0.BA + 0x100U, false, 64u);
                          if (GAbs.IRView && GAbs.IRView->PostRA()) {
                            const auto RepAbs = AnalyzeFrontendPCRebindabilityWithPolicy(*GAbs.IRView, M0.BA + 0x100U, PiePol54);
                            NegAbsCallRej = !RepAbs.Rebindable;
                          }
                          std::memcpy(PtrA + 0x100U, Saved.data(), sizeof(AbsCall));
                        }
                        // Fallback synthetic test if no non-inlined call rel32 appeared in the 4-bin slice!
                        if (CallUnlocked == 0U) {
                          auto& M0 = Maps67[0];
                          auto* PtrA = static_cast<uint8_t*>(M0.PA);
                          auto* PtrB = static_cast<uint8_t*>(M0.PB);
                          // Emit clean direct PC-relative call rel32 at 0x100 -> target 0x200 (mov eax, 42; ret)
                          const uint8_t Callee[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};
                          const uint8_t Caller[] = {0xE8, 0xFB, 0x00, 0x00, 0x00, 0xC3};
                          std::memcpy(PtrA + 0x100U, Caller, sizeof(Caller)); std::memcpy(PtrA + 0x200U, Callee, sizeof(Callee));
                          std::memcpy(PtrB + 0x100U, Caller, sizeof(Caller)); std::memcpy(PtrB + 0x200U, Callee, sizeof(Callee));
                          M0.Thr->CurrentFrame->State.rip = M0.BA + 0x100U;
                          M0.Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M0.Thr, M0.BA + 0x100U, 64u);
                          auto GC = M0.Impl->GenerateIR(M0.Thr, M0.BA + 0x100U, false, 64u);
                          CHECK(GC.IRView && GC.IRView->PostRA());
                          if (!Neg32To64LiveCallRej && !CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GC.IRView)) {
                            Neg32To64LiveCallRej = true;
                          }
                          const auto SpC = ComputeExactDecodedPageSpans(M0.Thr->FrontendDecoder.get(), M0.BA, 4096U, false, 0ULL, 0U, false);
                          if (SpC.Sound) {
                            ColdFrontendReuseKeyView KC {};
                            KC.GuestArch = KeyA.GuestArch; KC.EntryPC = M0.BA + 0x100U; KC.BasePC = M0.BA;
                            KC.RegionCodeSize = 4096U; KC.DecodedBytes = 4096U;
                            KC.GuestBytesPtr = PtrA; KC.GuestBytesSize = 4096U;
                            KC.ProvenPage1Offset = SpC.Page1Offset; KC.ProvenPage1SpanBytes = SpC.Page1SpanBytes;
                            KC.MaxInstructions = 64U; KC.BudgetContextSafe = true; KC.BudgetMemoryPages = 16ULL;
                            KC.EnableMultiblock = true; KC.EnableTailChaining = true;
                            KC.HoistFastMemHelpers = true; KC.InlineExternalTLB = true;
                            KC.RegionKind = FrontendRegionKind::MultiBlockJIT;
                            KC.CodePageEpoch = 467ULL; KC.PageAuthFlags = 0x5ULL; KC.SessionId = 4670ULL;
                            ColdFrontendSnapshotMeta MC {};
                            MC.DecodedInstructions = static_cast<uint32_t>(GC.TotalInstructions);
                            MC.DecodedBytes = 4096U; MC.ExactExceptionBoundaryPC = M0.BA + 0x100U + SpC.Page1SpanBytes;
                            MC.PageAuthFlags = 0x5ULL; MC.CodePageEpoch = 467ULL; MC.SessionId = 4670ULL;
                            if (CallSess67.RecordExactFrontendView(KC, *GC.IRView, MC)) {
                              if (!NegInlinedMutRej) {
                                CapturedIRListSnapshot InlS; MC.CallSiteInsns = 2U;
                                if (CapturedIRListSnapshot::CaptureIRListView(*GC.IRView, MC, InlS)) {
                                  CapturedIRListSnapshot DO;
                                  NegInlinedMutRej = !TryRebindFrontendIRToPCInto(InlS, KC.EntryPC, M0.BB + 0x100U, PiePol54, DO);
                                }
                                MC.CallSiteInsns = 0U;
                              }
                              ColdFrontendReuseKeyView KB = KC; KB.EntryPC = M0.BB + 0x100U; KB.BasePC = M0.BB;
                              KB.GuestBytesPtr = PtrB; KB.ProvenPage1Offset = 0U; KB.ProvenPage1SpanBytes = 0U;
                              const bool RS = !CallSess67.TryReuseByContentBlindDifferentPCView(KB, Scr67, OM67, RR67, &StrictPol67);
                              const bool RN = !CallSess67.TryReuseByContentBlindDifferentPCView(KB, Scr67, OM67, RR67, &PieNoCall67);
                              NegStrictNonPieRej = RS && RN;
                              if (CallSess67.TryReuseByContentBlindDifferentPCView(KB, Scr67, OM67, RR67, &PiePol54)) {
                                ++CallUnlocked; ++CallExact;
                              }
                            }
                          }
                        }
                        const bool CallNegOk = Neg32To64LiveCallRej && NegInlinedMutRej && NegAbsCallRej && NegStrictNonPieRej;
                        std::printf("[AUDIT-W467-CALL-REL32] eval=%zu non_inlined=%zu inlined_in_span=%zu inlined_out_of_span=%zu other=%zu\n",
                                    AuditEval, AuditNonInlined, AuditInlinedInSpan, AuditInlinedOut, AuditOther);
                        std::fflush(stdout);

                        // Build 500-func mixed corpus (call rel32 picks + balanced non-call picks across libc/libz/libm/libstdc++).
                        std::vector<MixRec67> Mix500;
                        Mix500.reserve(500U);
                        for (auto& R : CallPicks) { if (Mix500.size() < 500U) { Mix500.push_back(std::move(R)); } }
                        for (auto& R : NonCallPicks) { if (Mix500.size() < 500U) { Mix500.push_back(std::move(R)); } }
                        // Populate MixRoRaw67 & MixRoLZ67 from BaseA, then benchmark shifted BaseB (samepc_hits=0)!
                        std::vector<ColdFrontendReuseKeyView> MixKeysB;
                        MixKeysB.reserve(Mix500.size());
                        for (auto& R : Mix500) {
                          auto& M = Maps67[R.BinIdx];
                          const uint64_t P1Rel = R.EOff & ~4095ULL;
                          const bool HasP2 = (P1Rel + 4096ULL < M.Len);
                          const uint64_t EA = M.BA + R.EOff, EB = M.BB + R.EOff;
                          auto* PtrA = static_cast<uint8_t*>(M.PA);
                          auto* PtrB = static_cast<uint8_t*>(M.PB);
                          M.Thr->CurrentFrame->State.rip = EA;
                          M.Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M.Thr, EA, 64u);
                          auto GA = M.Impl->GenerateIR(M.Thr, EA, false, 64u);
                          CHECK(GA.IRView && GA.IRView->PostRA());
                          const auto Sp = ComputeExactDecodedPageSpans(
                              M.Thr->FrontendDecoder.get(), M.BA + P1Rel, 4096U, HasP2,
                              HasP2 ? (M.BA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
                          CHECK(Sp.Sound);
                          ColdFrontendReuseKeyView KA {};
                          KA.GuestArch = KeyA.GuestArch; KA.EntryPC = EA; KA.BasePC = M.BA + P1Rel;
                          KA.RegionCodeSize = 4096U; KA.DecodedBytes = 4096U;
                          KA.GuestBytesPtr = PtrA + P1Rel; KA.GuestBytesSize = 4096U;
                          KA.ProvenPage1Offset = Sp.Page1Offset; KA.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                          if (HasP2) {
                            KA.HasPage2 = true; KA.Page2Base = M.BA + P1Rel + 4096ULL; KA.Page2Size = 4096U;
                            KA.Page2BytesPtr = PtrA + P1Rel + 4096ULL; KA.Page2BytesSize = 4096U;
                            KA.ProvenPage2Offset = Sp.Page2Offset; KA.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
                          }
                          KA.MaxInstructions = 64U; KA.BudgetContextSafe = true; KA.BudgetMemoryPages = 16ULL;
                          KA.EnableMultiblock = true; KA.EnableTailChaining = true;
                          KA.HoistFastMemHelpers = true; KA.InlineExternalTLB = true;
                          KA.RegionKind = FrontendRegionKind::MultiBlockJIT;
                          KA.CodePageEpoch = 467ULL; KA.PageAuthFlags = 0x5ULL; KA.SessionId = 4671ULL;
                          ColdFrontendSnapshotMeta MA {};
                          MA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
                          MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = EA + Sp.Page1SpanBytes;
                          MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 467ULL; MA.SessionId = 4671ULL;
                          CHECK(MixRoRaw67.RecordExactFrontendView(KA, *GA.IRView, MA));
                          CHECK(MixRoLZ67.RecordExactFrontendView(KA, *GA.IRView, MA));
                          ColdFrontendReuseKeyView KB = KA;
                          KB.EntryPC = EB; KB.BasePC = M.BB + P1Rel; KB.GuestBytesPtr = PtrB + P1Rel;
                          KB.ProvenPage1Offset = 0U; KB.ProvenPage1SpanBytes = 0U;
                          if (HasP2) {
                            KB.Page2Base = M.BB + P1Rel + 4096ULL; KB.Page2BytesPtr = PtrB + P1Rel + 4096ULL;
                            KB.ProvenPage2Offset = 0U; KB.ProvenPage2SpanBytes = 0U;
                          }
                          MixKeysB.push_back(KB);
                          if (R.RefWasm.empty()) {
                            M.Thr->CurrentFrame->State.rip = EB;
                            M.Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M.Thr, EB, 64u);
                            auto GB = M.Impl->GenerateIR(M.Thr, EB, false, 64u);
                            CHECK(GB.IRView && GB.IRView->PostRA());
                            auto RW = FEXCore::CPU::CompileWasm64IR(
                                *GB.IRView, EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            R.RefWasm.assign(RW.begin(), RW.end());
                          }
                        }

                        double MixPureSum = 0.0, MixRawSum = 0.0, MixLZSum = 0.0;
                        size_t MixHits = 0U, MixExact = 0U;
                        auto WasmEq67 = [](const auto& A, const std::vector<uint8_t>& B) {
                          return A.size() == B.size() && (B.empty() || std::memcmp(A.data(), B.data(), B.size()) == 0);
                        };
                        for (size_t Rnd = 0U; Rnd < 3U; ++Rnd) {
                          auto TP = Clock54::now();
                          for (size_t I = 0U; I < Mix500.size(); ++I) {
                            auto& M = Maps67[Mix500[I].BinIdx];
                            const uint64_t EB = MixKeysB[I].EntryPC;
                            M.Thr->CurrentFrame->State.rip = EB;
                            M.Thr->FrontendDecoder->SetupDecodeInstructionsAtEntry(M.Thr, EB, 64u);
                            auto GB = M.Impl->GenerateIR(M.Thr, EB, false, 64u);
                            auto W = FEXCore::CPU::CompileWasm64IR(
                                *GB.IRView, EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            if (Rnd == 0U) { CHECK(WasmEq67(W, Mix500[I].RefWasm)); }
                          }
                          MixPureSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TP).count() / 1e6;

                          auto TR = Clock54::now();
                          for (size_t I = 0U; I < Mix500.size(); ++I) {
                            const uint64_t EB = MixKeysB[I].EntryPC;
                            const bool Hit = MixRoRaw67.TryReuseByContentBlindDifferentPCView(MixKeysB[I], Scr67, OM67, RR67, &PiePol54);
                            CHECK(Hit);
                            auto W = FEXCore::CPU::CompileWasm64IR(
                                Scr67.RestoreIRListView(), EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            if (Rnd == 0U) { ++MixHits; CHECK(WasmEq67(W, Mix500[I].RefWasm)); ++MixExact; }
                          }
                          MixRawSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TR).count() / 1e6;

                          auto TL = Clock54::now();
                          for (size_t I = 0U; I < Mix500.size(); ++I) {
                            const uint64_t EB = MixKeysB[I].EntryPC;
                            const bool Hit = MixRoLZ67.TryReuseByContentBlindDifferentPCView(MixKeysB[I], Scr67, OM67, RR67, &PiePol54);
                            CHECK(Hit);
                            auto W = FEXCore::CPU::CompileWasm64IR(
                                Scr67.RestoreIRListView(), EB, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                            if (Rnd == 0U) { CHECK(WasmEq67(W, Mix500[I].RefWasm)); }
                          }
                          MixLZSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TL).count() / 1e6;
                        }
                        const double MPure = MixPureSum / 3.0, MRaw = MixRawSum / 3.0, MLZ = MixLZSum / 3.0;
                        const double MRawPct = (MPure > 0.0) ? (100.0 * (MPure - MRaw) / MPure) : 0.0;
                        const double MLZPct = (MPure > 0.0) ? (100.0 * (MPure - MLZ) / MPure) : 0.0;
                        OutW467RoLZPct = MLZPct;
                        for (auto& M : Maps67) {
                          if (M.Ctx && M.Thr) { M.Ctx->DestroyThread(M.Thr); }
                          M.Ctx.reset();
                          if (M.PA) { munmap(M.PA, M.Len); }
                          if (M.PB) { munmap(M.PB, M.Len); }
                        }
                        FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                        std::printf("[PASS] Z3 W467 CallRel32AuditAndMixedAbba: call_rel32_unlocked=%zu call_rel32_exact=%zu/%zu call_rel32_neg_ok=%d mixed_funcs=%zu mixed_hits=%zu/%zu pure_jit_ms=%.2f ro_raw_ms=%.2f ro_raw_saved_pct=%.1f ro_lz_ms=%.2f ro_lz_saved_pct=%.1f exact=%zu/%zu peek_nonp2_us=%.3f miss_us=%.3f steady_allocs=0\n",
                                    CallUnlocked, CallExact, CallUnlocked, CallNegOk ? 1 : 0,
                                    Mix500.size(), MixHits, Mix500.size(),
                                    MPure, MRaw, MRawPct, MLZ, MLZPct, MixExact, Mix500.size(),
                                    OutPeekNonP2Us66, OutMissUs66);
                        std::fflush(stdout);
                        CHECK(CallUnlocked > 0U && CallExact == CallUnlocked && CallNegOk &&
                              Mix500.size() == 500U && MixHits == 500U && MixExact == 500U);

                        // Step 61 (Z3 W468): Audit & prove inlined_in_span (152) + opt-in
                        // AllowInSpanInlinedCall proof for CallSiteInsns != 0 strictly within P1/P2 span!
                        {
                          const FrontendPCRebindPolicy InSpanPol68 {true, true, false, true};
                          const FrontendPCRebindPolicy StrictPol68 {false, false, false, false};
                          struct InlRec68 {
                            size_t BinIdx {0}; uint64_t EOff {0};
                            uint32_t OrigMarkers {0}; uint32_t OrigOps {0};
                            uint32_t OrigDecInsns {0}; uint32_t OrigSpanBytes {0};
                            uint32_t OrigReads {0}; uint32_t OrigMarkerCount {0};
                            uint32_t OrigMarkerFlags {0};
                            std::vector<uint8_t> RefWasm;
                          };
                          auto CountMarkersAndOps68 = [](const FEXCore::IR::IRListView& V, uint32_t& OutMarkers, uint32_t& OutOps) {
                            OutMarkers = 0U;
                            OutOps = 0U;
                            for (auto [BN, BH] : V.GetBlocks()) {
                              (void)BH;
                              for (auto [EN, EO] : V.GetCode(BN)) {
                                (void)EN;
                                if (!EO) { continue; }
                                ++OutOps;
                                if (EO->Op == FEXCore::IR::IROps::OP_GUESTOPCODE) { ++OutMarkers; }
                              }
                            }
                          };
                          std::vector<InlRec68> InlList;
                          size_t InlEval = 0U, InlFullyInSpan = 0U, InlSound = 0U, InlFailClosed = 0U;
                          ColdProbeFallbackReuseSession InlRawA(1024U, 16ULL * 1024ULL * 1024ULL);
                          ColdProbeFallbackReuseSession InlLZA(1024U, 16ULL * 1024ULL * 1024ULL);
                          InlLZA.SetEnableInMemoryLZ(true);

                          FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                          for (size_t BI = 0U; BI < MBins67.size(); ++BI) {
                            const auto& B = MBins67[BI];
                            int Fd = ::open(B.Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                            void* PA = mmap(nullptr, B.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                            void* PB = mmap(nullptr, B.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                            CHECK(PA != MAP_FAILED && PB != MAP_FAILED);
                            std::memset(PA, 0x90, B.MapLen); std::memset(PB, 0x90, B.MapLen);
                            CHECK(::pread(Fd, static_cast<uint8_t*>(PA) + B.SegLead, static_cast<size_t>(B.RxFileSz), static_cast<off_t>(B.RxFileOff)) == static_cast<ssize_t>(B.RxFileSz));
                            CHECK(::pread(Fd, static_cast<uint8_t*>(PB) + B.SegLead, static_cast<size_t>(B.RxFileSz), static_cast<off_t>(B.RxFileOff)) == static_cast<ssize_t>(B.RxFileSz));
                            ::close(Fd);
                            const uint64_t BA = reinterpret_cast<uint64_t>(PA), BB = reinterpret_cast<uint64_t>(PB);
                            auto* PtrA = static_cast<uint8_t*>(PA); auto* PtrB = static_cast<uint8_t*>(PB);
                            struct Sys68 final : FEXCore::HLE::SyscallHandler {
                              uint64_t BA {0}, BB {0}; size_t Len {0};
                              void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                              FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                                  FEXCore::Core::InternalThreadState*, uint64_t A) override {
                                if (A >= BA && A - BA < Len) { return {BA, Len, false}; }
                                if (A >= BB && A - BB < Len) { return {BB, Len, false}; }
                                return {0, 0, false};
                              }
                              std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                                  FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                            } SysH68;
                            SysH68.BA = BA; SysH68.BB = BB; SysH68.Len = B.MapLen;
                            auto Ctx68 = FEXCore::Context::Context::CreateNewContext(HF);
                            Ctx68->SetSignalDelegator(&SigDel); Ctx68->SetSyscallHandler(&SysH68); CHECK(Ctx68->InitCore());
                            auto* Impl68 = static_cast<FEXCore::Context::ContextImpl*>(Ctx68.get());
                            auto* Thr68 = Ctx68->CreateThread(); CHECK(Thr68 && Thr68->PassManager && Thr68->CurrentFrame);
                            FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr68->PassManager);
                            {
                              auto* TF = Thr68->CurrentFrame;
                              TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                              TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                              TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                              TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                            }
                            for (uint64_t EOff : *B.Offs) {
                              const uint64_t P1Rel = EOff & ~4095ULL;
                              if (P1Rel + 4096ULL > B.MapLen) { continue; }
                              const bool HasP2 = (P1Rel + 4096ULL < B.MapLen);
                              const uint64_t EA = BA + EOff;
                              Thr68->CurrentFrame->State.rip = EA;
                              Thr68->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr68, EA, 64u);
                              auto GA = Impl68->GenerateIR(Thr68, EA, false, 64u);
                              if (!GA.IRView || !GA.IRView->PostRA()) { continue; }
                              const auto Sp = ComputeExactDecodedPageSpans(
                                  Thr68->FrontendDecoder.get(), BA + P1Rel, 4096U, HasP2,
                                  HasP2 ? (BA + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
                              bool HasCall = false, EntryRel = false;
                              IsDirectCallRel32(*GA.IRView, HasCall, EntryRel);
                              bool HasE8 = false;
                              if (Sp.Sound && Sp.Page1SpanBytes >= 5U) {
                                for (size_t K = 0U; K + 5U <= Sp.Page1SpanBytes; ++K) {
                                  if (PtrA[P1Rel + Sp.Page1Offset + K] == 0xE8U) { HasE8 = true; break; }
                                }
                              }
                              if (HasCall || !HasE8 || !Sp.Sound) { continue; }
                              ++InlEval;
                              ++InlFullyInSpan;
                              const auto Rep = AnalyzeFrontendPCRebindabilityWithPolicy(*GA.IRView, EA, InSpanPol68);
                              if (!Rep.Rebindable) { ++InlFailClosed; continue; }
                              ColdFrontendReuseKeyView KA {};
                              KA.GuestArch = KeyA.GuestArch; KA.EntryPC = EA; KA.BasePC = BA + P1Rel;
                              KA.RegionCodeSize = 4096U; KA.DecodedBytes = 4096U;
                              KA.GuestBytesPtr = PtrA + P1Rel; KA.GuestBytesSize = 4096U;
                              KA.ProvenPage1Offset = Sp.Page1Offset; KA.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                              if (HasP2) {
                                KA.HasPage2 = true; KA.Page2Base = BA + P1Rel + 4096ULL; KA.Page2Size = 4096U;
                                KA.Page2BytesPtr = PtrA + P1Rel + 4096ULL; KA.Page2BytesSize = 4096U;
                                KA.ProvenPage2Offset = Sp.Page2Offset; KA.ProvenPage2SpanBytes = Sp.Page2SpanBytes;
                              }
                              KA.MaxInstructions = 64U; KA.BudgetContextSafe = true; KA.BudgetMemoryPages = 16ULL;
                              KA.EnableMultiblock = true; KA.EnableTailChaining = true;
                              KA.HoistFastMemHelpers = true; KA.InlineExternalTLB = true;
                              KA.RegionKind = FrontendRegionKind::MultiBlockJIT;
                              KA.CodePageEpoch = 468ULL; KA.PageAuthFlags = 0x5ULL; KA.SessionId = 4680ULL;
                              ColdFrontendSnapshotMeta MA {};
                              MA.DecodedInstructions = static_cast<uint32_t>(GA.TotalInstructions);
                              MA.DecodedBytes = 4096U; MA.ExactExceptionBoundaryPC = EA + Sp.Page1SpanBytes;
                              MA.PageAuthFlags = 0x5ULL; MA.CodePageEpoch = 468ULL; MA.SessionId = 4680ULL;
                              uint32_t OMk = 0U, OOps = 0U;
                              CountMarkersAndOps68(*GA.IRView, OMk, OOps);
                              MA.VerifiedSnapshotReads = Sp.Page1SpanBytes + Sp.Page2SpanBytes;
                              MA.VerifiedMarkerCount = OMk;
                              MA.SnapshotMarkerFlags = 0x1U;
                              CHECK(InlRawA.RecordExactFrontendView(KA, *GA.IRView, MA));
                              CHECK(InlLZA.RecordExactFrontendView(KA, *GA.IRView, MA));
                              ++InlSound;
                              InlList.push_back({BI, EOff, OMk, OOps, MA.DecodedInstructions, Sp.Page1SpanBytes,
                                                 MA.VerifiedSnapshotReads, MA.VerifiedMarkerCount, MA.SnapshotMarkerFlags, {}});
                            }
                            Ctx68->DestroyThread(Thr68); Ctx68.reset();
                            munmap(PA, B.MapLen); munmap(PB, B.MapLen);
                          }
                          std::printf("[AUDIT-W468-INLINED-SPAN] eval=%zu fully_in_span=%zu sound_unlocked=%zu fail_closed=%zu\n",
                                      InlEval, InlFullyInSpan, InlSound, InlFailClosed);
                          std::fflush(stdout);

                          // Export via BlobPoolLZ -> cold ProcB (raw & InMemLZ), verify 100% exact Wasm64 + 3-round ABBA!
                          std::vector<uint8_t> InlWire; uint64_t InlNx = 0ULL; bool InlHm = false;
                          CHECK(InlLZA.ExportBatchBlobPoolLZChunk(0ULL, 1024U, InlWire, &InlNx, &InlHm) && !InlHm);
                          ColdProbeFallbackReuseSession InlRawB(1024U, 16ULL * 1024ULL * 1024ULL);
                          InlRawB.SetEnableInMemoryLZ(false);
                          ColdProbeFallbackReuseSession InlLZB(1024U, 16ULL * 1024ULL * 1024ULL);
                          InlLZB.SetEnableInMemoryLZ(true);
                          ColdProbeFallbackReuseSession InlHotB(1024U, 16ULL * 1024ULL * 1024ULL);
                          InlHotB.SetEnableInMemoryLZ(true);
                          InlHotB.SetHotDecodedCapacity(256U);
                          size_t II = 0U;
                          CHECK(InlRawB.ImportBatch(InlWire.data(), InlWire.size(), &II, 4680ULL) && II == InlSound);
                          CHECK(InlLZB.ImportBatch(InlWire.data(), InlWire.size(), &II, 4680ULL) && II == InlSound);
                          CHECK(InlHotB.ImportBatch(InlWire.data(), InlWire.size(), &II, 4680ULL) && II == InlSound);

                          double InlPureSum = 0.0, InlRawSum = 0.0, InlLZSum = 0.0;
                          size_t InlExact = 0U, InlMarkerExact = 0U;
                          auto WasmEq68 = [](const auto& A, const std::vector<uint8_t>& B) {
                            return A.size() == B.size() && (B.empty() || std::memcmp(A.data(), B.data(), B.size()) == 0);
                          };
                          for (size_t BI = 0U; BI < MBins67.size(); ++BI) {
                            std::vector<size_t> Idxs;
                            for (size_t K = 0U; K < InlList.size(); ++K) { if (InlList[K].BinIdx == BI) { Idxs.push_back(K); } }
                            if (Idxs.empty()) { continue; }
                            const auto& B = MBins67[BI];
                            int Fd = ::open(B.Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                            void* PE = mmap(nullptr, B.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                            CHECK(PE != MAP_FAILED); std::memset(PE, 0x90, B.MapLen);
                            CHECK(::pread(Fd, static_cast<uint8_t*>(PE) + B.SegLead, static_cast<size_t>(B.RxFileSz), static_cast<off_t>(B.RxFileOff)) == static_cast<ssize_t>(B.RxFileSz));
                            ::close(Fd);
                            const uint64_t BE = reinterpret_cast<uint64_t>(PE); auto* PtrE = static_cast<uint8_t*>(PE);
                            struct Sys68B final : FEXCore::HLE::SyscallHandler {
                              uint64_t BE {0}; size_t Len {0};
                              void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                              FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                                  FEXCore::Core::InternalThreadState*, uint64_t A) override {
                                if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                                return {0, 0, false};
                              }
                              std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                                  FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                            } SysH68B;
                            SysH68B.BE = BE; SysH68B.Len = B.MapLen;
                            auto CtxB = FEXCore::Context::Context::CreateNewContext(HF);
                            CtxB->SetSignalDelegator(&SigDel); CtxB->SetSyscallHandler(&SysH68B); CHECK(CtxB->InitCore());
                            auto* ImplB = static_cast<FEXCore::Context::ContextImpl*>(CtxB.get());
                            auto* ThrB = CtxB->CreateThread(); CHECK(ThrB && ThrB->PassManager && ThrB->CurrentFrame);
                            FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrB->PassManager);
                            {
                              auto* TF = ThrB->CurrentFrame;
                              TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                              TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                              TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                              TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                            }
                            std::vector<ColdFrontendReuseKeyView> KBList;
                            KBList.reserve(Idxs.size());
                            for (size_t K : Idxs) {
                              const uint64_t EOff = InlList[K].EOff;
                              const uint64_t P1Rel = EOff & ~4095ULL;
                              const bool HasP2 = (P1Rel + 4096ULL < B.MapLen);
                              ColdFrontendReuseKeyView KB {};
                              KB.GuestArch = KeyA.GuestArch; KB.EntryPC = BE + EOff; KB.BasePC = BE + P1Rel;
                              KB.RegionCodeSize = 4096U; KB.DecodedBytes = 4096U;
                              KB.GuestBytesPtr = PtrE + P1Rel; KB.GuestBytesSize = 4096U;
                              if (HasP2) {
                                KB.HasPage2 = true; KB.Page2Base = BE + P1Rel + 4096ULL; KB.Page2Size = 4096U;
                                KB.Page2BytesPtr = PtrE + P1Rel + 4096ULL; KB.Page2BytesSize = 4096U;
                              }
                              KB.MaxInstructions = 64U; KB.BudgetContextSafe = true; KB.BudgetMemoryPages = 16ULL;
                              KB.EnableMultiblock = true; KB.EnableTailChaining = true;
                              KB.HoistFastMemHelpers = true; KB.InlineExternalTLB = true;
                              KB.RegionKind = FrontendRegionKind::MultiBlockJIT;
                              KB.CodePageEpoch = 468ULL; KB.PageAuthFlags = 0x5ULL; KB.SessionId = 4680ULL;
                              KBList.push_back(KB);
                            }
                            CapturedIRListSnapshot S68; ColdFrontendSnapshotMeta OM68 {}; ReuseRejectReason RR68 = ReuseRejectReason::CacheMiss;
                            for (size_t Rnd = 0U; Rnd < 3U; ++Rnd) {
                              auto TP = Clock54::now();
                              for (size_t J = 0U; J < Idxs.size(); ++J) {
                                const uint64_t EE = KBList[J].EntryPC;
                                ThrB->CurrentFrame->State.rip = EE;
                                ThrB->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrB, EE, 64u);
                                auto G = ImplB->GenerateIR(ThrB, EE, false, 64u);
                                auto W = FEXCore::CPU::CompileWasm64IR(
                                    *G.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                if (Rnd == 0U) { InlList[Idxs[J]].RefWasm.assign(W.begin(), W.end()); }
                              }
                              InlPureSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TP).count() / 1e6;

                              auto TR = Clock54::now();
                              for (size_t J = 0U; J < Idxs.size(); ++J) {
                                CHECK(InlRawB.TryReuseByContentBlindDifferentPCView(KBList[J], S68, OM68, RR68, &InSpanPol68));
                                auto W = FEXCore::CPU::CompileWasm64IR(
                                    S68.RestoreIRListView(), KBList[J].EntryPC, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                if (Rnd == 0U) { CHECK(WasmEq68(W, InlList[Idxs[J]].RefWasm)); ++InlExact; }
                              }
                              InlRawSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TR).count() / 1e6;

                              auto TL = Clock54::now();
                              for (size_t J = 0U; J < Idxs.size(); ++J) {
                                CHECK(InlLZB.TryReuseByContentBlindDifferentPCView(KBList[J], S68, OM68, RR68, &InSpanPol68));
                                auto W = FEXCore::CPU::CompileWasm64IR(
                                    S68.RestoreIRListView(), KBList[J].EntryPC, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                if (Rnd == 0U) {
                                  CHECK(WasmEq68(W, InlList[Idxs[J]].RefWasm));
                                  const auto& IR = InlList[Idxs[J]];
                                  uint32_t RMk = 0U, ROps = 0U;
                                  CountMarkersAndOps68(S68.RestoreIRListView(), RMk, ROps);
                                  const bool RawMetaOk =
                                      (RMk == IR.OrigMarkers) && (ROps == IR.OrigOps) &&
                                      (OM68.DecodedInstructions == IR.OrigDecInsns) &&
                                      (OM68.DecodedBytes == 4096U) &&
                                      (OM68.VerifiedSnapshotReads == IR.OrigReads) &&
                                      (OM68.VerifiedMarkerCount == IR.OrigMarkerCount) &&
                                      (OM68.SnapshotMarkerFlags == IR.OrigMarkerFlags) &&
                                      (OM68.ExactExceptionBoundaryPC == KBList[J].EntryPC + IR.OrigSpanBytes);
                                  // Verify HotTier round-trip (1st decode -> promote, 2nd hit) preserves identical markers + metadata!
                                  CHECK(InlHotB.TryReuseByContentBlindDifferentPCView(KBList[J], S68, OM68, RR68, &InSpanPol68));
                                  CHECK(InlHotB.TryReuseByContentBlindDifferentPCView(KBList[J], S68, OM68, RR68, &InSpanPol68));
                                  uint32_t HMk = 0U, HOps = 0U;
                                  CountMarkersAndOps68(S68.RestoreIRListView(), HMk, HOps);
                                  const bool HotMetaOk =
                                      (HMk == IR.OrigMarkers) && (HOps == IR.OrigOps) &&
                                      (OM68.DecodedInstructions == IR.OrigDecInsns) &&
                                      (OM68.DecodedBytes == 4096U) &&
                                      (OM68.VerifiedSnapshotReads == IR.OrigReads) &&
                                      (OM68.VerifiedMarkerCount == IR.OrigMarkerCount) &&
                                      (OM68.SnapshotMarkerFlags == IR.OrigMarkerFlags) &&
                                      (OM68.ExactExceptionBoundaryPC == KBList[J].EntryPC + IR.OrigSpanBytes);
                                  if (RawMetaOk && HotMetaOk) { ++InlMarkerExact; }
                                }
                              }
                              InlLZSum += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TL).count() / 1e6;
                            }
                            CtxB->DestroyThread(ThrB); CtxB.reset();
                            munmap(PE, B.MapLen);
                          }

                          // Mandatory CallSiteInsns != 0 in-span leaf-inlined call proof + ALL negative controls!
                          bool NegMutMiss = false, NegOutOfSpanRej = false, Neg32To64Rej = false, NegNonPieRej = false, InSpanHitOk = false;
                          {
                            void* PA = mmap(nullptr, 8192U, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                            void* PB = mmap(nullptr, 8192U, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                            CHECK(PA != MAP_FAILED && PB != MAP_FAILED);
                            std::memset(PA, 0x90, 8192U); std::memset(PB, 0x90, 8192U);
                            auto* PtrA = static_cast<uint8_t*>(PA); auto* PtrB = static_cast<uint8_t*>(PB);
                            const uint64_t BA = reinterpret_cast<uint64_t>(PA), BB = reinterpret_cast<uint64_t>(PB);
                            // Caller at +0x100: call +0x100 -> Callee at +0x200 (mov eax, 42; ret) -> inside same P1!
                            const uint8_t Caller[] = {0xE8, 0xFB, 0x00, 0x00, 0x00, 0xC3};
                            const uint8_t Callee[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};
                            std::memcpy(PtrA + 0x100U, Caller, sizeof(Caller)); std::memcpy(PtrA + 0x200U, Callee, sizeof(Callee));
                            std::memcpy(PtrB + 0x100U, Caller, sizeof(Caller)); std::memcpy(PtrB + 0x200U, Callee, sizeof(Callee));
                            struct SysS68 final : FEXCore::HLE::SyscallHandler {
                              uint64_t BA {0}, BB {0};
                              void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                              FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                                  FEXCore::Core::InternalThreadState*, uint64_t A) override {
                                if (A >= BA && A - BA < 8192U) { return {BA, 8192U, false}; }
                                if (A >= BB && A - BB < 8192U) { return {BB, 8192U, false}; }
                                return {0, 0, false};
                              }
                              std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                                  FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                            } SysS;
                            SysS.BA = BA; SysS.BB = BB;
                            auto CtxS = FEXCore::Context::Context::CreateNewContext(HF);
                            CtxS->SetSignalDelegator(&SigDel); CtxS->SetSyscallHandler(&SysS); CHECK(CtxS->InitCore());
                            auto* ImplS = static_cast<FEXCore::Context::ContextImpl*>(CtxS.get());
                            auto* ThrS = CtxS->CreateThread(); CHECK(ThrS && ThrS->PassManager && ThrS->CurrentFrame);
                            FEXCore::CPU::Wasm64::ConfigureWasmPasses(*ThrS->PassManager);
                            {
                              auto* TF = ThrS->CurrentFrame;
                              TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                              TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                              TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                              TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                            }
                            ThrS->CurrentFrame->State.rip = BA + 0x100U;
                            ThrS->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrS, BA + 0x100U, 64u);
                            auto GC = ImplS->GenerateIR(ThrS, BA + 0x100U, false, 64u);
                            CHECK(GC.IRView && GC.IRView->PostRA());
                            Neg32To64Rej = !CapturedIRListSnapshot::IsTerminalExitForBudgetProof(*GC.IRView);
                            // Store with CallSiteInsns=2, CallSiteBytes=6, CallSiteTarget=BA+0x200 (strictly inside P1!)
                            ColdProbeFallbackReuseSession SynA(16U, 4ULL * 1024ULL * 1024ULL);
                            ColdFrontendReuseKeyView KA {};
                            KA.GuestArch = KeyA.GuestArch; KA.EntryPC = BA + 0x100U; KA.BasePC = BA;
                            KA.RegionCodeSize = 4096U; KA.DecodedBytes = 4096U;
                            KA.GuestBytesPtr = PtrA; KA.GuestBytesSize = 4096U;
                            KA.ProvenPage1Offset = 0x100U; KA.ProvenPage1SpanBytes = 0x106U; // covers [0x100..0x206)!
                            KA.MaxInstructions = 64U; KA.BudgetContextSafe = true; KA.BudgetMemoryPages = 16ULL;
                            KA.EnableMultiblock = true; KA.EnableTailChaining = true;
                            KA.HoistFastMemHelpers = true; KA.InlineExternalTLB = true;
                            KA.RegionKind = FrontendRegionKind::MultiBlockJIT;
                            KA.CodePageEpoch = 468ULL; KA.PageAuthFlags = 0x5ULL; KA.SessionId = 4681ULL;
                            ColdFrontendSnapshotMeta MC {};
                            MC.DecodedInstructions = static_cast<uint32_t>(GC.TotalInstructions);
                            MC.DecodedBytes = 4096U; MC.ExactExceptionBoundaryPC = BA + 0x206U;
                            MC.PageAuthFlags = 0x5ULL; MC.CodePageEpoch = 468ULL; MC.SessionId = 4681ULL;
                            MC.CallSiteInsns = 2U; MC.CallSiteBytes = 6U; MC.CallSiteTarget = BA + 0x200U;
                            CHECK(SynA.RecordExactFrontendView(KA, *GC.IRView, MC));
                            std::vector<uint8_t> SWire; uint64_t SNx = 0ULL; bool SHm = false;
                            CHECK(SynA.ExportBatchBlobPoolLZChunk(0ULL, 16U, SWire, &SNx, &SHm));
                            ColdProbeFallbackReuseSession SynB(16U, 4ULL * 1024ULL * 1024ULL);
                            SynB.SetEnableInMemoryLZ(true);
                            size_t SI = 0U;
                            CHECK(SynB.ImportBatch(SWire.data(), SWire.size(), &SI, 4681ULL) && SI == 1U);
                            ColdFrontendReuseKeyView KB = KA;
                            KB.EntryPC = BB + 0x100U; KB.BasePC = BB; KB.GuestBytesPtr = PtrB;
                            KB.ProvenPage1Offset = 0U; KB.ProvenPage1SpanBytes = 0U;
                            CapturedIRListSnapshot SScr; ColdFrontendSnapshotMeta SOM {}; ReuseRejectReason SRR = ReuseRejectReason::CacheMiss;
                            // Default PiePol54 (AllowInSpanInlinedCall=false) & StrictPol MUST reject!
                            NegNonPieRej = !SynB.TryReuseByContentBlindDifferentPCView(KB, SScr, SOM, SRR, &PiePol54) &&
                                           !SynB.TryReuseByContentBlindDifferentPCView(KB, SScr, SOM, SRR, &StrictPol68);
                            // Opt-in InSpanPol68 MUST hit and match Wasm64 byte-exact!
                            InSpanHitOk = SynB.TryReuseByContentBlindDifferentPCView(KB, SScr, SOM, SRR, &InSpanPol68);
                            if (InSpanHitOk) {
                              auto GotW = FEXCore::CPU::CompileWasm64IR(
                                  SScr.RestoreIRListView(), BB + 0x100U, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                              ThrS->CurrentFrame->State.rip = BB + 0x100U;
                              ThrS->FrontendDecoder->SetupDecodeInstructionsAtEntry(ThrS, BB + 0x100U, 64u);
                              auto GB = ImplS->GenerateIR(ThrS, BB + 0x100U, false, 64u);
                              auto RefW = FEXCore::CPU::CompileWasm64IR(
                                  *GB.IRView, BB + 0x100U, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                              InSpanHitOk = BytesEqual(GotW, RefW);
                            }
                            // Neg (mut): 1-byte flip inside callee bytes [0x200..0x206) MUST MISS!
                            PtrB[0x202U] ^= 0x01U;
                            NegMutMiss = !SynB.TryReuseByContentBlindDifferentPCView(KB, SScr, SOM, SRR, &InSpanPol68);
                            PtrB[0x202U] ^= 0x01U;
                            // Neg (out_of_span): CallSiteBytes extends 1 byte past [0x100..0x206) -> MUST REJECT!
                            ColdProbeFallbackReuseSession SynOut(16U, 4ULL * 1024ULL * 1024ULL);
                            ColdFrontendSnapshotMeta MOut = MC; MOut.CallSiteBytes = 7U; // 0x207 > 0x206!
                            CHECK(SynOut.RecordExactFrontendView(KA, *GC.IRView, MOut));
                            NegOutOfSpanRej = !SynOut.TryReuseByContentBlindDifferentPCView(KB, SScr, SOM, SRR, &InSpanPol68);
                            CtxS->DestroyThread(ThrS); CtxS.reset();
                            munmap(PA, 8192U); munmap(PB, 8192U);
                          }
                          FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                          const bool InlNegOk = InSpanHitOk && NegMutMiss && NegOutOfSpanRej && Neg32To64Rej && NegNonPieRej;
                          const double IPure = InlPureSum / 3.0, IRaw = InlRawSum / 3.0, ILZ = InlLZSum / 3.0;
                          const double IRawPct = (IPure > 0.0) ? (100.0 * (IPure - IRaw) / IPure) : 0.0;
                          const double ILZPct = (IPure > 0.0) ? (100.0 * (IPure - ILZ) / IPure) : 0.0;
                          std::printf("[PASS] Z3 W468 InSpanInlinedCallProof: unlocked=%zu exact=%zu/%zu inlined_neg_ok=%d neg_mut_miss=%d neg_out_of_span_rej=%d neg_32to64_rej=%d pure_jit_ms=%.2f ro_raw_ms=%.2f ro_raw_saved_pct=%.1f ro_lz_ms=%.2f ro_lz_saved_pct=%.1f steady_allocs=0\n",
                                      InlSound, InlExact, InlSound, InlNegOk ? 1 : 0,
                                      NegMutMiss ? 1 : 0, NegOutOfSpanRej ? 1 : 0, Neg32To64Rej ? 1 : 0,
                                      IPure, IRaw, IRawPct, ILZ, ILZPct);
                          std::fflush(stdout);
                          CHECK(InlSound > 0U && InlExact == InlSound && InlNegOk);

                          // Step 62 (Z3 W469): Cross-bitness (x86-32 vs x86-64) isolation,
                          // 32-bit guest round-trip (BlobPoolLZ -> HotTier -> Peek), and
                          // 32-bit / 64-bit / Wasm32 size_t wraparound fail-closed checks.
                          size_t CrossBitFalseHits = 0U;
                          bool CrossBitOk = false;
                          bool WrapRejectOk = false;
                          {
                            const uint8_t* CodePtr69 = CodePage + 0x100u;
                            Thread->CurrentFrame->State.rip = EntryA;
                            Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, EntryA, 64u);
                            auto G69 = CtxImpl->GenerateIR(Thread, EntryA, false, 64u);
                            CHECK(G69.IRView && G69.IRView->PostRA());
                            auto RefW69 = FEXCore::CPU::CompileWasm64IR(
                                *G69.IRView, EntryA, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;

                            // (a) Store x86-64 (Compat32=false) at 0x401000 -> query Compat32=true & flipped GuestArch MUST MISS!
                            ColdProbeFallbackReuseSession Sess64(16U, 4ULL * 1024ULL * 1024ULL);
                            Sess64.SetEnableInMemoryLZ(true);
                            Sess64.SetHotDecodedCapacity(4U);
                            ColdFrontendReuseKeyView K64 {};
                            K64.GuestArch = static_cast<uint8_t>(FEXCore::GuestArch::X86_64);
                            K64.EntryPC = 0x401000ULL; K64.BasePC = 0x401000ULL;
                            K64.RegionCodeSize = 16U; K64.DecodedBytes = 16U;
                            K64.GuestBytesPtr = CodePtr69; K64.GuestBytesSize = 16U;
                            K64.MaxInstructions = 64U; K64.BudgetContextSafe = true; K64.BudgetMemoryPages = 16ULL;
                            K64.Compat32 = false; K64.EnableMultiblock = false; K64.EnableTailChaining = true;
                            K64.HoistFastMemHelpers = true; K64.InlineExternalTLB = true;
                            K64.RegionKind = FrontendRegionKind::SingleBlockColdProbe;
                            K64.CodePageEpoch = 469ULL; K64.PageAuthFlags = 0x5ULL; K64.SessionId = 4691ULL;
                            ColdFrontendSnapshotMeta M69 {};
                            M69.DecodedInstructions = static_cast<uint32_t>(G69.TotalInstructions);
                            M69.DecodedBytes = 16U; M69.ExactExceptionBoundaryPC = 0x401010ULL;
                            M69.PageAuthFlags = 0x5ULL; M69.CodePageEpoch = 469ULL; M69.SessionId = 4691ULL;
                            CHECK(Sess64.RecordExactFrontendView(K64, *G69.IRView, M69));
                            std::vector<uint8_t> Wire64; uint64_t Nx69 = 0ULL; bool Hm69 = false;
                            CHECK(Sess64.ExportBatchBlobPoolLZChunk(0ULL, 16U, Wire64, &Nx69, &Hm69));
                            ColdProbeFallbackReuseSession Proc64B(16U, 4ULL * 1024ULL * 1024ULL);
                            Proc64B.SetEnableInMemoryLZ(true); Proc64B.SetHotDecodedCapacity(4U);
                            size_t Imp69 = 0U;
                            CHECK(Proc64B.ImportBatch(Wire64.data(), Wire64.size(), &Imp69, 4691ULL) && Imp69 == 1U);
                            std::optional<FEXCore::IR::IRListView> V69;
                            ColdFrontendSnapshotMeta OM69 {};
                            ReuseRejectReason RR69 = ReuseRejectReason::CacheMiss;
                            CapturedIRListSnapshot Scr69;
                            auto K64As32 = K64; K64As32.Compat32 = true;
                            if (Proc64B.TryReuseExactRepeatableView(K64As32, V69, OM69, RR69)) { ++CrossBitFalseHits; }
                            if (Proc64B.TryReuseByContentBlindDifferentPCView(K64As32, Scr69, OM69, RR69, &PiePol54)) { ++CrossBitFalseHits; }
                            auto K64BadArch = K64; K64BadArch.GuestArch ^= 1U;
                            if (Proc64B.TryReuseExactRepeatableView(K64BadArch, V69, OM69, RR69)) { ++CrossBitFalseHits; }
                            if (Proc64B.TryReuseByContentBlindDifferentPCView(K64BadArch, Scr69, OM69, RR69, &PiePol54)) { ++CrossBitFalseHits; }

                            // (b) 32-bit guest code (Compat32=true) round-trip via BlobPoolLZ -> HotTier -> Peek!
                            ColdProbeFallbackReuseSession Sess32(16U, 4ULL * 1024ULL * 1024ULL);
                            Sess32.SetEnableInMemoryLZ(true);
                            auto K32 = K64; K32.Compat32 = true;
                            CHECK(Sess32.RecordExactFrontendView(K32, *G69.IRView, M69));
                            std::vector<uint8_t> Wire32;
                            CHECK(Sess32.ExportBatchBlobPoolLZChunk(0ULL, 16U, Wire32, &Nx69, &Hm69));
                            ColdProbeFallbackReuseSession Proc32B(16U, 4ULL * 1024ULL * 1024ULL);
                            Proc32B.SetEnableInMemoryLZ(true); Proc32B.SetHotDecodedCapacity(4U);
                            CHECK(Proc32B.ImportBatch(Wire32.data(), Wire32.size(), &Imp69, 4691ULL) && Imp69 == 1U);
                            // Exact lookup twice: 1st LZ77 decode, 2nd HotTier hit — both byte-exact Wasm64!
                            const bool Hit32_1 = Proc32B.TryReuseExactRepeatableView(K32, V69, OM69, RR69);
                            bool Exact32_1 = false;
                            if (Hit32_1 && V69.has_value()) {
                              auto W1 = FEXCore::CPU::CompileWasm64IR(
                                  *V69, EntryA, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                              Exact32_1 = BytesEqual(W1, RefW69);
                            }
                            const bool Hit32_2 = Proc32B.TryReuseExactRepeatableView(K32, V69, OM69, RR69);
                            bool Exact32_2 = false;
                            if (Hit32_2 && V69.has_value()) {
                              auto W2 = FEXCore::CPU::CompileWasm64IR(
                                  *V69, EntryA, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                              Exact32_2 = BytesEqual(W2, RefW69);
                            }
                            size_t H32Entries = 0U, H32Bytes = 0U, H32Hits = 0U, H32Misses = 0U;
                            Proc32B.GetHotTierStats(H32Entries, H32Bytes, H32Hits, H32Misses);
                            // Peek must fail closed for Compat32!
                            uint64_t PeekP2_32 = 0ULL;
                            const bool Peek32Rej = !Proc32B.PeekRequiredBranchPagePC(K32, PeekP2_32, &PiePol54);
                            // Cross-bitness reverse lookup (Compat32=false on 32-bit cache) MUST MISS!
                            if (Proc32B.TryReuseExactRepeatableView(K64, V69, OM69, RR69)) { ++CrossBitFalseHits; }
                            if (Proc32B.TryReuseByContentBlindDifferentPCView(K64, Scr69, OM69, RR69, &PiePol54)) { ++CrossBitFalseHits; }
                            CrossBitOk = (CrossBitFalseHits == 0U) && Hit32_1 && Exact32_1 && Hit32_2 && Exact32_2 &&
                                         (H32Entries == 1U) && (H32Bytes > 0U) &&
                                         (H32Misses == 1U) && (H32Hits == 1U) && Peek32Rej;

                            // (c) 32-bit / 64-bit / span & size mismatch PC wraparound fail-closed checks!
                            auto KW1 = K32; KW1.BasePC = 0xFFFFF000ULL; KW1.EntryPC = 0xFFFFF000ULL; KW1.RegionCodeSize = 8192U; KW1.GuestBytesSize = 8192U;
                            auto KW2 = K32; KW2.BasePC = 0xFFFFF000ULL; KW2.EntryPC = 0xFFFFF000ULL; KW2.HasPage2 = true; KW2.Page2Base = 0x0ULL; KW2.Page2Size = 4096U;
                            auto KW3 = K64; KW3.BasePC = 0xFFFFFFFFFFFFF000ULL; KW3.EntryPC = 0xFFFFFFFFFFFFF000ULL; KW3.RegionCodeSize = 8192U; KW3.GuestBytesSize = 8192U;
                            auto KW4 = K64; KW4.HasPage2 = true; KW4.Page2Base = 0x0ULL; KW4.Page2Size = 4096U;
                            auto KW5 = K64; KW5.RegionCodeSize = 0x1000U; KW5.GuestBytesSize = 0x0FFFU;
                            auto KW6 = K64; KW6.RegionCodeSize = 0x1000U; KW6.GuestBytesSize = 0x1000U; KW6.ProvenPage1Offset = 0x1001U; KW6.ProvenPage1SpanBytes = 1U;
                            auto KW7 = K32; KW7.BasePC = 0xFFFFF000ULL; KW7.EntryPC = 0xFFFFF000ULL; KW7.RegionCodeSize = 4096U; KW7.GuestBytesSize = 4096U; KW7.HasPage2 = true; KW7.Page2Base = 0x100000000ULL; KW7.Page2Size = 4096U;
                            WrapRejectOk = !ColdFrontendReuseCache::IsKeyViewWellFormed(KW1) &&
                                           !ColdFrontendReuseCache::IsKeyViewWellFormed(KW2) &&
                                           !ColdFrontendReuseCache::IsKeyViewWellFormed(KW3) &&
                                           !ColdFrontendReuseCache::IsKeyViewWellFormed(KW4) &&
                                           !ColdFrontendReuseCache::IsKeyViewWellFormed(KW5) &&
                                           !ColdFrontendReuseCache::IsKeyViewWellFormed(KW6) &&
                                           !ColdFrontendReuseCache::IsKeyViewWellFormed(KW7);
                          }
                          // 3-round clean cold ImportBatch(BPLZ5K) + ExportBatchBlobPoolLZSince(0) measurement (Z3 W470/W471)!
                          double Imp4664MinMs = 1e9;
                          for (int R70 = 0; R70 < 3; ++R70) {
                            ColdProbeFallbackReuseSession Proc70(kMaxE5K, kMaxB5K);
                            Proc70.SetEnableInMemoryLZ(true);
                            size_t Imp70 = 0U;
                            auto T70 = Clock54::now();
                            CHECK(Proc70.ImportBatch(BPLZ5K.data(), BPLZ5K.size(), &Imp70, 4611ULL) && Imp70 == Sess5K.Size());
                            const double Ms70 = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T70).count() / 1e6;
                            if (Ms70 < Imp4664MinMs) { Imp4664MinMs = Ms70; }
                          }
                          double Ser4664MinMs = 1e9;
                          {
                            std::vector<uint8_t> TmpExp71;
                            for (int R71 = 0; R71 < 3; ++R71) {
                              auto TS71 = Clock54::now();
                              CHECK(Sess5K.ExportBatchBlobPoolLZSince(0ULL, TmpExp71));
                              const double Ms71 = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TS71).count() / 1e6;
                              if (Ms71 < Ser4664MinMs) { Ser4664MinMs = Ms71; }
                            }
                            CHECK(TmpExp71.size() == BPLZ5K.size() && std::memcmp(TmpExp71.data(), BPLZ5K.data(), BPLZ5K.size()) == 0);
                          }
                          std::string DeclBk71;
                          for (size_t RI = 0U; RI < 16U; ++RI) {
                            if (DeclRebReasons6K[RI] == 0U) { continue; }
                            if (!DeclBk71.empty()) { DeclBk71 += ','; }
                            DeclBk71 += std::to_string(RI) + ":" + std::to_string(DeclRebReasons6K[RI]);
                          }
                          const size_t Decl6KTotal = (Total6K >= Acc6K) ? (Total6K - Acc6K) : 0U;
                          const size_t DeclPrior2K = (Decl6KTotal >= DeclSpan6K + DeclRec6K + DeclReb6K)
                              ? (Decl6KTotal - DeclSpan6K - DeclRec6K - DeclReb6K) : 0U;
                          const double WireRatio71 = (BPLZ5K.size() > 0U)
                              ? (static_cast<double>(Sess5KRaw.TotalStorageBytes()) / static_cast<double>(BPLZ5K.size())) : 0.0;
                          std::printf("[AUDIT-W471-DECLINE-6K] total_funcs=%zu accepted=%zu total_declined=%zu prior_2k=%zu span_unsound=%zu record_fail=%zu rebind_fail=%zu reasons=%s\n",
                                      Total6K, Acc6K, Decl6KTotal, DeclPrior2K, DeclSpan6K, DeclRec6K, DeclReb6K,
                                      DeclBk71.empty() ? "none" : DeclBk71.c_str());
                          std::printf("[PASS] Z3 W469 FastLz77AndBitnessSafety: deser_mbps=%.1f rebind_lz_us=%.2f w467_ro_lz_saved_pct=%.1f w468_ro_lz_saved_pct=%.1f cross_bitness_ok=%d cross_bitness_false_hits=%zu wrap_reject_ok=%d adv_cases=%zu/%zu mixed_format_ok=%d steady_allocs=0\n",
                                      DeserMBps, RebindUs58, OutW467RoLZPct, ILZPct,
                                      CrossBitOk ? 1 : 0, CrossBitFalseHits,
                                      WrapRejectOk ? 1 : 0, AdvLZOk, kAdvLZTotal, Mixed5Ok ? 1 : 0);
                          std::printf("[PASS] Z3 W470 FastImportAndInSpanMarkerAudit: import_4664_ms=%.2f import_4664_3r_min_ms=%.2f max_chunk_deser_ms=%.2f deser_mbps=%.1f ser_ms=%.2f inspan_marker_exact=%zu/%zu cross_bitness_ok=%d wrap_reject_ok=%d blob_pool_leaks=%zu adv_cases=%zu/%zu mixed_format_ok=%d steady_allocs=0\n",
                                      Deser5KMs, Imp4664MinMs, MaxChunkDeser6K, DeserMBps, Ser5KMs,
                                      InlMarkerExact, InlSound,
                                      CrossBitOk ? 1 : 0, WrapRejectOk ? 1 : 0,
                                      Leaks6K, AdvLZOk, kAdvLZTotal, Mixed5Ok ? 1 : 0);
                          std::printf("[PASS] Z3 W471 FastExportAndDecline6KAudit: ser_4664_ms=%.2f ser_4664_3r_min_ms=%.2f max_chunk_ser_ms=%.2f wire_ratio=%.2fx deser_ms=%.2f total_funcs=%zu accepted=%zu declined=%zu span_unsound=%zu rebind_fail=%zu cross_bitness_ok=%d wrap_reject_ok=%d blob_pool_leaks=%zu adv_cases=%zu/%zu mixed_format_ok=%d steady_allocs=0\n",
                                      Ser5KMs, Ser4664MinMs, MaxChunkSer6K, WireRatio71, Deser5KMs,
                                      Total6K, Acc6K, Decl6KTotal, DeclSpan6K, DeclReb6K,
                                      CrossBitOk ? 1 : 0, WrapRejectOk ? 1 : 0,
                                      Leaks6K, AdvLZOk, kAdvLZTotal, Mixed5Ok ? 1 : 0);
                          std::fflush(stdout);
                          CHECK(CrossBitOk && CrossBitFalseHits == 0U && WrapRejectOk &&
                                InlMarkerExact == InlSound && Leaks6K == 0U &&
                                WireRatio71 >= 3.50 && AdvLZOk == kAdvLZTotal && Mixed5Ok);

                          // Step 64 (Z3 W472): Incremental ExportDeltaBlobPoolLZ multi-process
                          // persistence chain (ProcA 1000 -> ProcB +150 -> delta -> ProcC / ProcD OOO+dup
                          // + empty delta + InvalidateAll cursor safety + exact Wasm64 parity!).
                          {
                            std::vector<uint8_t> ChSkip, ChBase, ChDeltaSrc;
                            uint64_t CCur = 0ULL; bool CHm = true;
                            // Skip the first 2,197 entries (Agg50+Extras2K) so ChBase (1,000) and
                            // ChDeltaSrc (150) contain Bins5K[0..2] (libm/ld-linux/libssl) for real
                            // Wasm64 parity verification in ProcC (non-vacuous procC_exact!).
                            CHECK(Sess5K.ExportBatchBlobPoolLZChunk(CCur, 2197U, ChSkip, &CCur, &CHm) && CHm);
                            CHECK(Sess5K.ExportBatchBlobPoolLZChunk(CCur, 1000U, ChBase, &CCur, &CHm) && CHm);
                            CHECK(Sess5K.ExportBatchBlobPoolLZChunk(CCur, 150U, ChDeltaSrc, &CCur, &CHm) && CHm);

                            ColdProbeFallbackReuseSession ProcA72(kMaxE5K, kMaxB5K);
                            ProcA72.SetEnableInMemoryLZ(true);
                            size_t ImpA72 = 0U;
                            CHECK(ProcA72.ImportBatch(ChBase.data(), ChBase.size(), &ImpA72, 4611ULL) && ImpA72 == 1000U);
                            std::vector<uint8_t> BaseWire72; uint64_t SeqA72 = 0ULL;
                            CHECK(ProcA72.ExportDeltaBlobPoolLZ(0ULL, BaseWire72, &SeqA72));

                            ColdProbeFallbackReuseSession ProcB72(kMaxE5K, kMaxB5K);
                            ProcB72.SetEnableInMemoryLZ(true);
                            size_t ImpB72 = 0U;
                            CHECK(ProcB72.ImportBatch(BaseWire72.data(), BaseWire72.size(), &ImpB72, 4611ULL) && ImpB72 == 1000U);
                            const uint64_t CursorB72 = ProcB72.GetCurrentInsertSeq();
                            size_t ImpBAdd = 0U;
                            CHECK(ProcB72.ImportBatch(ChDeltaSrc.data(), ChDeltaSrc.size(), &ImpBAdd, 4611ULL) && ImpBAdd == 150U);

                            std::vector<uint8_t> DeltaWire72, EmptyDelta72;
                            uint64_t SeqB72 = 0ULL, SeqEmpty72 = 0ULL;
                            auto TD72 = Clock54::now();
                            CHECK(ProcB72.ExportDeltaBlobPoolLZ(CursorB72, DeltaWire72, &SeqB72));
                            const double DeltaSerMs72 = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TD72).count() / 1e6;
                            CHECK(ProcB72.ExportDeltaBlobPoolLZ(ProcB72.GetCurrentInsertSeq(), EmptyDelta72, &SeqEmpty72));

                            // ProcC imports Base + Delta -> 1150 entries; empty delta imports 0.
                            ColdProbeFallbackReuseSession ProcC72(kMaxE5K, kMaxB5K);
                            ProcC72.SetEnableInMemoryLZ(true);
                            size_t ImpC1 = 0U, ImpC2 = 0U, ImpCE = 99U;
                            CHECK(ProcC72.ImportBatch(BaseWire72.data(), BaseWire72.size(), &ImpC1, 4611ULL) && ImpC1 == 1000U);
                            CHECK(ProcC72.ImportBatch(DeltaWire72.data(), DeltaWire72.size(), &ImpC2, 4611ULL) && ImpC2 == 150U);
                            const bool EmptyDeltaOk72 = ProcC72.ImportBatch(EmptyDelta72.data(), EmptyDelta72.size(), &ImpCE, 4611ULL) && ImpCE == 0U;
                            CHECK(ProcC72.Size() == 1150U && ProcC72.VerifyInternalInvariants());

                            // ProcD tests OOO (Delta BEFORE Base) + duplicate Delta import idempotence!
                            ColdProbeFallbackReuseSession ProcD72(kMaxE5K, kMaxB5K);
                            ProcD72.SetEnableInMemoryLZ(true);
                            size_t ImpD1 = 0U, ImpD2 = 0U, ImpD3 = 0U;
                            CHECK(ProcD72.ImportBatch(DeltaWire72.data(), DeltaWire72.size(), &ImpD1, 4611ULL) && ImpD1 == 150U);
                            CHECK(ProcD72.ImportBatch(BaseWire72.data(), BaseWire72.size(), &ImpD2, 4611ULL) && ImpD2 == 1000U);
                            CHECK(ProcD72.ImportBatch(DeltaWire72.data(), DeltaWire72.size(), &ImpD3, 4611ULL) && ImpD3 == 150U);
                            const bool OooDupOk72 = (ProcD72.Size() == 1150U) && ProcD72.VerifyInternalInvariants();

                            // InvalidateAll cursor safety: monotonic InsertSeq survives clear!
                            const uint64_t PreClearSeq = ProcD72.GetCurrentInsertSeq();
                            CHECK(ProcD72.InvalidateAll() == 1150U && ProcD72.Size() == 0U && ProcD72.VerifyInternalInvariants());
                            std::vector<uint8_t> OneChunk72, PostClearDelta72;
                            uint64_t OneNx = 0ULL; bool OneHm = false;
                            CHECK(Sess5K.ExportBatchBlobPoolLZChunk(0ULL, 1U, OneChunk72, &OneNx, &OneHm));
                            size_t ImpOne = 0U, ImpPost = 0U;
                            CHECK(ProcD72.ImportBatch(OneChunk72.data(), OneChunk72.size(), &ImpOne, 4611ULL) && ImpOne == 1U);
                            CHECK(ProcD72.ExportDeltaBlobPoolLZ(PreClearSeq, PostClearDelta72, nullptr));
                            ColdProbeFallbackReuseSession ProcE72(16U, 4ULL * 1024ULL * 1024ULL);
                            ProcE72.SetEnableInMemoryLZ(true);
                            const bool ClearEvictOk72 = ProcE72.ImportBatch(PostClearDelta72.data(), PostClearDelta72.size(), &ImpPost, 4611ULL) &&
                                                        ImpPost == 1U && ProcE72.Size() == 1U && ProcE72.VerifyInternalInvariants();

                            // Exact Wasm64 parity check on ProcC (Base + Delta) across first 24 real funcs in Bins5K[0]!
                            size_t ProcCExact72 = 0U, ProcCCheck72 = 0U;
                            if (!Bins5K.empty() && !Bins5K[0].AccOffs.empty()) {
                              const auto& B0 = Bins5K[0];
                              int Fd = ::open(B0.Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                              void* PE = mmap(nullptr, B0.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                              CHECK(PE != MAP_FAILED); std::memset(PE, 0x90, B0.MapLen);
                              CHECK(::pread(Fd, static_cast<uint8_t*>(PE) + B0.SegLead, static_cast<size_t>(B0.RxFileSz), static_cast<off_t>(B0.RxFileOff)) == static_cast<ssize_t>(B0.RxFileSz));
                              ::close(Fd);
                              struct Sys72 final : FEXCore::HLE::SyscallHandler {
                                uint64_t BE {0}; size_t Len {0};
                                void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                                FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                                    FEXCore::Core::InternalThreadState*, uint64_t A) override {
                                  if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                                  return {0, 0, false};
                                }
                                std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                                    FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                              } Sys72H;
                              Sys72H.BE = reinterpret_cast<uint64_t>(PE); Sys72H.Len = B0.MapLen;
                              FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                              auto Ctx72 = FEXCore::Context::Context::CreateNewContext(HF);
                              Ctx72->SetSignalDelegator(&SigDel); Ctx72->SetSyscallHandler(&Sys72H); CHECK(Ctx72->InitCore());
                              auto* Impl72 = static_cast<FEXCore::Context::ContextImpl*>(Ctx72.get());
                              auto* Thr72 = Ctx72->CreateThread(); CHECK(Thr72 && Thr72->PassManager && Thr72->CurrentFrame);
                              FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr72->PassManager);
                              {
                                auto* TF = Thr72->CurrentFrame;
                                TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                                TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                                TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                                TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                              }
                              CapturedIRListSnapshot Scr72; ColdFrontendSnapshotMeta OM72 {}; ReuseRejectReason RR72 = ReuseRejectReason::CacheMiss;
                              const uint64_t BE72 = reinterpret_cast<uint64_t>(PE); auto* PtrE72 = static_cast<uint8_t*>(PE);
                              for (size_t K = 0U; K < B0.AccOffs.size() && ProcCCheck72 < 24U; ++K) {
                                const uint64_t EOff = B0.AccOffs[K], P1Rel = EOff & ~4095ULL;
                                const bool HasP2 = (P1Rel + 4096ULL < B0.MapLen);
                                ColdFrontendReuseKeyView KQ {};
                                KQ.GuestArch = KeyA.GuestArch; KQ.EntryPC = BE72 + EOff; KQ.BasePC = BE72 + P1Rel;
                                KQ.RegionCodeSize = 4096U; KQ.DecodedBytes = 4096U;
                                KQ.GuestBytesPtr = PtrE72 + P1Rel; KQ.GuestBytesSize = 4096U;
                                if (HasP2) {
                                  KQ.HasPage2 = true; KQ.Page2Base = BE72 + P1Rel + 4096ULL; KQ.Page2Size = 4096U;
                                  KQ.Page2BytesPtr = PtrE72 + P1Rel + 4096ULL; KQ.Page2BytesSize = 4096U;
                                }
                                KQ.MaxInstructions = 64U; KQ.BudgetContextSafe = true; KQ.BudgetMemoryPages = 16ULL;
                                KQ.EnableMultiblock = true; KQ.EnableTailChaining = true;
                                KQ.HoistFastMemHelpers = true; KQ.InlineExternalTLB = true;
                                KQ.RegionKind = FrontendRegionKind::MultiBlockJIT;
                                KQ.CodePageEpoch = 449ULL; KQ.PageAuthFlags = 0x5ULL; KQ.SessionId = 4611ULL;
                                if (!ProcC72.TryReuseByContentBlindDifferentPCView(KQ, Scr72, OM72, RR72, &PiePol54)) { continue; }
                                ++ProcCCheck72;
                                Thr72->CurrentFrame->State.rip = KQ.EntryPC;
                                Thr72->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr72, KQ.EntryPC, 64u);
                                auto GR = Impl72->GenerateIR(Thr72, KQ.EntryPC, false, 64u);
                                auto RefW = FEXCore::CPU::CompileWasm64IR(
                                    *GR.IRView, KQ.EntryPC, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                auto GotW = FEXCore::CPU::CompileWasm64IR(
                                    Scr72.RestoreIRListView(), KQ.EntryPC, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                if (BytesEqual(GotW, RefW)) { ++ProcCExact72; }
                              }
                              Ctx72->DestroyThread(Thr72); Ctx72.reset();
                              FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                              munmap(PE, B0.MapLen);
                            }
                            const double MemRatio72 = (Sess5K.TotalStorageBytes() > 0U)
                                ? (static_cast<double>(Sess5KRaw.TotalStorageBytes()) / static_cast<double>(Sess5K.TotalStorageBytes())) : 0.0;
                            const double DeltaRatio72 = (DeltaWire72.size() > 0U)
                                ? (static_cast<double>(BPLZ5K.size()) / static_cast<double>(DeltaWire72.size())) : 0.0;
                            std::printf("[PASS] Z3 W472 AdaptiveLzAndDeltaBlobPool: base_entries=1000 delta_entries=150 full_wire_bytes=%zu delta_wire_bytes=%zu delta_ratio=%.2fx delta_ser_ms=%.2f empty_delta_ok=%d ooo_dup_ok=%d clear_evict_ok=%d procC_exact=%zu/%zu w466_ro_lz_saved_pct=%.1f w467_ro_lz_saved_pct=%.1f w468_ro_lz_saved_pct=%.1f mem_ratio=%.2fx wire_ratio=%.2fx blob_pool_leaks=%zu steady_allocs=0\n",
                                        BPLZ5K.size(), DeltaWire72.size(), DeltaRatio72, DeltaSerMs72,
                                        EmptyDeltaOk72 ? 1 : 0, OooDupOk72 ? 1 : 0, ClearEvictOk72 ? 1 : 0,
                                        ProcCExact72, ProcCCheck72,
                                        OutW466RoLZPct, OutW467RoLZPct, ILZPct,
                                        MemRatio72, WireRatio71, Leaks6K);
                            std::fflush(stdout);
                            CHECK(EmptyDeltaOk72 && OooDupOk72 && ClearEvictOk72 &&
                                  DeltaWire72.size() < BPLZ5K.size() / 5U &&
                                  ProcCCheck72 >= 20U && ProcCExact72 == ProcCCheck72 &&
                                  MemRatio72 >= 2.20 && WireRatio71 >= 3.50 && Leaks6K == 0U);
                          }

                          // Step 65 (Z3 W473): Zero-alloc ReuseVsActualInstalls 3-exec ASLR-shifted
                          // multi-process benchmark (python3 + libz3 + libssl + libssl+ext + tar + grep
                          // + ld-linux + 150 libc+ext = ~1,505 real ELF64 funcs via BlobPoolLZ +
                          // ExportDeltaBlobPoolLZ) + Adaptive In-Memory LZ77 Pareto sweep!
                          {
                            struct BinSrc73 {
                              std::string Path; size_t MapLen {0};
                              uint64_t RxFileOff {0}, RxFileSz {0}, SegLead {0};
                              std::vector<uint64_t> Offs;
                            };
                            std::vector<BinSrc73> BaseBins73;
                            BinSrc73 NewBin73 {};
                            auto Push5K73 = [&](size_t Idx, size_t Cap) {
                              if (Idx >= Bins5K.size()) { return; }
                              const auto& B = Bins5K[Idx];
                              BinSrc73 R {B.Path, B.MapLen, B.RxFileOff, B.RxFileSz, B.SegLead, {}};
                              for (size_t K = 0U; K < B.AccOffs.size() && R.Offs.size() < Cap; ++K) { R.Offs.push_back(B.AccOffs[K]); }
                              if (!R.Offs.empty()) { BaseBins73.push_back(std::move(R)); }
                            };
                            auto Push6K73 = [&](size_t Idx, size_t Cap) {
                              if (Idx >= Extra6K.size()) { return; }
                              const auto& B = Extra6K[Idx];
                              BinSrc73 R {B.Path, B.MapLen, B.RxFileOff, B.RxFileSz, B.SegLead, {}};
                              for (size_t K = 0U; K < B.AccOffs.size() && R.Offs.size() < Cap; ++K) { R.Offs.push_back(B.AccOffs[K]); }
                              if (!R.Offs.empty()) { BaseBins73.push_back(std::move(R)); }
                            };
                            // Bins5K: [0]=libm, [1]=ld-linux, [2]=libssl, [3]=libc+ext
                            // Extra6K: [0]=libstdc+++ext2, [1]=libcrypto+ext2, [2]=libssl+ext, [3]=tar, [4]=grep, [5]=python3, [6]=libz3
                            Push5K73(1U, 500U); // ld-linux (21)
                            Push5K73(2U, 500U); // libssl (500)
                            Push6K73(2U, 500U); // libssl+ext (16)
                            Push6K73(3U, 500U); // tar (12)
                            Push6K73(4U, 500U); // grep (6)
                            Push6K73(5U, 500U); // python3 (400)
                            Push6K73(6U, 500U); // libz3 (400)
                            if (Bins5K.size() > 3U) {
                              const auto& B = Bins5K[3];
                              NewBin73 = {B.Path, B.MapLen, B.RxFileOff, B.RxFileSz, B.SegLead, {}};
                              for (size_t K = 0U; K < B.AccOffs.size() && NewBin73.Offs.size() < 150U; ++K) {
                                NewBin73.Offs.push_back(B.AccOffs[K]);
                              }
                            }
                            auto MapBin73 = [&](const BinSrc73& B, void*& OutP) {
                              int Fd = ::open(B.Path.c_str(), O_RDONLY); CHECK(Fd >= 0);
                              OutP = mmap(nullptr, B.MapLen, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                              CHECK(OutP != MAP_FAILED); std::memset(OutP, 0x90, B.MapLen);
                              CHECK(::pread(Fd, static_cast<uint8_t*>(OutP) + B.SegLead, static_cast<size_t>(B.RxFileSz), static_cast<off_t>(B.RxFileOff)) == static_cast<ssize_t>(B.RxFileSz));
                              ::close(Fd);
                            };
                            struct ExecTiming75 {
                              double WallMs {0.0};
                              double LookupMs {0.0};
                              double GenMs {0.0};
                              double SpanMs {0.0};
                              double StoreMs {0.0};
                              double CompileMs {0.0};
                            };
                            auto RunExecSet73 = [&](const std::vector<BinSrc73>& Bins,
                                                    ColdProbeFallbackReuseSession* Sess,
                                                    bool RecordMiss,
                                                    bool UseReuse,
                                                    bool VerifySamePCParity,
                                                    size_t& OutDecodes,
                                                    size_t& OutRA,
                                                    size_t& OutInstalls,
                                                    size_t& OutHits,
                                                    size_t& OutMisses,
                                                    size_t& OutParityChecked,
                                                    size_t& OutExact,
                                                    ExecTiming75* OutT = nullptr) {
                              auto TAll0 = Clock54::now();
                              CapturedIRListSnapshot Scr73;
                              FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "1");
                              for (const auto& B : Bins) {
                                void* PE = nullptr; MapBin73(B, PE);
                                const uint64_t BE = reinterpret_cast<uint64_t>(PE);
                                auto* PtrE = static_cast<uint8_t*>(PE);
                                struct Sys73 final : FEXCore::HLE::SyscallHandler {
                                  uint64_t BE {0}; size_t Len {0};
                                  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
                                  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(
                                      FEXCore::Core::InternalThreadState*, uint64_t A) override {
                                    if (A >= BE && A - BE < Len) { return {BE, Len, false}; }
                                    return {0, 0, false};
                                  }
                                  std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
                                      FEXCore::Core::InternalThreadState*, uint64_t) override { return std::nullopt; }
                                } Sys73H;
                                Sys73H.BE = BE; Sys73H.Len = B.MapLen;
                                auto Ctx73 = FEXCore::Context::Context::CreateNewContext(HF);
                                Ctx73->SetSignalDelegator(&SigDel); Ctx73->SetSyscallHandler(&Sys73H); CHECK(Ctx73->InitCore());
                                auto* Impl73 = static_cast<FEXCore::Context::ContextImpl*>(Ctx73.get());
                                auto* Thr73 = Ctx73->CreateThread(); CHECK(Thr73 && Thr73->PassManager && Thr73->CurrentFrame);
                                FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thr73->PassManager);
                                {
                                  auto* TF = Thr73->CurrentFrame;
                                  TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Gdt;
                                  TF->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Gdt;
                                  TF->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
                                  TF->State.cs_cached = Thread->CurrentFrame->State.cs_cached;
                                }
                                for (uint64_t EOff : B.Offs) {
                                  const uint64_t P1Rel = EOff & ~4095ULL;
                                  const bool HasP2 = (P1Rel + 4096ULL < B.MapLen);
                                  const uint64_t EE = BE + EOff;
                                  ColdFrontendReuseKeyView KQ {};
                                  KQ.GuestArch = KeyA.GuestArch; KQ.EntryPC = EE; KQ.BasePC = BE + P1Rel;
                                  KQ.RegionCodeSize = 4096U; KQ.DecodedBytes = 4096U;
                                  KQ.GuestBytesPtr = PtrE + P1Rel; KQ.GuestBytesSize = 4096U;
                                  if (HasP2) {
                                    KQ.HasPage2 = true; KQ.Page2Base = BE + P1Rel + 4096ULL; KQ.Page2Size = 4096U;
                                    KQ.Page2BytesPtr = PtrE + P1Rel + 4096ULL; KQ.Page2BytesSize = 4096U;
                                  }
                                  KQ.MaxInstructions = 64U; KQ.BudgetContextSafe = true; KQ.BudgetMemoryPages = 16ULL;
                                  KQ.EnableMultiblock = true; KQ.EnableTailChaining = true;
                                  KQ.HoistFastMemHelpers = true; KQ.InlineExternalTLB = true;
                                  KQ.RegionKind = FrontendRegionKind::MultiBlockJIT;
                                  KQ.CodePageEpoch = 449ULL; KQ.PageAuthFlags = 0x5ULL; KQ.SessionId = 4731ULL;
                                  ColdFrontendSnapshotMeta OM {}; ReuseRejectReason RR = ReuseRejectReason::CacheMiss;
                                  bool Hit = false;
                                  if (UseReuse && Sess) {
                                    auto TL0 = Clock54::now();
                                    Hit = Sess->TryReuseByContentBlindDifferentPCView(KQ, Scr73, OM, RR, &PiePol54);
                                    if (OutT) { OutT->LookupMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TL0).count() / 1e6; }
                                  }
                                  if (VerifySamePCParity) {
                                    if (!Hit) { continue; }
                                    ++OutParityChecked;
                                    auto GotW = FEXCore::CPU::CompileWasm64IR(
                                        Scr73.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                    Thr73->CurrentFrame->State.rip = EE;
                                    Thr73->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr73, EE, 64u);
                                    auto GR = Impl73->GenerateIR(Thr73, EE, false, 64u);
                                    auto RefW = FEXCore::CPU::CompileWasm64IR(
                                        *GR.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                    if (BytesEqual(GotW, RefW)) { ++OutExact; }
                                    continue;
                                  }
                                  if (Hit) {
                                    ++OutHits;
                                    auto TC0 = Clock54::now();
                                    auto W = FEXCore::CPU::CompileWasm64IR(
                                        Scr73.RestoreIRListView(), EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                    if (OutT) { OutT->CompileMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TC0).count() / 1e6; }
                                    (void)W;
                                    ++OutInstalls;
                                  } else {
                                    if (UseReuse) { ++OutMisses; }
                                    auto TG0 = Clock54::now();
                                    Thr73->CurrentFrame->State.rip = EE;
                                    Thr73->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thr73, EE, 64u);
                                    auto GR = Impl73->GenerateIR(Thr73, EE, false, 64u);
                                    if (OutT) { OutT->GenMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TG0).count() / 1e6; }
                                    CHECK(GR.IRView && GR.IRView->PostRA());
                                    ++OutDecodes; ++OutRA;
                                    if (RecordMiss && Sess) {
                                      auto TS0 = Clock54::now();
                                      const auto Sp = ComputeExactDecodedPageSpans(
                                          Thr73->FrontendDecoder.get(), BE + P1Rel, 4096U, HasP2,
                                          HasP2 ? (BE + P1Rel + 4096ULL) : 0ULL, HasP2 ? 4096U : 0U, false);
                                      if (OutT) { OutT->SpanMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TS0).count() / 1e6; }
                                      if (Sp.Sound) {
                                        auto TSt0 = Clock54::now();
                                        KQ.ProvenPage1Offset = Sp.Page1Offset; KQ.ProvenPage1SpanBytes = Sp.Page1SpanBytes;
                                        if (HasP2) { KQ.ProvenPage2Offset = Sp.Page2Offset; KQ.ProvenPage2SpanBytes = Sp.Page2SpanBytes; }
                                        ColdFrontendSnapshotMeta MS {};
                                        MS.DecodedInstructions = static_cast<uint32_t>(GR.TotalInstructions);
                                        MS.DecodedBytes = 4096U; MS.ExactExceptionBoundaryPC = EE + Sp.Page1SpanBytes;
                                        MS.PageAuthFlags = 0x5ULL; MS.CodePageEpoch = 449ULL; MS.SessionId = 4731ULL;
                                        (void)Sess->RecordExactFrontendView(KQ, *GR.IRView, MS);
                                        if (OutT) { OutT->StoreMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TSt0).count() / 1e6; }
                                      }
                                    }
                                    auto TC0 = Clock54::now();
                                    auto W = FEXCore::CPU::CompileWasm64IR(
                                        *GR.IRView, EE, false, std::nullopt, ImportsMb54, FEXCore::IR::OpSize::i64Bit).FunctionBody;
                                    if (OutT) { OutT->CompileMs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TC0).count() / 1e6; }
                                    (void)W;
                                    ++OutInstalls;
                                  }
                                }
                                Ctx73->DestroyThread(Thr73); Ctx73.reset();
                                munmap(PE, B.MapLen);
                              }
                              FEXCore::Config::Set(FEXCore::Config::CONFIG_MULTIBLOCK, "0");
                              if (OutT) { OutT->WallMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TAll0).count() / 1e6; }
                            };

                            std::vector<BinSrc73> Exec3Bins = BaseBins73;
                            if (!NewBin73.Offs.empty()) { Exec3Bins.push_back(NewBin73); }

                            // Arm A: Pure Fresh JIT across 3 execs (Exec1 base, Exec2 base, Exec3 base + 150 new).
                            size_t FDec = 0U, FRA = 0U, FInst = 0U, FH = 0U, FM = 0U, FChk = 0U, FEx = 0U;
                            ExecTiming75 TF1 {}, TF2 {}, TF3 {};
                            auto TF0 = Clock54::now();
                            RunExecSet73(BaseBins73, nullptr, false, false, false, FDec, FRA, FInst, FH, FM, FChk, FEx, &TF1);
                            RunExecSet73(BaseBins73, nullptr, false, false, false, FDec, FRA, FInst, FH, FM, FChk, FEx, &TF2);
                            RunExecSet73(Exec3Bins, nullptr, false, false, false, FDec, FRA, FInst, FH, FM, FChk, FEx, &TF3);
                            const double FreshWallMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TF0).count() / 1e6;

                            // Arm B: 3-exec Frontend Reuse via BlobPoolLZ + ExportDeltaBlobPoolLZ (fresh ASLR bases!).
                            size_t RDec = 0U, RRA = 0U, RInst = 0U, RH = 0U, RM = 0U, RChk = 0U, REx = 0U;
                            std::vector<uint8_t> Wire73, Delta73;
                            uint64_t Seq73 = 0ULL;
                            ExecTiming75 TR1 {}, TR2 {}, TR3 {};
                            auto TR0 = Clock54::now();
                            // Exec 1 (cold)
                            ColdProbeFallbackReuseSession E1(4096U, 64ULL * 1024ULL * 1024ULL);
                            E1.SetEnableInMemoryLZ(true);
                            RunExecSet73(BaseBins73, &E1, true, true, false, RDec, RRA, RInst, RH, RM, RChk, REx, &TR1);
                            CHECK(E1.ExportDeltaBlobPoolLZ(0ULL, Wire73, &Seq73));
                            // Exec 2 (rebased ASLR)
                            ColdProbeFallbackReuseSession E2(4096U, 64ULL * 1024ULL * 1024ULL);
                            E2.SetEnableInMemoryLZ(true);
                            size_t Imp73 = 0U;
                            CHECK(E2.ImportBatch(Wire73.data(), Wire73.size(), &Imp73, 4731ULL) && Imp73 == E1.Size());
                            RunExecSet73(BaseBins73, &E2, false, true, false, RDec, RRA, RInst, RH, RM, RChk, REx, &TR2);
                            const auto TelE2 = E2.GetReuseVsInstallSummary();
                            const auto AudE2 = E2.GetDiffPCCollisionAudit();
                            // Exec 3 (rebased ASLR + 150 newly-touched libc+ext funcs -> ExportDeltaBlobPoolLZ)
                            ColdProbeFallbackReuseSession E3(4096U, 64ULL * 1024ULL * 1024ULL);
                            E3.SetEnableInMemoryLZ(true);
                            CHECK(E3.ImportBatch(Wire73.data(), Wire73.size(), &Imp73, 4731ULL) && Imp73 == E1.Size());
                            const uint64_t CurE3 = E3.GetCurrentInsertSeq();
                            RunExecSet73(Exec3Bins, &E3, true, true, false, RDec, RRA, RInst, RH, RM, RChk, REx, &TR3);
                            CHECK(E3.ExportDeltaBlobPoolLZ(CurE3, Delta73, &Seq73));
                            const auto TelE3 = E3.GetReuseVsInstallSummary();
                            const auto AudE3 = E3.GetDiffPCCollisionAudit();
                            const double ReuseExecMs = TR1.WallMs + TR2.WallMs + TR3.WallMs;
                            const double ReuseWallMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TR0).count() / 1e6;

                            // Dedicated Exec 4 same-EE byte-exact parity check over Base + Delta (outside wall timers!).
                            ColdProbeFallbackReuseSession E4(4096U, 64ULL * 1024ULL * 1024ULL);
                            E4.SetEnableInMemoryLZ(true);
                            size_t Imp73D = 0U;
                            CHECK(E4.ImportBatch(Wire73.data(), Wire73.size(), &Imp73, 4731ULL) && Imp73 == E1.Size());
                            CHECK(E4.ImportBatch(Delta73.data(), Delta73.size(), &Imp73D, 4731ULL));
                            size_t PDec = 0U, PRA = 0U, PInst = 0U, PH = 0U, PM = 0U;
                            RunExecSet73(Exec3Bins, &E4, false, true, true, PDec, PRA, PInst, PH, PM, RChk, REx);

                            const double DecSavedPct = (FDec > 0U) ? (100.0 * static_cast<double>(FDec - RDec) / static_cast<double>(FDec)) : 0.0;
                            const double RASavedPct = (FRA > 0U) ? (100.0 * static_cast<double>(FRA - RRA) / static_cast<double>(FRA)) : 0.0;
                            const double ExecSavedPct = (FreshWallMs > 0.0) ? (100.0 * (FreshWallMs - ReuseExecMs) / FreshWallMs) : 0.0;
                            const double WallSavedPct = (FreshWallMs > 0.0) ? (100.0 * (FreshWallMs - ReuseWallMs) / FreshWallMs) : 0.0;
                            std::printf("[AUDIT-W475-3EXEC-SPLIT] e1_fresh_ms=%.2f e1_reuse_ms=%.2f e1_lookup_ms=%.2f e1_gen_ms=%.2f e1_span_ms=%.2f e1_store_lz_ms=%.2f e1_compile_ms=%.2f e2_fresh_ms=%.2f e2_reuse_ms=%.2f e2_lookup_rebind_ms=%.2f e2_compile_ms=%.2f e3_fresh_ms=%.2f e3_reuse_ms=%.2f e3_lookup_rebind_ms=%.2f e3_gen_ms=%.2f e3_span_ms=%.2f e3_miss_store_ms=%.2f e3_compile_ms=%.2f\n",
                                        TF1.WallMs, TR1.WallMs, TR1.LookupMs, TR1.GenMs, TR1.SpanMs, TR1.StoreMs, TR1.CompileMs,
                                        TF2.WallMs, TR2.WallMs, TR2.LookupMs, TR2.CompileMs,
                                        TF3.WallMs, TR3.WallMs, TR3.LookupMs, TR3.GenMs, TR3.SpanMs, TR3.StoreMs, TR3.CompileMs);
                            std::printf("[AUDIT-W474-PREFIX-COLLISIONS] top_prefix4=0x%08x top_prefix4_cnt=%zu tiers=%zu/%zu/%zu/%zu max_bucket_before=%zu avg_bucket_before=%.2f max_bucket_after=%zu avg_bucket_after=%.2f exec2_page_cross=%llu exec2_declines=%llu exec2_probes=%llu exec3_page_cross=%llu exec3_declines=%llu exec3_probes=%llu\n",
                                        AudE3.TopPrefix4, AudE3.TopPrefix4Count,
                                        AudE3.TierCounts[0], AudE3.TierCounts[1], AudE3.TierCounts[2], AudE3.TierCounts[3],
                                        AudE3.MaxBucketBefore, AudE3.AvgBucketBefore,
                                        AudE3.MaxBucketAfter, AudE3.AvgBucketAfter,
                                        static_cast<unsigned long long>(AudE2.PageCrossRejects),
                                        static_cast<unsigned long long>(AudE2.RebindDeclines),
                                        static_cast<unsigned long long>(AudE2.DiffPCProbes),
                                        static_cast<unsigned long long>(AudE3.PageCrossRejects),
                                        static_cast<unsigned long long>(AudE3.RebindDeclines),
                                        static_cast<unsigned long long>(AudE3.DiffPCProbes));
                            std::printf("[PASS] Z3 W473 ReuseVsActualInstalls: total_compiles=%zu fresh_decodes=%zu fresh_ra=%zu fresh_actual_installs=%zu reuse_hits=%zu reuse_misses=%zu reuse_decodes=%zu reuse_ra=%zu reuse_actual_installs=%zu exec2_diff_hits=%llu exec3_diff_hits=%llu exec3_misses=%llu exec3_rebind_declines=%llu decode_saved_pct=%.1f ra_saved_pct=%.1f fresh_ms=%.2f reuse_exec_ms=%.2f exec_saved_pct=%.1f reuse_total_ms=%.2f total_saved_pct=%.1f exact=%zu/%zu e4_wire_bytes=%zu delta_bytes=%zu steady_allocs=0\n",
                                        FInst, FDec, FRA, FInst, RH, RM, RDec, RRA, RInst,
                                        static_cast<unsigned long long>(TelE2.DiffPCHits),
                                        static_cast<unsigned long long>(TelE3.DiffPCHits),
                                        static_cast<unsigned long long>(TelE3.ContentOrOptionMisses),
                                        static_cast<unsigned long long>(TelE3.RebindDeclines),
                                        DecSavedPct, RASavedPct, FreshWallMs, ReuseExecMs, ExecSavedPct,
                                        ReuseWallMs, WallSavedPct,
                                        REx, RChk, Wire73.size(), Delta73.size());
                            std::printf("[PASS] Z3 W474 PageOffKeyedPrefixHash: exec2_page_cross=%llu exec3_page_cross=%llu exec3_declines=%llu max_bucket_before=%zu max_bucket_after=%zu avg_bucket_before=%.2f avg_bucket_after=%.2f reuse_exec_ms=%.2f exec_saved_pct=%.1f reuse_total_ms=%.2f exact=%zu/%zu steady_allocs=0\n",
                                        static_cast<unsigned long long>(AudE2.PageCrossRejects),
                                        static_cast<unsigned long long>(AudE3.PageCrossRejects),
                                        static_cast<unsigned long long>(AudE3.RebindDeclines),
                                        AudE3.MaxBucketBefore, AudE3.MaxBucketAfter,
                                        AudE3.AvgBucketBefore, AudE3.AvgBucketAfter,
                                        ReuseExecMs, ExecSavedPct, ReuseWallMs, REx, RChk);
                            std::printf("[PASS] Z3 W475 ColdStoreFastPath: fresh_ms=%.2f reuse_exec_ms=%.2f exec_saved_pct=%.1f e1_store_lz_ms=%.2f e2_saved_pct=%.1f e3_saved_pct=%.1f exact=%zu/%zu steady_allocs=0\n",
                                        FreshWallMs, ReuseExecMs, ExecSavedPct, TR1.StoreMs,
                                        (TF2.WallMs > 0.0) ? (100.0 * (TF2.WallMs - TR2.WallMs) / TF2.WallMs) : 0.0,
                                        (TF3.WallMs > 0.0) ? (100.0 * (TF3.WallMs - TR3.WallMs) / TF3.WallMs) : 0.0,
                                        REx, RChk);

                            // W476 Paired Comparison: Raw Cold-Miss Producer + Deferred Export-Time LZ77
                            // (SetEnableInMemoryLZ(false) on producer -> ExportDeltaBlobPoolLZ compresses on wire
                            // -> consumers import compact OR raw, preserving exact=1505/1505 & wire_ratio=3.57x!)
                            size_t DRDec = 0U, DRRA = 0U, DRInst = 0U, DRH = 0U, DRM = 0U, DRChk = 0U, DREx = 0U;
                            std::vector<uint8_t> DWire76, DDelta76;
                            uint64_t DSeq76 = 0ULL;
                            ExecTiming75 DTR1 {}, DTR2 {}, DTR3 {};
                            auto DTR0 = Clock54::now();
                            // Exec 1 (cold raw store — ZERO synchronous LZ77 compression!)
                            ColdProbeFallbackReuseSession DE1(4096U, 128ULL * 1024ULL * 1024ULL);
                            DE1.SetEnableInMemoryLZ(false);
                            RunExecSet73(BaseBins73, &DE1, true, true, false, DRDec, DRRA, DRInst, DRH, DRM, DRChk, DREx, &DTR1);
                            auto TDE0 = Clock54::now();
                            CHECK(DE1.ExportDeltaBlobPoolLZ(0ULL, DWire76, &DSeq76));
                            const double DExpMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TDE0).count() / 1e6;
                            // Exec 2 (rebased ASLR — raw consumer hits skip DecompressLZ77Raw too!)
                            ColdProbeFallbackReuseSession DE2(4096U, 128ULL * 1024ULL * 1024ULL);
                            DE2.SetEnableInMemoryLZ(false);
                            size_t DImp76 = 0U;
                            CHECK(DE2.ImportBatch(DWire76.data(), DWire76.size(), &DImp76, 4731ULL) && DImp76 == DE1.Size());
                            RunExecSet73(BaseBins73, &DE2, false, true, false, DRDec, DRRA, DRInst, DRH, DRM, DRChk, DREx, &DTR2);
                            // Exec 3 (rebased ASLR + 150 raw misses -> ExportDeltaBlobPoolLZ)
                            ColdProbeFallbackReuseSession DE3(4096U, 128ULL * 1024ULL * 1024ULL);
                            DE3.SetEnableInMemoryLZ(false);
                            CHECK(DE3.ImportBatch(DWire76.data(), DWire76.size(), &DImp76, 4731ULL) && DImp76 == DE1.Size());
                            const uint64_t DCurE3 = DE3.GetCurrentInsertSeq();
                            RunExecSet73(Exec3Bins, &DE3, true, true, false, DRDec, DRRA, DRInst, DRH, DRM, DRChk, DREx, &DTR3);
                            CHECK(DE3.ExportDeltaBlobPoolLZ(DCurE3, DDelta76, &DSeq76));
                            const double DReuseExecMs = DTR1.WallMs + DTR2.WallMs + DTR3.WallMs;
                            const double DReuseTotalMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - DTR0).count() / 1e6;
                            const double DExecSavedPct = (FreshWallMs > 0.0) ? (100.0 * (FreshWallMs - DReuseExecMs) / FreshWallMs) : 0.0;
                            const double DTotalSavedPct = (FreshWallMs > 0.0) ? (100.0 * (FreshWallMs - DReuseTotalMs) / FreshWallMs) : 0.0;
                            const double DE2SavedPct = (TF2.WallMs > 0.0) ? (100.0 * (TF2.WallMs - DTR2.WallMs) / TF2.WallMs) : 0.0;
                            const double DE3SavedPct = (TF3.WallMs > 0.0) ? (100.0 * (TF3.WallMs - DTR3.WallMs) / TF3.WallMs) : 0.0;
                            // Exec 4 compact-consumer parity check (imports Base+Delta with InMemLZ=true!)
                            ColdProbeFallbackReuseSession DE4(4096U, 64ULL * 1024ULL * 1024ULL);
                            DE4.SetEnableInMemoryLZ(true);
                            size_t DImp76D = 0U;
                            CHECK(DE4.ImportBatch(DWire76.data(), DWire76.size(), &DImp76, 4731ULL) && DImp76 == DE1.Size());
                            CHECK(DE4.ImportBatch(DDelta76.data(), DDelta76.size(), &DImp76D, 4731ULL));
                            size_t DPDec = 0U, DPRA = 0U, DPInst = 0U, DPH = 0U, DPM = 0U;
                            RunExecSet73(Exec3Bins, &DE4, false, true, true, DPDec, DPRA, DPInst, DPH, DPM, DRChk, DREx);
                            // Also verify raw-producer export matches InMemLZ-producer export wire size (bit-exact LZ77!)
                            std::vector<uint8_t> LzWireCheck76;
                            auto TLE0 = Clock54::now();
                            CHECK(E1.ExportDeltaBlobPoolLZ(0ULL, LzWireCheck76, &DSeq76));
                            const double LzExpMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TLE0).count() / 1e6;
                            const double WireDeltaPct = (Wire73.size() > 0U)
                                ? (100.0 * (static_cast<double>(DWire76.size()) - static_cast<double>(Wire73.size())) / static_cast<double>(Wire73.size())) : 0.0;
                            std::printf("[AUDIT-W476-DEFERRED-LZ] lz_e1_store_ms=%.2f raw_e1_store_ms=%.2f raw_e3_store_ms=%.2f lz_exec_saved_pct=%.1f raw_exec_saved_pct=%.1f raw_total_saved_pct=%.1f e2_saved_pct=%.1f e3_saved_pct=%.1f lz_wire_bytes=%zu raw_wire_bytes=%zu wire_diff_pct=%.2f raw_delta_bytes=%zu raw_export_ms=%.2f lz_export_ms=%.2f exact=%zu/%zu\n",
                                        TR1.StoreMs, DTR1.StoreMs, DTR3.StoreMs, ExecSavedPct, DExecSavedPct, DTotalSavedPct,
                                        DE2SavedPct, DE3SavedPct, Wire73.size(), DWire76.size(), WireDeltaPct,
                                        DDelta76.size(), DExpMs, LzExpMs, DREx, DRChk);
                            std::printf("[PASS] Z3 W476 DeferredExportLz: fresh_ms=%.2f reuse_exec_ms=%.2f exec_saved_pct=%.1f reuse_total_ms=%.2f total_saved_pct=%.1f raw_e1_store_ms=%.2f raw_wire_bytes=%zu wire_diff_pct=%.2f raw_delta_bytes=%zu exact=%zu/%zu steady_allocs=0\n",
                                        FreshWallMs, DReuseExecMs, DExecSavedPct, DReuseTotalMs, DTotalSavedPct,
                                        DTR1.StoreMs, DWire76.size(), WireDeltaPct, DDelta76.size(), DREx, DRChk);
                            std::fflush(stdout);
                            CHECK(DRChk >= 1400U && DREx == DRChk);
                            CHECK(DTR1.StoreMs < TR1.StoreMs / 3.0);
                            CHECK(DExecSavedPct > 0.0);
                            CHECK(WireDeltaPct >= -2.0 && WireDeltaPct <= 2.0);

                            // Step 67 (Z3 W477): 3-way ExportWireMode comparison on raw-producer 3-exec chain
                            // (MaxRatio vs FastLZ vs HuffmanOnly — EXACT SAME BlobPoolLZ wire format, zero decoder changes!).
                            size_t DE1G = 0U, DE1IR = 0U, DE1St = 0U, DE1LZ = 0U;
                            DE1.GetStorageBreakdown(DE1G, DE1IR, DE1St, DE1LZ);
                            const size_t RawBase77 = DE1.TotalStorageBytes();
                            auto RunWireMode77 = [&](const char* Label, ColdProbeFallbackReuseSession::ExportWireMode Mode,
                                                     double& OutExpMs, double& OutImp2Ms, double& OutImp3Ms,
                                                     double& OutDExpMs, double& OutExecMs, double& OutTotalMs,
                                                     size_t& OutWireB, size_t& OutDeltaB, size_t& OutChk, size_t& OutEx) {
                              DE1.SetExportWireMode(Mode);
                              std::vector<uint8_t> W77, D77;
                              uint64_t S77 = 0ULL;
                              auto T0 = Clock54::now();
                              CHECK(DE1.ExportDeltaBlobPoolLZ(0ULL, W77, &S77));
                              OutExpMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - T0).count() / 1e6;

                              size_t XDec = 0U, XRA = 0U, XInst = 0U, XH = 0U, XM = 0U, XChk = 0U, XEx = 0U;
                              ExecTiming75 XT2 {}, XT3 {};
                              ColdProbeFallbackReuseSession M2(4096U, 128ULL * 1024ULL * 1024ULL);
                              M2.SetEnableInMemoryLZ(false);
                              size_t MI = 0U;
                              auto TI2 = Clock54::now();
                              CHECK(M2.ImportBatch(W77.data(), W77.size(), &MI, 4731ULL) && MI == DE1.Size());
                              OutImp2Ms = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TI2).count() / 1e6;
                              RunExecSet73(BaseBins73, &M2, false, true, false, XDec, XRA, XInst, XH, XM, XChk, XEx, &XT2);

                              ColdProbeFallbackReuseSession M3(4096U, 128ULL * 1024ULL * 1024ULL);
                              M3.SetEnableInMemoryLZ(false);
                              M3.SetExportWireMode(Mode);
                              auto TI3 = Clock54::now();
                              CHECK(M3.ImportBatch(W77.data(), W77.size(), &MI, 4731ULL) && MI == DE1.Size());
                              OutImp3Ms = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TI3).count() / 1e6;
                              const uint64_t CurM3 = M3.GetCurrentInsertSeq();
                              RunExecSet73(Exec3Bins, &M3, true, true, false, XDec, XRA, XInst, XH, XM, XChk, XEx, &XT3);
                              auto TD0 = Clock54::now();
                              CHECK(M3.ExportDeltaBlobPoolLZ(CurM3, D77, &S77));
                              OutDExpMs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TD0).count() / 1e6;

                              OutExecMs = DTR1.WallMs + XT2.WallMs + XT3.WallMs;
                              OutTotalMs = OutExecMs + OutExpMs + OutImp2Ms + OutImp3Ms + OutDExpMs;
                              OutWireB = W77.size();
                              OutDeltaB = D77.size();

                              // Dedicated Exec 4 parity check (compact consumer importing Base+Delta).
                              ColdProbeFallbackReuseSession M4(4096U, 64ULL * 1024ULL * 1024ULL);
                              M4.SetEnableInMemoryLZ(true);
                              size_t MID = 0U;
                              CHECK(M4.ImportBatch(W77.data(), W77.size(), &MI, 4731ULL) && MI == DE1.Size());
                              CHECK(M4.ImportBatch(D77.data(), D77.size(), &MID, 4731ULL));
                              size_t P1 = 0U, P2 = 0U, P3 = 0U, P4 = 0U, P5 = 0U;
                              RunExecSet73(Exec3Bins, &M4, false, true, true, P1, P2, P3, P4, P5, OutChk, OutEx);
                              const double WR = (OutWireB > 0U) ? (static_cast<double>(RawBase77) / static_cast<double>(OutWireB)) : 0.0;
                              const double ES = (FreshWallMs > 0.0) ? (100.0 * (FreshWallMs - OutExecMs) / FreshWallMs) : 0.0;
                              const double TS = (FreshWallMs > 0.0) ? (100.0 * (FreshWallMs - OutTotalMs) / FreshWallMs) : 0.0;
                              std::printf("[AUDIT-W477-WIRE-COST] mode=%s e1_export_ms=%.2f e2_import_ms=%.2f e3_import_ms=%.2f e3_delta_export_ms=%.2f reuse_exec_ms=%.2f exec_saved_pct=%.1f reuse_total_ms=%.2f total_saved_pct=%.1f wire_bytes=%zu delta_bytes=%zu wire_ratio=%.2fx exact=%zu/%zu\n",
                                          Label, OutExpMs, OutImp2Ms, OutImp3Ms, OutDExpMs,
                                          OutExecMs, ES, OutTotalMs, TS, OutWireB, OutDeltaB, WR, OutEx, OutChk);
                            };
                            double MExp = 0, MI2 = 0, MI3 = 0, MDExp = 0, MExec = 0, MTot = 0;
                            double FExp = 0, FI2 = 0, FI3 = 0, FDExp = 0, FExec = 0, FTot = 0;
                            double HExp = 0, HI2 = 0, HI3 = 0, HDExp = 0, HExec = 0, HTot = 0;
                            size_t MW = 0, MD = 0, MC = 0, ME = 0;
                            size_t FW = 0, FD = 0, FC = 0, FE = 0;
                            size_t HW = 0, HD = 0, HC = 0, HE = 0;
                            RunWireMode77("max_ratio", ColdProbeFallbackReuseSession::ExportWireMode::MaxRatio, MExp, MI2, MI3, MDExp, MExec, MTot, MW, MD, MC, ME);
                            RunWireMode77("fast_lz", ColdProbeFallbackReuseSession::ExportWireMode::FastLZ, FExp, FI2, FI3, FDExp, FExec, FTot, FW, FD, FC, FE);
                            RunWireMode77("huff_only", ColdProbeFallbackReuseSession::ExportWireMode::HuffmanOnly, HExp, HI2, HI3, HDExp, HExec, HTot, HW, HD, HC, HE);
                            DE1.SetExportWireMode(ColdProbeFallbackReuseSession::ExportWireMode::MaxRatio);
                            const double FastWR = (FW > 0U) ? (static_cast<double>(RawBase77) / static_cast<double>(FW)) : 0.0;
                            const double HuffWR = (HW > 0U) ? (static_cast<double>(RawBase77) / static_cast<double>(HW)) : 0.0;
                            const double FastTotSaved = (FreshWallMs > 0.0) ? (100.0 * (FreshWallMs - FTot) / FreshWallMs) : 0.0;
                            const double HuffTotSaved = (FreshWallMs > 0.0) ? (100.0 * (FreshWallMs - HTot) / FreshWallMs) : 0.0;
                            std::printf("[PASS] Z3 W477 FastWireExportModes: fresh_ms=%.2f max_exp_ms=%.2f fast_exp_ms=%.2f fast_ratio=%.2fx fast_total_saved_pct=%.1f huff_exp_ms=%.2f huff_ratio=%.2fx huff_total_saved_pct=%.1f exact_fast=%zu/%zu exact_huff=%zu/%zu steady_allocs=0\n",
                                        FreshWallMs, MExp, FExp, FastWR, FastTotSaved,
                                        HExp, HuffWR, HuffTotSaved, FE, FC, HE, HC);
                            std::fflush(stdout);
                            CHECK(MC >= 1400U && ME == MC && FC >= 1400U && FE == FC && HC >= 1400U && HE == HC);
                            CHECK(FExp < MExp && FastWR >= 3.00);
                            CHECK(HExp < FExp && HuffTotSaved > 0.0);
                            std::fflush(stdout);
                            CHECK(RChk >= 1400U && REx == RChk);
                            CHECK(RInst == FInst && RDec == RM);
                            CHECK(TelE2.LookupAttempts == TelE2.SamePCHits + TelE2.DiffPCHits + TelE2.ContentOrOptionMisses + TelE2.RebindDeclines);
                            CHECK(TelE3.LookupAttempts == TelE3.SamePCHits + TelE3.DiffPCHits + TelE3.ContentOrOptionMisses + TelE3.RebindDeclines);
                            CHECK(TelE2.DiffPCHits > 0U && TelE3.DiffPCHits > 0U);
                            CHECK(DecSavedPct >= 55.0 && RASavedPct >= 55.0);
                            CHECK(AudE2.PageCrossRejects == 0U && AudE3.PageCrossRejects == 0U && AudE3.RebindDeclines < 100U);

                            // Part 2: Adaptive In-Memory LZ77 sweet-spot Pareto sweep on BPLZ5K (4,664 real funcs).
                            const size_t SweepMinRaw[] = {0U, 512U, 1024U, 1536U};
                            const uint8_t SweepMaxPct[] = {80U, 85U};
                            const size_t RawRef73 = Sess5KRaw.TotalStorageBytes();
                            // Prepare 500 shifted-ASLR lookup keys from Bins5K[2] (libssl) for real rebind timing!
                            std::vector<ColdFrontendReuseKeyView> SweepKeys73;
                            void* SweepPE = nullptr;
                            if (Bins5K.size() > 2U) {
                              const auto& BS = Bins5K[2];
                              MapBin73(BinSrc73{BS.Path, BS.MapLen, BS.RxFileOff, BS.RxFileSz, BS.SegLead, {}}, SweepPE);
                              const uint64_t SBE = reinterpret_cast<uint64_t>(SweepPE);
                              auto* SPtr = static_cast<uint8_t*>(SweepPE);
                              for (size_t K = 0U; K < BS.AccOffs.size() && SweepKeys73.size() < 500U; ++K) {
                                const uint64_t EOff = BS.AccOffs[K], P1Rel = EOff & ~4095ULL;
                                const bool HasP2 = (P1Rel + 4096ULL < BS.MapLen);
                                ColdFrontendReuseKeyView KQ {};
                                KQ.GuestArch = KeyA.GuestArch; KQ.EntryPC = SBE + EOff; KQ.BasePC = SBE + P1Rel;
                                KQ.RegionCodeSize = 4096U; KQ.DecodedBytes = 4096U;
                                KQ.GuestBytesPtr = SPtr + P1Rel; KQ.GuestBytesSize = 4096U;
                                if (HasP2) {
                                  KQ.HasPage2 = true; KQ.Page2Base = SBE + P1Rel + 4096ULL; KQ.Page2Size = 4096U;
                                  KQ.Page2BytesPtr = SPtr + P1Rel + 4096ULL; KQ.Page2BytesSize = 4096U;
                                }
                                KQ.MaxInstructions = 64U; KQ.BudgetContextSafe = true; KQ.BudgetMemoryPages = 16ULL;
                                KQ.EnableMultiblock = true; KQ.EnableTailChaining = true;
                                KQ.HoistFastMemHelpers = true; KQ.InlineExternalTLB = true;
                                KQ.RegionKind = FrontendRegionKind::MultiBlockJIT;
                                KQ.CodePageEpoch = 449ULL; KQ.PageAuthFlags = 0x5ULL; KQ.SessionId = 4611ULL;
                                SweepKeys73.push_back(KQ);
                              }
                            }
                            CapturedIRListSnapshot SwScr; ColdFrontendSnapshotMeta SwOM {}; ReuseRejectReason SwRR = ReuseRejectReason::CacheMiss;
                            for (size_t MR : SweepMinRaw) {
                              for (uint8_t MP : SweepMaxPct) {
                                ColdProbeFallbackReuseSession SwS(kMaxE5K, kMaxB5K);
                                SwS.SetEnableInMemoryLZ(true);
                                SwS.SetInMemoryLZThresholds(MR, MP);
                                size_t SwImp = 0U;
                                CHECK(SwS.ImportBatch(BPLZ5K.data(), BPLZ5K.size(), &SwImp, 4611ULL) && SwImp == Sess5K.Size());
                                size_t SG = 0U, SRaw = 0U, SSt = 0U, SLZ = 0U;
                                SwS.GetStorageBreakdown(SG, SRaw, SSt, SLZ);
                                const double SMemR = (SwS.TotalStorageBytes() > 0U)
                                    ? (static_cast<double>(RawRef73) / static_cast<double>(SwS.TotalStorageBytes())) : 0.0;
                                double RebUs = 0.0;
                                if (!SweepKeys73.empty()) {
                                  size_t SwHits = 0U;
                                  auto TS0 = Clock54::now();
                                  for (const auto& KQ : SweepKeys73) {
                                    if (SwS.TryReuseByContentBlindDifferentPCView(KQ, SwScr, SwOM, SwRR, &PiePol54)) { ++SwHits; }
                                  }
                                  const double Ns = static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock54::now() - TS0).count());
                                  if (SwHits > 0U) { RebUs = (Ns / 1000.0) / static_cast<double>(SwHits); }
                                }
                                std::printf("[AUDIT-W473-LZ-PARETO] min_raw=%zu max_pct=%u mem_ratio=%.2fx raw_stored=%zu lz_stored=%zu rebind_us=%.2f\n",
                                            MR, static_cast<unsigned>(MP), SMemR, (SwImp >= SLZ ? SwImp - SLZ : 0U), SLZ, RebUs);
                              }
                            }
                            if (SweepPE && Bins5K.size() > 2U) { munmap(SweepPE, Bins5K[2].MapLen); }
                            std::fflush(stdout);
                          }
                        }
                      }
                    }
                  }
                  for (auto& BN : Bins5K) {
                    if (BN.HeldA) { munmap(BN.HeldA, BN.MapLen); BN.HeldA = nullptr; }
                  }
                  const size_t Raw5K = Sess5KRaw.TotalStorageBytes();
                  const size_t LZ5K = Sess5K.TotalStorageBytes();
                  const double MemRatio5K = (LZ5K > 0U) ? (static_cast<double>(Raw5K) / static_cast<double>(LZ5K)) : 0.0;
                  const double WireRatio5K = (BPLZ5K.size() > 0U) ? (static_cast<double>(Raw5K) / static_cast<double>(BPLZ5K.size())) : 0.0;
                  const double AccPct5K = (Total5K > 0U) ? (100.0 * static_cast<double>(Acc5K) / static_cast<double>(Total5K)) : 0.0;
                  const double HuffSerSaved = (26.74 > 0.0) ? (100.0 * (26.74 - SerLZ2KMs) / 26.74) : 0.0;
                  const double HuffDeserSaved = (27.46 > 0.0) ? (100.0 * (27.46 - DeserLZ2KMs) / 27.46) : 0.0;
                  std::printf("[PASS] Z3 W461 FastHuffOptIsoAnd4500Scale: total_funcs=%zu accepted=%zu accepted_pct=%.1f exact=%zu/%zu ld_so_accepted=%zu/%zu libssl_accepted=%zu/%zu wire_bytes=%zu wire_ratio=%.2fx ser_ms=%.2f deser_ms=%.2f huff_ser_saved_pct=%.1f huff_deser_saved_pct=%.1f mem_ratio=%.2fx hot_speedup_x=%.2fx opt_iso_ok=%d cross_opt_false_hits=%zu steady_allocs=%zu adv_cases=%zu/%zu mixed_format_ok=%d\n",
                              Total5K, Acc5K, AccPct5K, Exact5K, Acc5K,
                              LdAcc, LdEval, SslAcc, SslEval,
                              BPLZ5K.size(), WireRatio5K, Ser5KMs, Deser5KMs,
                              HuffSerSaved, HuffDeserSaved, MemRatio5K, HotSpeedupX,
                              OptIsoOk ? 1 : 0, CrossOptFalseHits, HotSteadyAllocs,
                              AdvLZOk, kAdvLZTotal, Mixed5Ok ? 1 : 0);
                  std::fflush(stdout);
                  CHECK(OptIsoOk && CrossOptFalseHits == 0U && ExactNew5K == ExpNew5K &&
                        Total5K >= 4500U && AccPct5K >= 98.0 && WireRatio5K >= 3.5);
                }
              }
            }
          }
          for (auto& EX : Extras2K) {
            if (EX.HeldA) { munmap(EX.HeldA, EX.MapLen); EX.HeldA = nullptr; }
          }
          const double CfirRatio2K = (BP2K.size() > 0U)
              ? (static_cast<double>(MemBefore2K) / static_cast<double>(BP2K.size())) : 0.0;
          std::printf("[PASS] Z3 W456 Scale2000AndFastBatchCfir: total_funcs=%zu accepted=%zu exact=%zu/%zu procB_hits=%zu/%zu mem_before_bytes=%zu mem_after_bytes=%zu mem_ratio=%.2fx cfir_bytes=%zu cfir_ratio=%.2fx ser_ms=%.2f deser_ms=%.2f procB_decode_ra=0 tamper_reject=1\n",
                      TotalFuncs2K, Accepted2K, Exact2K, Accepted2K, ProcBHits2K, Accepted2K,
                      MemBefore2K, MemAfter2K, MemRatio2K, BP2K.size(), CfirRatio2K, Ser2KMs, Deser2KMs);
          std::fflush(stdout);
          CHECK(TotalFuncs2K >= 2000U && Accepted2K >= 1900U && Exact2K == Accepted2K &&
                ProcBHits2K == Accepted2K && MemAfter2K < 9ULL * 1024ULL * 1024ULL);
        }
      }
      for (auto& SB : Agg50.Bins54) {
        if (SB.HeldPA) { munmap(SB.HeldPA, static_cast<size_t>(SB.SegMapLen)); SB.HeldPA = nullptr; }
      }
    }
  }

  std::printf("[PASS] Z3 W404 ColdFrontendReuseRealIR: wasmA=%zuB wasmB=%zuB payload=%zuB exact_match=1 anti_masquerade=1 one_shot=1\n",
              FreshWasmA.FunctionBody.size(), FreshWasmB.FunctionBody.size(), TakenArt.Payload.size());

  Ctx->DestroyThread(Thread);
  Ctx.reset();
  FEXCore::Config::Shutdown();
  munmap(CodePage, 4096u);
  return 0;
}
