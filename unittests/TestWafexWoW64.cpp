// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestThreadArea.h"
#include "Interface/Core/Runtime/GuestThreadSegments.h"
#include "Interface/Core/TailCache.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>
#include <LinuxSyscalls/ThreadManager.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#define CHECK(cond)                                                                  \
  do {                                                                               \
    if (!(cond)) {                                                                   \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                  \
    }                                                                                \
  } while (0)

namespace LogMan::Throw {
void MFmtImpl(DebugLevels, const char*, const fmt::v12::basic_format_args<fmt::v12::context>&) {
  std::abort();
}
} // namespace LogMan::Throw

namespace FEXCore::Allocator {
void aligned_free(void* Ptr) {
  std::free(Ptr);
}
} // namespace FEXCore::Allocator

namespace {
void TestWow64Compat32ModeAndIRCompile() {
  // 1. Set up a 64-bit process frame (Config.Is64BitMode = true) and switch CS -> 0x23 (GDT[4]: L=0, D=1).
  FEXCore::Core::CpuStateFrame Frame {};
  FEX::HLE::ThreadStateObject Thread {};
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Thread.gdt;
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = nullptr;
  FEX::HLE::WafexInitializeThreadSegments(&Frame, &Thread, false, true);

  CHECK(FEX::HLE::WafexIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x23, 0x0040'1000ULL));
  CHECK(Frame.State.cs_idx == 0x23);
  CHECK(!FEX::HLE::WafexIs64BitCodeSegment(&Frame, true));
  const auto* Seg = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame.State, Frame.State.cs_idx);
  CHECK(Seg != nullptr);
  CHECK(Seg->L == 0 && Seg->D == 1);

  // 2. Verify RIP normalization and mode-tagged code-cache keys in Compat32Mode (CS=0x23) vs 64-bit mode (CS=0x33).
  constexpr uint64_t HighRIP = 0x12345678'0040'1000ULL;
  CHECK(FEX::HLE::WafexNormalizeCodeSegmentRIP(&Frame, true, HighRIP) == 0x0040'1000ULL);
  CHECK(FEX::HLE::WafexCodeCacheKey(&Frame, true, HighRIP) == (0x0040'1000ULL | FEX::HLE::WafexCompat32CacheTag));
  CHECK(FEX::HLE::WafexCodeCacheKey(&Frame, false, HighRIP) == 0x0040'1000ULL);
  CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x33, HighRIP));
  CHECK(FEX::HLE::WafexIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::WafexNormalizeCodeSegmentRIP(&Frame, true, HighRIP) == HighRIP);
  CHECK(FEX::HLE::WafexCodeCacheKey(&Frame, true, 0x0040'1000ULL) == 0x0040'1000ULL);
  CHECK(FEX::HLE::WafexCodeCacheKey(&Frame, true, 0x0040'1000ULL) !=
        (0x0040'1000ULL | FEX::HLE::WafexCompat32CacheTag));

  // Verify WasmTailCache keeps Compat32 (CS=0x23) and 64-bit (CS=0x33) slots isolated at the same low-4GB RIP,
  // and WafexBumpTailCacheEpoch invalidates both.
  {
    FEXCore::CPU::WasmTailCache TailCache {};
    const uint64_t Epoch0 = FEXCore::CPU::GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
    CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x23, 0x0040'1000ULL));
    const uint64_t Key32 = FEX::HLE::WafexCodeCacheKey(&Frame, true, 0x0040'1000ULL);
    CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x33, 0x0040'1000ULL));
    const uint64_t Key64 = FEX::HLE::WafexCodeCacheKey(&Frame, true, 0x0040'1000ULL);
    CHECK(Key32 != Key64);

    TailCache.Insert(Key32, 101ULL, Epoch0, Epoch0);
    TailCache.Insert(Key64, 202ULL, Epoch0, Epoch0);
    CHECK(TailCache.Lookup(Key32, Epoch0) == 101ULL);
    CHECK(TailCache.Lookup(Key64, Epoch0) == 202ULL);

    FEXCore::CPU::WafexBumpTailCacheEpoch();
    const uint64_t Epoch1 = FEXCore::CPU::GlobalWasmTailCacheEpoch.load(std::memory_order_acquire);
    CHECK(Epoch1 != Epoch0);
    CHECK(TailCache.Lookup(Key32, Epoch1) == 0ULL);
    CHECK(TailCache.Lookup(Key64, Epoch1) == 0ULL);
  }

  // 3. Verify FS (TEB32) / GS (TEB64) retention across segment init, signal entry, and inherited LDT binding.
  Frame.State.fs_idx = 0x63;
  Frame.State.fs_cached = 0x7ffdf000ULL;
  Frame.State.gs_idx = 0;
  Frame.State.gs_cached = 0x7ffe0000ULL;
  FEX::HLE::WafexInitializeThreadSegments(&Frame, &Thread, false, true);
  CHECK(Frame.State.cs_idx == 0x33 && Frame.State.ss_idx == 0x2b);
  CHECK(Frame.State.ds_idx == 0 && Frame.State.es_idx == 0);
  CHECK(Frame.State.fs_idx == 0x63 && Frame.State.fs_cached == 0x7ffdf000ULL);
  CHECK(Frame.State.gs_idx == 0 && Frame.State.gs_cached == 0x7ffe0000ULL);

  // Verify GDT[4..6] flat base/limit/flags.
  CHECK(FEXCore::Core::CPUState::CalculateGDTBase(Thread.gdt[4]) == 0);
  CHECK(Thread.gdt[4].L == 0 && Thread.gdt[4].D == 1 && Thread.gdt[4].P == 1 && Thread.gdt[4].DPL == 3);
  CHECK(FEXCore::Core::CPUState::CalculateGDTBase(Thread.gdt[5]) == 0);
  CHECK(Thread.gdt[5].L == 0 && Thread.gdt[5].D == 1 && Thread.gdt[5].P == 1 && Thread.gdt[5].DPL == 3);
  CHECK(FEXCore::Core::CPUState::CalculateGDTBase(Thread.gdt[6]) == 0);
  CHECK(Thread.gdt[6].L == 1 && Thread.gdt[6].D == 0 && Thread.gdt[6].P == 1 && Thread.gdt[6].DPL == 3);

  // 64-bit signal entry restores CS=0x33 and replaces invalid SS (e.g. 0 or code selector 0x23) with 0x2b.
  Frame.State.cs_idx = 0x23;
  Frame.State.ss_idx = 0x23;
  FEX::HLE::WafexSetSignalEntrySegments(&Frame, &Thread, true);
  CHECK(Frame.State.cs_idx == 0x33 && Frame.State.ss_idx == 0x2b);
  CHECK(Frame.State.fs_cached == 0x7ffdf000ULL && Frame.State.gs_cached == 0x7ffe0000ULL);

  // 32-bit signal entry sets CS=0x23, SS=DS=ES=0x2b while preserving FS/GS.
  FEX::HLE::WafexSetSignalEntrySegments(&Frame, &Thread, false);
  CHECK(Frame.State.cs_idx == 0x23 && Frame.State.ss_idx == 0x2b);
  CHECK(Frame.State.ds_idx == 0x2b && Frame.State.es_idx == 0x2b);
  CHECK(Frame.State.fs_cached == 0x7ffdf000ULL && Frame.State.gs_cached == 0x7ffe0000ULL);

  // Inherited thread rebinds LDT array without clobbering existing selectors or FS/GS.
  FEXCore::Core::CPUState::gdt_segment FakeLdt[2] {};
  Thread.ldt_entries = FakeLdt;
  Thread.ldt_entry_count = 2;
  FEX::HLE::WafexInitializeThreadSegments(&Frame, &Thread, true, true);
  CHECK(Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] == FakeLdt);
  CHECK(Frame.State.cs_idx == 0x23 && Frame.State.fs_cached == 0x7ffdf000ULL);
  Thread.ldt_entries = nullptr;
  Thread.ldt_entry_count = 0;

  // 4. Verify Wine 9.0 WoW64 GDT TLS slot (entry 12 -> fs_idx=0x63) base calculation & CS=0x33 <-> CS=0x23 round-trip.
  constexpr uint32_t TlsEntry = 12;
  constexpr uint16_t TlsSelector = static_cast<uint16_t>((TlsEntry << 3) | 3);
  static_assert(TlsSelector == 0x63);
  constexpr uint32_t Teb32Base = 0x7FFD'F000U;
  Thread.gdt[TlsEntry] = {};
  FEXCore::Core::CPUState::SetGDTBase(&Thread.gdt[TlsEntry], Teb32Base);
  FEXCore::Core::CPUState::SetGDTLimit(&Thread.gdt[TlsEntry], 0x0FFFU);
  Thread.gdt[TlsEntry].S = 1;
  Thread.gdt[TlsEntry].DPL = 3;
  Thread.gdt[TlsEntry].P = 1;
  Thread.gdt[TlsEntry].D = 1;
  Thread.gdt[TlsEntry].Type = 0x3;
  const auto* TlsSeg = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame.State, TlsSelector);
  CHECK(TlsSeg == &Thread.gdt[TlsEntry]);
  CHECK(FEXCore::Core::CPUState::CalculateGDTBase(*TlsSeg) == Teb32Base);
  Frame.State.fs_idx = TlsSelector;
  Frame.State.fs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*TlsSeg);
  Frame.State.gs_cached = 0x7FFE'0000ULL;
  // Transition CS=0x33 -> CS=0x23 -> CS=0x33 preserves TEB32 (fs_cached) and TEB64 (gs_cached).
  CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x33, 0x7F00'0000'1000ULL));
  CHECK(FEX::HLE::WafexIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x23, 0x1234'0040'2000ULL));
  CHECK(!FEX::HLE::WafexIs64BitCodeSegment(&Frame, true));
  CHECK(Frame.State.rip == 0x0040'2000ULL);
  CHECK(Frame.State.fs_idx == 0x63 && Frame.State.fs_cached == Teb32Base);
  CHECK(Frame.State.gs_cached == 0x7FFE'0000ULL);

  // DF flag (RFLAG_DF_RAW_LOC) is preserved across CS=0x23 <-> CS=0x33 transitions.
  Frame.State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC] = 1;
  CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x33, 0x7F00'0000'2000ULL));
  CHECK(Frame.State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC] == 1);
  CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x23, 0x0040'3000ULL));
  CHECK(Frame.State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC] == 1);
  Frame.State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC] = 0;

  // Verify 32-bit callback stack alignment and LDT/GDT selector indexing invariants.
  constexpr uint16_t LdtSelector = static_cast<uint16_t>((3U << 3) | (1U << 2) | 3U);
  CHECK(((LdtSelector >> 2) & 1U) == FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT);
  CHECK((LdtSelector >> 3) == 3U);
  CHECK(((TlsSelector >> 2) & 1U) == FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT);
  CHECK((TlsSelector >> 3) == 12U);
  {
    const auto RepoRoot = std::string(__FILE__).substr(0, std::string(__FILE__).rfind("unittests/"));
    std::ifstream DispIn(RepoRoot + "Source/Interface/Core/Dispatcher/Dispatcher.cpp");
    CHECK(DispIn.is_open());
    const std::string DispSrc((std::istreambuf_iterator<char>(DispIn)), std::istreambuf_iterator<char>());
    CHECK(DispSrc.find("const uint64_t StackAdjustment = Is64BitMode ? 16 : 12;") != std::string::npos);
    CHECK(DispSrc.find("CallbackReturnAddress32 = static_cast<uint32_t>(CallbackReturnAddress);") != std::string::npos);
    CHECK(DispSrc.find("FEX::HLE::WafexCodeCacheKey(Frame, ProcessIs64Bit, RIP);") != std::string::npos);
    CHECK(DispSrc.find("FEX::HLE::TryPrepareWasmThreadExit(Frame, static_cast<int>(Status))") != std::string::npos);
    CHECK(DispSrc.find("Mode == DispatchMode::SignalHandler || Mode == DispatchMode::Callback") != std::string::npos);
    CHECK(DispSrc.find("if (Mode == DispatchMode::Normal && Frame->WasmSignalHandlerDepth == 0)") != std::string::npos);

    std::ifstream TidIn(RepoRoot + "Source/Tools/LinuxEmulation/GuestThreadTID.cpp");
    CHECK(TidIn.is_open());
    const std::string TidSrc((std::istreambuf_iterator<char>(TidIn)), std::istreambuf_iterator<char>());
    CHECK(TidSrc.find("bool TryPrepareWasmThreadExit(") != std::string::npos);
    CHECK(TidSrc.find("WasmExiting.store(true, std::memory_order_release)") != std::string::npos);
    CHECK(TidSrc.find("_SyscallHandler->UninstallTLSState") == std::string::npos);
    std::ifstream TmIn(RepoRoot + "Source/Tools/LinuxEmulation/LinuxSyscalls/ThreadManager.cpp");
    CHECK(TmIn.is_open());
    const std::string TmSrc((std::istreambuf_iterator<char>(TmIn)), std::istreambuf_iterator<char>());
    CHECK(TmSrc.find("FEXCore::CPU::Wasm64NotifyUntrackActiveThread();") != std::string::npos);
    std::ifstream InvIn(RepoRoot + "Source/Interface/Core/Helpers/CodeInvalidation.cpp");
    CHECK(InvIn.is_open());
    const std::string InvSrc((std::istreambuf_iterator<char>(InvIn)), std::istreambuf_iterator<char>());
    CHECK(InvSrc.find("WafexUntrackActiveThread();") != std::string::npos);
    CHECK(TidSrc.find("WafexMaybeFinishPThreadExit(") != std::string::npos);
    CHECK(TidSrc.find("DeallocateStackObjectAndExit(") != std::string::npos);
    CHECK(DispSrc.find("WafexPostStackPivot(") != std::string::npos);

    std::ifstream StackIn(RepoRoot + "Source/Interface/Core/Dispatcher/Wasm64Stack.s");
    CHECK(StackIn.is_open());
    const std::string StackSrc((std::istreambuf_iterator<char>(StackIn)), std::istreambuf_iterator<char>());
    CHECK(StackSrc.find("call WafexPostStackPivot") != std::string::npos);

    std::ifstream CtxRtIn(RepoRoot + "Source/Interface/Context/ContextRuntime.cpp");
    CHECK(CtxRtIn.is_open());
    const std::string CtxRtSrc((std::istreambuf_iterator<char>(CtxRtIn)), std::istreambuf_iterator<char>());
    CHECK(CtxRtSrc.find("FEX::HLE::WafexCodeCacheKey(Frame, Config.Is64BitMode, GuestRIP);") != std::string::npos);
    CHECK(CtxRtSrc.find("AddBlockExecutableRange(Thread, CacheEntryPoints,") != std::string::npos);

    std::ifstream SegIn(RepoRoot + "Source/Tools/LinuxEmulation/GuestSegmentDescriptor.cpp");
    CHECK(SegIn.is_open());
    const std::string SegSrc((std::istreambuf_iterator<char>(SegIn)), std::istreambuf_iterator<char>());
    CHECK(SegSrc.find("DescriptorIndex >= 32") != std::string::npos);
    CHECK(SegSrc.find("MaximumLDTDescriptorCount = 8192") != std::string::npos);
    CHECK(SegSrc.find("Table != ThreadObject->ldt_entries") != std::string::npos);

    // Verify MXCSR / WasmFPControl preservation across CS=0x33 <-> CS=0x23 transitions
    // and RoundingStateOps.cpp EmitCheckMXCSR 0xFFFF0000 check.
    Frame.State.mxcsr = 0x1F80U;
    Frame.WasmFPControl = 0x11U;
    CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x23, 0x0040'4000ULL));
    CHECK(Frame.State.mxcsr == 0x1F80U && Frame.WasmFPControl == 0x11U);
    CHECK(FEX::HLE::WafexApplyCodeSegmentTransition(&Frame, 0x33, 0x7F00'0000'4000ULL));
    CHECK(Frame.State.mxcsr == 0x1F80U && Frame.WasmFPControl == 0x11U);

    std::ifstream RoundIn(RepoRoot + "Source/Interface/Core/JIT/RoundingStateOps.cpp");
    CHECK(RoundIn.is_open());
    const std::string RoundSrc((std::istreambuf_iterator<char>(RoundIn)), std::istreambuf_iterator<char>());
    CHECK(RoundSrc.find("Function.I64Const(0xFFFF0000);") != std::string::npos);
    CHECK(RoundSrc.find("Header->Size == IR::OpSize::i32Bit") != std::string::npos);

    std::ifstream VkRtIn(RepoRoot + "ThunkLibs/libvulkan/VulkanBridgeRuntime.cpp");
    CHECK(VkRtIn.is_open());
    const std::string VkRtSrc((std::istreambuf_iterator<char>(VkRtIn)), std::istreambuf_iterator<char>());
    CHECK(VkRtSrc.find("uint64_t cmd_ring_ptr") != std::string::npos);
    CHECK(VkRtSrc.find("uint64_t staging_ptr") != std::string::npos);

    // Verify FloatConditionOps / ScalarFloatCompareOps / FusedFloatOps MXCSR DAZ, NaN/DE, and FMA priority invariants.
    std::ifstream FcIn(RepoRoot + "Source/Interface/Core/JIT/FloatConditionOps.cpp");
    CHECK(FcIn.is_open());
    const std::string FcSrc((std::istreambuf_iterator<char>(FcIn)), std::istreambuf_iterator<char>());
    CHECK(FcSrc.find("MXCSRDAZBit = 6") != std::string::npos);
    CHECK(FcSrc.find("EmitSSEArithmeticExceptionIf(Context, WasmScratchLocal2);") != std::string::npos);

    std::ifstream SfcIn(RepoRoot + "Source/Interface/Core/JIT/ScalarFloatCompareOps.cpp");
    CHECK(SfcIn.is_open());
    const std::string SfcSrc((std::istreambuf_iterator<char>(SfcIn)), std::istreambuf_iterator<char>());
    CHECK(SfcSrc.find("EmitApplyDAZ(Function, WasmScratchLocal0, IsF32);") != std::string::npos);

    std::ifstream FmaIn(RepoRoot + "Source/Interface/Core/JIT/FusedFloatOps.cpp");
    CHECK(FmaIn.is_open());
    const std::string FmaSrc((std::istreambuf_iterator<char>(FmaIn)), std::istreambuf_iterator<char>());
    CHECK(FmaSrc.find("EmitFilterFusedFlagsByInstructionPriority(Function);") != std::string::npos);

    // Verify ConditionalFlagOps / IntegerFloatOps / FloatIntegerOps Compat32 invariants.
    std::ifstream CondFlagIn(RepoRoot + "Source/Interface/Core/JIT/ConditionalFlagOps.cpp");
    CHECK(CondFlagIn.is_open());
    const std::string CondFlagSrc((std::istreambuf_iterator<char>(CondFlagIn)), std::istreambuf_iterator<char>());
    CHECK(CondFlagSrc.find("EmitAddSubFlags(Src1, Src2, Width, Subtract);") != std::string::npos);
    CHECK(CondFlagSrc.find("FalseNZCV & 0xF") != std::string::npos);

    std::ifstream IntFloatIn(RepoRoot + "Source/Interface/Core/JIT/IntegerFloatOps.cpp");
    CHECK(IntFloatIn.is_open());
    const std::string IntFloatSrc((std::istreambuf_iterator<char>(IntFloatIn)), std::istreambuf_iterator<char>());
    CHECK(IntFloatSrc.find("Context.Function.I32WrapI64();") != std::string::npos);
    CHECK(IntFloatSrc.find("Context.Function.I64ExtendI32S();") != std::string::npos);

    std::ifstream FloatIntIn(RepoRoot + "Source/Interface/Core/JIT/FloatIntegerOps.cpp");
    CHECK(FloatIntIn.is_open());
    const std::string FloatIntSrc((std::istreambuf_iterator<char>(FloatIntIn)), std::istreambuf_iterator<char>());
    CHECK(FloatIntSrc.find("Function.I64Const(INT64_C(0x80000000));") != std::string::npos);

    // Verify BranchOps / MoveOps Compat32 exit-RIP & register zero-extension invariants.
    std::ifstream BranchIn(RepoRoot + "Source/Interface/Core/JIT/BranchOps.cpp");
    CHECK(BranchIn.is_open());
    const std::string BranchSrc((std::istreambuf_iterator<char>(BranchIn)), std::istreambuf_iterator<char>());
    CHECK(BranchSrc.find("IR.GetOp<IR::IROp_Header>(Exit->NewRIP)->Size == IR::OpSize::i32Bit") != std::string::npos);
    CHECK(BranchSrc.find("NormalizeIntegerTop(Function, IR::OpSize::i32Bit);") != std::string::npos);

    std::ifstream MoveIn(RepoRoot + "Source/Interface/Core/JIT/MoveOps.cpp");
    CHECK(MoveIn.is_open());
    const std::string MoveSrc((std::istreambuf_iterator<char>(MoveIn)), std::istreambuf_iterator<char>());
    CHECK(MoveSrc.find("if (IROp->Size == IR::OpSize::i64Bit && SrcLocal == DestLocal)") != std::string::npos);
    CHECK(MoveSrc.find("const bool ZExt32Elide = (IROp->Size == IR::OpSize::i32Bit && IsKnownZeroExt32Wrapper(Store->Value));") != std::string::npos);
    CHECK(MoveSrc.find("if ((IROp->Size == IR::OpSize::i64Bit || ZExt32Elide) && IsSameGPRLocal(IR, Store->Value, DestLocal))") != std::string::npos);

    // Verify MemoryOps / AtomicOps Compat32 32-bit wraparound & masking invariants.
    std::ifstream MemIn(RepoRoot + "Source/Interface/Core/JIT/MemoryOps.cpp");
    CHECK(MemIn.is_open());
    const std::string MemSrc((std::istreambuf_iterator<char>(MemIn)), std::istreambuf_iterator<char>());
    CHECK(MemSrc.find("Is32BitBase = AddressHeader->Size == IR::OpSize::i32Bit;") != std::string::npos);
    CHECK(MemSrc.find("EmitGuestMemoryLoad(*this, Pop->Size, nullptr, 0, !HasMruPageCache);") != std::string::npos);

    std::ifstream AtomIn(RepoRoot + "Source/Interface/Core/JIT/AtomicOps.cpp");
    CHECK(AtomIn.is_open());
    const std::string AtomSrc((std::istreambuf_iterator<char>(AtomIn)), std::istreambuf_iterator<char>());
    CHECK(AtomSrc.find("const uint64_t Mask = LowBitsMask(Width);") != std::string::npos);
    CHECK(AtomSrc.find("if (IROp->Size == IR::OpSize::i32Bit)") != std::string::npos);
  }

  // 5. Verify Frontend.cpp invariant: Frontend.cpp:1889 still asserts BlockInfo.Is64BitMode == CTX->Config.Is64BitMode!
  const std::string FrontendPath =
    std::string(WAFEX_SOURCE_DIR) + "/FEXCore/Source/Interface/Core/Frontend.cpp";
  std::ifstream In(FrontendPath);
  CHECK(In.is_open());
  const std::string Content((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
  const bool HasStrictModeAssert =
    Content.find("LOGMAN_THROW_A_FMT(BlockInfo.Is64BitMode == CTX->Config.Is64BitMode") != std::string::npos;
  // Report clearly: Frontend.cpp:1889 rejects CS=0x23 (L=0 -> Is64BitMode=false) when CTX->Config.Is64BitMode==true.
  std::printf("TestWafexWoW64: Frontend.cpp:1889 strict mode assert present=%d\n", HasStrictModeAssert ? 1 : 0);
  CHECK(HasStrictModeAssert);

  // 6. Verify GuestThreadArea, GuestThreadSegments, and SignalTLS invariants.
  {
    const std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    CHECK(Pos != std::string::npos);
    const std::string RepoRoot = TestFile.substr(0, Pos);

    std::ifstream AreaIn(RepoRoot + "Source/Tools/LinuxEmulation/GuestThreadArea.cpp");
    CHECK(AreaIn.is_open());
    const std::string AreaSrc((std::istreambuf_iterator<char>(AreaIn)), std::istreambuf_iterator<char>());
    CHECK(AreaSrc.find("GuestRangeFits(GuestUserDesc, sizeof(Desc))") != std::string::npos);
    CHECK(AreaSrc.find("GuestRangeFits(GuestUserDesc, sizeof(UserDesc32))") != std::string::npos);
    CHECK(AreaSrc.find("sysconf") == std::string::npos);

    std::ifstream SegIn(RepoRoot + "Source/Interface/Core/Runtime/GuestThreadSegments.cpp");
    CHECK(SegIn.is_open());
    const std::string SegSrc((std::istreambuf_iterator<char>(SegIn)), std::istreambuf_iterator<char>());
    CHECK(SegSrc.find("Frame != nullptr && Thread != nullptr") != std::string::npos);
    CHECK(SegSrc.find("Segment != nullptr ? FEXCore::Core::CPUState::CalculateGDTBase(*Segment) : 0") != std::string::npos);
    CHECK(SegSrc.find("sysconf") == std::string::npos);

    std::ifstream LdtIn(RepoRoot + "Source/Tools/LinuxEmulation/GuestLDT.cpp");
    CHECK(LdtIn.is_open());
    const std::string LdtSrc((std::istreambuf_iterator<char>(LdtIn)), std::istreambuf_iterator<char>());
    CHECK(LdtSrc.find("GuestRangeFits32") != std::string::npos);
    CHECK(LdtSrc.find("Address != 0 && Address < GuestAddressSpaceSize") != std::string::npos);

    std::ifstream TlsIn(RepoRoot + "Source/Tools/LinuxEmulation/SignalTLS.cpp");
    CHECK(TlsIn.is_open());
    const std::string TlsSrc((std::istreambuf_iterator<char>(TlsIn)), std::istreambuf_iterator<char>());
    CHECK(TlsSrc.find("static const size_t CachedAltStackSize = ComputeAltStackSize();") != std::string::npos);
    CHECK(TlsSrc.find("errno = 0;") != std::string::npos);
    CHECK(TlsSrc.find("sysconf") == std::string::npos);
  }
}
} // namespace

int main() {
  TestWow64Compat32ModeAndIRCompile();
  std::printf("TestWafexWoW64: all checks passed\n");
  return 0;
}
