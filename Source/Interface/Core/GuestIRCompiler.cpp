// SPDX-License-Identifier: MIT
#include "GuestIRCompiler.h"
#include <FEXCore/Core/GuestState.h>

#include "Common/HostFeatures.h"
#include "Interface/Context/Context.h"
#include "Interface/Core/CodeManager.h"
#include "Interface/Core/Runtime/PersistentBlockCache.h"
#include "Interface/Core/Frontends/GuestFrontend.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/IR/IREmitter.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/PassManager.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/HLE/SyscallHandler.h>
#include <FEXCore/IR/IR.h>

#include "Interface/IR/WasmPasses.h"

#include <cstddef>
#include <cstring>
#include <optional>
#include <sys/mman.h>
#include <utility>
#include <vector>

#if !defined(ARCHITECTURE_wasm64)
namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
} // namespace FEX
#endif

#if defined(WAFEX_GUEST_IR_PROVIDE_STUBS)
namespace FEXCore::CPU {
bool AccessWasmGuestIntegerStore(uint64_t, uint64_t, FEXCore::Core::CpuStateFrame*, uint32_t, bool) {
  return false;
}
} // namespace FEXCore::CPU
#endif

namespace Wafex::GuestIR {

namespace {
class DummySignalDelegator final : public FEXCore::SignalDelegator {};

class DummySyscallHandler final : public FEXCore::HLE::SyscallHandler {
public:
  struct MappedRange {
    uint64_t Base {0};
    uint64_t Size {0};
  };
  std::vector<MappedRange> Ranges;

  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t Address) override {
    for (const auto& R : Ranges) {
      if (Address >= R.Base && Address - R.Base < R.Size) {
        return {R.Base, R.Size, false};
      }
    }
    return {0, 0, false};
  }
  std::optional<FEXCore::ExecutableFileSectionInfo>
  LookupExecutableFileSection(FEXCore::Core::InternalThreadState*, uint64_t) override {
    return std::nullopt;
  }
};

void CollectIRTelemetry(const FEXCore::IR::IRListView& IR, IRPassTelemetry& Out, bool IsPost) {
  uint32_t SubNZCV = 0;
  uint32_t AddWithFlags = 0;
  uint32_t NZCVSelect = 0;
  uint32_t LoadContext = 0;
  uint32_t WasmBitSelect = 0;
  uint32_t WasmExtendALU = 0;
  uint32_t WasmMinMax = 0;
  uint32_t WasmAbs = 0;
  uint32_t WasmThreeWayCmp = 0;
  uint32_t WasmXorMul = 0;
  uint32_t WasmMaskALU = 0;
  uint32_t TotalOps = 0;

  for (auto [BlockNode, BlockHeader] : IR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : IR.GetCode(BlockNode)) {
      (void)CodeNode;
      ++TotalOps;
      switch (Op->Op) {
      case FEXCore::IR::IROps::OP_SUBNZCV: ++SubNZCV; break;
      case FEXCore::IR::IROps::OP_ADDWITHFLAGS: ++AddWithFlags; break;
      case FEXCore::IR::IROps::OP_NZCVSELECT: ++NZCVSelect; break;
      case FEXCore::IR::IROps::OP_LOADCONTEXT: ++LoadContext; break;
      case FEXCore::IR::IROps::OP_WASMBITSELECT: ++WasmBitSelect; break;
      case FEXCore::IR::IROps::OP_WASMEXTENDALU: ++WasmExtendALU; break;
      case FEXCore::IR::IROps::OP_WASMMINMAX: ++WasmMinMax; break;
      case FEXCore::IR::IROps::OP_WASMABS: ++WasmAbs; break;
      case FEXCore::IR::IROps::OP_WASMTHREEWAYCMP: ++WasmThreeWayCmp; break;
      case FEXCore::IR::IROps::OP_WASMXORMUL: ++WasmXorMul; break;
      case FEXCore::IR::IROps::OP_WASMMASKALU: ++WasmMaskALU; break;
      default: break;
      }
    }
  }

  if (!IsPost) {
    Out.PreBlockCount = IR.GetHeader()->BlockCount;
    Out.PreSubNZCVCount = SubNZCV;
    Out.PreAddWithFlagsCount = AddWithFlags;
    Out.PreNZCVSelectCount = NZCVSelect;
    Out.PreLoadContextCount = LoadContext;
    Out.PreTotalOps = TotalOps;
  } else {
    Out.PostBlockCount = IR.GetHeader()->BlockCount;
    Out.PostSubNZCVCount = SubNZCV;
    Out.PostAddWithFlagsCount = AddWithFlags;
    Out.PostNZCVSelectCount = NZCVSelect;
    Out.PostLoadContextCount = LoadContext;
    Out.PostTotalOps = TotalOps;
    Out.PostWasmBitSelectCount = WasmBitSelect;
    Out.PostWasmExtendALUCount = WasmExtendALU;
    Out.PostWasmMinMaxCount = WasmMinMax;
    Out.PostWasmAbsCount = WasmAbs;
    Out.PostWasmThreeWayCmpCount = WasmThreeWayCmp;
    Out.PostWasmXorMulCount = WasmXorMul;
    Out.PostWasmMaskALUCount = WasmMaskALU;
    Out.PostRA = IR.PostRA();
  }
}
} // namespace

struct GuestIRCompiler::Impl {
  struct HostMapping {
    uint64_t BasePC {0};
    size_t CodeSize {0};
    void* MapAddr {nullptr};
    size_t MapLen {0};
  };

  DummySignalDelegator SignalDelegator;
  DummySyscallHandler SyscallHandler;
  fextl::unique_ptr<FEXCore::Context::Context> Context;
  FEXCore::Context::ContextImpl* CtxImpl {nullptr};
  FEXCore::Core::InternalThreadState* Thread {nullptr};
  std::vector<HostMapping> HostMappings;
  bool X86GdtInitialized {false};

  bool EnsureMappedX86Region(uint64_t BasePC, const uint8_t* Code, size_t CodeSize, std::string& OutError) {
    for (const auto& M : HostMappings) {
      if (M.BasePC == BasePC && M.CodeSize >= CodeSize) {
        return true;
      }
    }
    const uint64_t PageBase = BasePC & ~4095ULL;
    const uint64_t PageEnd = (BasePC + CodeSize + 4095ULL) & ~4095ULL;
    const size_t MapLen = static_cast<size_t>(PageEnd - PageBase);
    void* Mapped = mmap(reinterpret_cast<void*>(PageBase), MapLen, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (Mapped == MAP_FAILED) {
      OutError = "mmap(MAP_FIXED_NOREPLACE) failed for x86_64 guest region";
      return false;
    }
    std::memcpy(reinterpret_cast<void*>(BasePC), Code, CodeSize);
    HostMappings.push_back({BasePC, CodeSize, Mapped, MapLen});
    SyscallHandler.Ranges.push_back({BasePC, CodeSize});
    return true;
  }

  void EnsureX86Gdt() {
    if (X86GdtInitialized || !Thread || !Thread->CurrentFrame) return;
    static FEXCore::Core::CPUState::gdt_segment GDT[32] {};
    auto* Frame = Thread->CurrentFrame;
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = GDT;
    Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = GDT;
    Frame->State.cs_idx = FEXCore::Core::CPUState::DEFAULT_USER_CS << 3;
    auto* CodeSegment = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame->State, Frame->State.cs_idx);
    FEXCore::Core::CPUState::SetGDTBase(CodeSegment, 0);
    FEXCore::Core::CPUState::SetGDTLimit(CodeSegment, 0xfffff);
    Frame->State.cs_cached = FEXCore::Core::CPUState::CalculateGDTBase(*CodeSegment);
    CodeSegment->L = 1;
    CodeSegment->D = 0;
    X86GdtInitialized = true;
  }

  Impl() {
    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::Config::Set(FEXCore::Config::CONFIG_SMCCHECKS, "0");
    FEXCore::HostFeatures HostFeatures = FEX::FetchHostFeatures();
#if !defined(ARCHITECTURE_wasm64)
    FEX::ApplyWasmHostFeatures(HostFeatures);
#endif
    HostFeatures.SupportsCodeByteValidation = false;
    Context = FEXCore::Context::Context::CreateNewContext(HostFeatures);
    Context->SetSignalDelegator(&SignalDelegator);
    Context->SetSyscallHandler(&SyscallHandler);
    if (Context->InitCore()) {
      CtxImpl = static_cast<FEXCore::Context::ContextImpl*>(Context.get());
      Thread = Context->CreateThread();
      if (Thread && Thread->PassManager) {
        FEXCore::CPU::Wasm64::ConfigureWasmPasses(*Thread->PassManager);
      }
    }
  }

  ~Impl() {
    for (const auto& M : HostMappings) {
      if (M.MapAddr && M.MapAddr != MAP_FAILED) {
        munmap(M.MapAddr, M.MapLen);
      }
    }
    if (Context && Thread) {
      Context->DestroyThread(Thread);
      Thread = nullptr;
    }
    Context.reset();
    FEXCore::Config::Shutdown();
  }

  bool CompileSingleRegionIR(
      FEXCore::GuestArch Arch,
      const GuestRegionSpec& Region,
      const FEXCore::CPU::WasmSystemImports& Imports,
      uint32_t& OutDecodedInsns,
      IRPassTelemetry* OutTelemetry,
      FEXCore::CPU::Wasm64IRCompileResult& OutCompilation,
      std::string& OutError) {
    if (!Region.Code || Region.CodeSize == 0) {
      OutError = "Empty guest code buffer";
      return false;
    }
    if (Arch == FEXCore::GuestArch::Unknown || Arch == FEXCore::GuestArch::X86_32) {
      OutError = "Unsupported guest architecture in GuestIRCompiler";
      return false;
    }

    if (Arch == FEXCore::GuestArch::X86_64) {
      if (!EnsureMappedX86Region(Region.BasePC, Region.Code, Region.CodeSize, OutError)) {
        return false;
      }
      EnsureX86Gdt();
      Thread->CurrentFrame->State.rip = Region.EntryPC;
      Thread->FrontendDecoder->SetupDecodeInstructionsAtEntry(Thread, Region.EntryPC, Region.MaxInstructions);
      auto Generated = CtxImpl->GenerateIR(Thread, Region.EntryPC, false, Region.MaxInstructions);
      if (!Generated.IRView || !Generated.IRView->PostRA()) {
        OutError = "X86_64 GenerateIR did not produce postRA IR view";
        return false;
      }
      OutDecodedInsns = static_cast<uint32_t>(Generated.TotalInstructions);
      if (OutTelemetry) {
        CollectIRTelemetry(*Generated.IRView, *OutTelemetry, true);
      }
      OutCompilation = FEXCore::CPU::CompileWasm64IR(
          *Generated.IRView, Region.EntryPC, false, std::nullopt, Imports, FEXCore::IR::OpSize::i64Bit);
      return true;
    }

    FEXCore::IR::OpDispatchBuilder Emitter {CtxImpl, Thread};
    Emitter.ResetWorkingList();

    OutDecodedInsns = 0;
    FEXCore::Frontend::Arm64SpeculativeCalleeHook Arm64SpecHook {};
    const FEXCore::Frontend::Arm64SpeculativeCalleeHook* Arm64SpecHookPtr = nullptr;
    struct Arm64SpecHookCtx {
      const uint8_t* Code {nullptr};
      size_t CodeSize {0};
      uint64_t BasePC {0};
      uint64_t SpecLeafTarget {0};
      const std::vector<std::pair<uint32_t, uint64_t>>* LiveSpecGPRs {nullptr};
    } SpecCtx {Region.Code, Region.CodeSize, Region.BasePC, 0, &Region.LiveSpecGPRs};

    if (Arch == FEXCore::GuestArch::Arm64) {
      auto ReadU32 = [&](uint64_t Addr, uint32_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 4 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 4);
        return true;
      };
      for (uint64_t Cand : Region.AllowedIndirectTargets) {
        if (Cand == 0 || Cand == Region.EntryPC || (Cand & 3ULL) != 0 ||
            Cand < Region.BasePC || Cand + 4 > Region.BasePC + Region.CodeSize) {
          continue;
        }
        bool HasBody = false;
        bool IsPureLeaf = false;
        for (uint32_t I = 0; I < 16; ++I) {
          uint32_t Insn = 0;
          if (!ReadU32(Cand + static_cast<uint64_t>(I) * 4ULL, Insn)) break;
          if (Insn == 0xD65F03C0u) { // RET x30
            IsPureLeaf = HasBody;
            break;
          }
          // Reject branches/calls/svc and X30-clobbering insns inside pure leaf candidate
          const bool IsBranchOrSys =
              (Insn & 0xFC000000u) == 0x94000000u || (Insn & 0xFC000000u) == 0x14000000u ||
              (Insn & 0xFF000010u) == 0x54000000u || (Insn & 0x7E000000u) == 0x34000000u ||
              (Insn & 0x7E000000u) == 0x36000000u || (Insn & 0xFFFFFC1Fu) == 0xD61F0000u ||
              (Insn & 0xFFFFFC1Fu) == 0xD63F0000u || (Insn & 0xFFFFFC1Fu) == 0xD65F0000u ||
              (Insn & 0xFFE0001Fu) == 0xD4000001u;
          const bool ClobbersX30 =
              (Insn & 31u) == 30u ||
              (((Insn >> 27) & 7u) == 5u && ((Insn >> 22) & 1u) == 1u && ((Insn >> 10) & 31u) == 30u);
          if (IsBranchOrSys || ClobbersX30) {
            break;
          }
          HasBody = true;
        }
        if (IsPureLeaf) {
          SpecCtx.SpecLeafTarget = Cand;
          break;
        }
      }
      Arm64SpecHook.UserData = &SpecCtx;
      Arm64SpecHook.ReadGuestCode = [](void* UserData, uint64_t GuestAddr, uint8_t* Dst, size_t Size) -> bool {
        const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
        if (!Ctx || !Ctx->Code || GuestAddr < Ctx->BasePC || GuestAddr + Size > Ctx->BasePC + Ctx->CodeSize) {
          return false;
        }
        std::memcpy(Dst, Ctx->Code + (GuestAddr - Ctx->BasePC), Size);
        return true;
      };
      if (SpecCtx.SpecLeafTarget != 0 || !Region.LiveSpecGPRs.empty()) {
        Arm64SpecHook.ReadGuestGPR = [](void* UserData, uint32_t RegIdx) -> uint64_t {
          const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
          if (!Ctx || RegIdx >= 30) return 0ULL;
          if (Ctx->LiveSpecGPRs) {
            for (const auto& [Idx, Val] : *Ctx->LiveSpecGPRs) {
              if (Idx == RegIdx) return Val;
            }
          }
          return Ctx->SpecLeafTarget;
        };
      }
      Arm64SpecHookPtr = &Arm64SpecHook;
    } else if (Arch == FEXCore::GuestArch::RiscV64 || Arch == FEXCore::GuestArch::RiscV32) {
      auto ReadU16RV = [&](uint64_t Addr, uint16_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 2 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 2);
        return true;
      };
      auto ReadU32RV = [&](uint64_t Addr, uint32_t& Out) -> bool {
        if (Addr < Region.BasePC || Addr + 4 > Region.BasePC + Region.CodeSize) {
          return false;
        }
        std::memcpy(&Out, Region.Code + (Addr - Region.BasePC), 4);
        return true;
      };
      for (uint64_t Cand : Region.AllowedIndirectTargets) {
        if (Cand == 0 || Cand == Region.EntryPC || (Cand & 1ULL) != 0 ||
            Cand < Region.BasePC || Cand + 2 > Region.BasePC + Region.CodeSize) {
          continue;
        }
        bool HasBody = false;
        bool IsPureLeaf = false;
        uint64_t ScanPC = Cand;
        for (uint32_t I = 0; I < 16; ++I) {
          uint16_t Low = 0;
          if (!ReadU16RV(ScanPC, Low)) break;
          if ((Low & 3u) != 3u) {
            const uint32_t Q = Low & 3u;
            const uint32_t Funct3 = (Low >> 13) & 7u;
            if (Q == 2u && Funct3 == 4u && ((Low >> 2) & 0x1Fu) == 0u) {
              IsPureLeaf = HasBody && (Low == 0x8082u);
              break;
            }
            if ((Q == 1u && (Funct3 == 1u || Funct3 == 5u || Funct3 == 6u || Funct3 == 7u)) ||
                ((Q == 1u || Q == 2u) && ((Low >> 7) & 0x1Fu) == 1u)) {
              break;
            }
            HasBody = true;
            ScanPC += 2;
          } else {
            uint32_t W = 0;
            if (!ReadU32RV(ScanPC, W)) break;
            const uint32_t Op = W & 0x7Fu;
            if (Op == 0x67u || Op == 0x73u) {
              IsPureLeaf = HasBody && (W == 0x00008067u);
              break;
            }
            if (Op == 0x6Fu || Op == 0x63u ||
                (Op != 0x23u && Op != 0x27u && Op != 0x0Fu && ((W >> 7) & 0x1Fu) == 1u)) {
              break;
            }
            HasBody = true;
            ScanPC += 4;
          }
        }
        if (IsPureLeaf) {
          SpecCtx.SpecLeafTarget = Cand;
          break;
        }
      }
      Arm64SpecHook.UserData = &SpecCtx;
      Arm64SpecHook.ReadGuestCode = [](void* UserData, uint64_t GuestAddr, uint8_t* Dst, size_t Size) -> bool {
        const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
        if (!Ctx || !Ctx->Code || GuestAddr < Ctx->BasePC || GuestAddr + Size > Ctx->BasePC + Ctx->CodeSize) {
          return false;
        }
        std::memcpy(Dst, Ctx->Code + (GuestAddr - Ctx->BasePC), Size);
        return true;
      };
      if (SpecCtx.SpecLeafTarget != 0 || !Region.LiveSpecGPRs.empty()) {
        Arm64SpecHook.ReadGuestGPR = [](void* UserData, uint32_t RegIdx) -> uint64_t {
          const auto* Ctx = static_cast<const Arm64SpecHookCtx*>(UserData);
          if (!Ctx || RegIdx == 0 || RegIdx >= 32) return 0ULL;
          if (Ctx->LiveSpecGPRs) {
            for (const auto& [Idx, Val] : *Ctx->LiveSpecGPRs) {
              if (Idx == RegIdx) return Val;
            }
          }
          return Ctx->SpecLeafTarget;
        };
      }
      Arm64SpecHookPtr = &Arm64SpecHook;
    }

    if (!FEXCore::Frontend::DecodeGuestRegion(
            Arch, Emitter, Region.Code, Region.CodeSize, Region.BasePC, Region.EntryPC,
            Region.MaxInstructions, Region.IsThumb, OutDecodedInsns, Arm64SpecHookPtr)) {
      OutError = "Frontend IR emission failed";
      return false;
    }

    if (OutTelemetry) {
      CollectIRTelemetry(Emitter.ViewIR(), *OutTelemetry, false);
    }

    // Run FEXCore PassManager (ConfigureWasmPasses + RA) with non-x86 pruning.
    Thread->PassManager->Run(&Emitter, /*IsX86Guest=*/false);

    const FEXCore::IR::IRListView PostIR = Emitter.ViewIR();
    if (OutTelemetry) {
      CollectIRTelemetry(PostIR, *OutTelemetry, true);
    }
    if (!PostIR.PostRA()) {
      OutError = "PassManager did not produce PostRA IR";
      return false;
    }

    const FEXCore::IR::OpSize AddrSize =
        (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64)
            ? FEXCore::IR::OpSize::i64Bit
            : FEXCore::IR::OpSize::i32Bit;

    OutCompilation = FEXCore::CPU::CompileWasm64IR(
        PostIR, Region.EntryPC, false, std::nullopt, Imports, AddrSize);
    return true;
  }
};

GuestIRCompiler::GuestIRCompiler() : Impl_(std::make_unique<Impl>()) {}
GuestIRCompiler::~GuestIRCompiler() = default;

namespace {

struct BatchCaptureState {
  std::vector<uint8_t> ModuleBytes;
  uint64_t NextSlot {1};
  size_t ExpectedCount {0};

  static bool Commit(void* UserData, uint32_t, const uint8_t* ModuleBytes, size_t Size,
                     uint64_t* TableSlots, size_t FunctionCount) {
    auto* Self = static_cast<BatchCaptureState*>(UserData);
    if (!Self || !ModuleBytes || Size == 0 || FunctionCount != Self->ExpectedCount) {
      return false;
    }
    Self->ModuleBytes.assign(ModuleBytes, ModuleBytes + Size);
    for (size_t i = 0; i < FunctionCount; ++i) {
      TableSlots[i] = Self->NextSlot++;
    }
    return true;
  }
};
} // namespace

GuestIRCompileResult GuestIRCompiler::CompileRegion(
    FEXCore::GuestArch Arch,
    const uint8_t* Code,
    size_t CodeSize,
    uint64_t BasePC,
    uint64_t EntryPC,
    uint32_t MaxInstructions,
    bool IsThumb,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    std::span<const std::pair<uint32_t, uint64_t>> LiveSpecGPRs) {
  GuestIRCompileResult Result;
  Result.Arch = Arch;
  Result.EntryPC = EntryPC;

  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
  }

  static const bool UseRelaxedFma = []() {
    const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
    return !(DisableFma && DisableFma[0] == '1');
  }();

  // Optional cross-execve persistent block cache (enabled via WAFEX_PERSISTENT_BLOCK_CACHE_DIR).
  // Key covers every input determining the emitted self-contained Wasm64 bytes.
  auto& BlockCache = FEXCore::CPU::PersistentBlockCache::Default();
  const bool CacheActive = BlockCache.Enabled() && Code != nullptr && CodeSize > 0;
  uint64_t CacheKeyHi = 0;
  uint64_t CacheKeyLo = 0;
  if (CacheActive) {
    auto MixU64 = [](uint64_t H, uint64_t V) noexcept {
      for (int I = 0; I < 8; ++I) {
        H ^= (V >> (I * 8)) & 0xFFULL;
        H *= 0x100000001B3ULL;
      }
      return H;
    };
    constexpr auto HashCString = [](const char* S, uint64_t Seed) noexcept -> uint64_t {
      uint64_t H = Seed;
      for (; *S != '\0'; ++S) {
        H ^= static_cast<uint8_t>(*S);
        H *= 0x100000001B3ULL;
      }
      return H;
    };
    constexpr uint64_t WafexCodegenAbiVersion = 1ULL;
    constexpr uint64_t WafexCodegenFingerprint =
        HashCString(__TIME__, HashCString(__DATE__, 0xCBF29CE484222325ULL ^ WafexCodegenAbiVersion));
    const uint64_t CodeSpanHashHi = FEXCore::CPU::PersistentBlockCache::HashBytes64(
        std::span<const uint8_t>{Code, CodeSize}, 0xCBF29CE484222325ULL);
    const uint64_t CodeSpanHashLo = FEXCore::CPU::PersistentBlockCache::HashBytes64(
        std::span<const uint8_t>{Code, CodeSize}, 0x84222325CBF29CE4ULL);
    const uint64_t OptionFlags =
        (IsThumb ? 1ULL : 0ULL) |
        (EnableTailChaining ? 2ULL : 0ULL) |
        (UseRelaxedFma ? 4ULL : 0ULL) |
        (1ULL << 3); // DirectFlatGuestMemory | NativeFloatMath fingerprint
    CacheKeyHi = MixU64(MixU64(MixU64(MixU64(CodeSpanHashHi, WafexCodegenFingerprint), BasePC), EntryPC),
                        static_cast<uint64_t>(CodeSize));
    CacheKeyLo = MixU64(MixU64(MixU64(MixU64(CodeSpanHashLo, WafexCodegenAbiVersion), MemoryPages), MaxInstructions),
                        OptionFlags);
    // Mix speculative LiveSpecGPRs (sorted deterministically) and any AllowedIndirectTargets.
    // CompileRegion does not populate AllowedIndirectTargets today, but hashing Spec keeps the
    // key sound if callers extend CompileRegion later.
    if (!LiveSpecGPRs.empty()) {
      std::vector<std::pair<uint32_t, uint64_t>> SortedSpec(LiveSpecGPRs.begin(), LiveSpecGPRs.end());
      std::sort(SortedSpec.begin(), SortedSpec.end());
      CacheKeyHi = MixU64(CacheKeyHi, static_cast<uint64_t>(SortedSpec.size()));
      for (const auto& [Reg, Val] : SortedSpec) {
        CacheKeyHi = MixU64(CacheKeyHi, Reg);
        CacheKeyLo = MixU64(CacheKeyLo, Val);
      }
    }
    const uint64_t SpecLeafCount = 0; // CompileRegion never sets SpecCtx.SpecLeafTarget outside AllowedIndirectTargets
    CacheKeyLo = MixU64(CacheKeyLo, SpecLeafCount);
    if (BlockCache.Lookup(CacheKeyHi, CacheKeyLo, static_cast<uint32_t>(Arch), Result.WasmModuleBytes)) {
      Result.Success = true;
      return Result;
    }
  }

  CodeEmitter::ModuleConfig Cfg {CodeEmitter::TableIndexWidth::I64};
  CodeEmitter::ModuleBuilder Builder {Cfg};
  if (!Builder.ImportSharedMemory64("env", "memory", MemoryPages, MemoryPages)) {
    Result.Error = "Failed to define shared memory64 import";
    return Result;
  }
  const uint32_t BlockTypeIdx = Builder.GetOrAddType(CodeEmitter::BlockABIType());

  FEXCore::CPU::WasmSystemImports Imports {};
  Imports.DirectFlatGuestMemory = true;
  Imports.NativeFloatMath = true;
  Imports.UseRelaxedFma = UseRelaxedFma;
  if (EnableTailChaining) {
    if (!Builder.TryImportTable("env", "__indirect_function_table", 0)) {
      Result.Error = "Failed to import shared table64";
      return Result;
    }
    const auto ResolveIdx = Builder.TryImportFunction("env", "WafexResolveTailTarget", BlockTypeIdx);
    if (!ResolveIdx) {
      Result.Error = "Failed to import WafexResolveTailTarget";
      return Result;
    }
    Imports.ResolveTailTarget = *ResolveIdx;
    Imports.TailBlockType = BlockTypeIdx;
    Imports.DirectFunctionBaseIndex = *ResolveIdx + 1;
    if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64 ||
        Arch == FEXCore::GuestArch::X86_64) {
      Imports.InlineArm64GetpidOffset =
          offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
      Imports.InlineGetpidResultReg = (Arch == FEXCore::GuestArch::RiscV64) ? 10u : 0u;
      if (Arch == FEXCore::GuestArch::X86_64) {
        Imports.InlineGetpidNrOffset =
            offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
        Imports.InlineGetpidNr = 39;
        Imports.InlineGetpidRipAdvance = 2;
      }
    }
  }

  GuestRegionSpec Spec {Code, CodeSize, BasePC, EntryPC, MaxInstructions, IsThumb};
  Spec.LiveSpecGPRs.assign(LiveSpecGPRs.begin(), LiveSpecGPRs.end());
  FEXCore::CPU::Wasm64IRCompileResult Compilation;
  if (!Impl_->CompileSingleRegionIR(
          Arch, Spec, Imports,
          Result.DecodedInstructions, &Result.Telemetry, Compilation, Result.Error)) {
    return Result;
  }

  const uint32_t FuncIdx = Builder.AddFunction(BlockTypeIdx);
  if (!Builder.ExportFunction(FuncIdx, CodeEmitter::WasmName {"run"})) {
    Result.Error = "Failed to export run function";
    return Result;
  }
  const CodeEmitter::WasmFunctionBody Body {
      Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
  if (!Builder.SetCodeBody(FuncIdx, Body)) {
    Result.Error = "Failed to set compiled Wasm64 body";
    return Result;
  }
  for (const auto& Helper : Compilation.InternalHelpers) {
    const uint32_t HelperTypeIdx = Builder.GetOrAddType(Helper.Type);
    const uint32_t HelperIdx = Builder.AddFunction(HelperTypeIdx);
    const CodeEmitter::WasmFunctionBody HelperBody {Helper.Body.data(), Helper.Body.size()};
    if (!Builder.SetCodeBody(HelperIdx, HelperBody)) {
      Result.Error = "Failed to set compiled Wasm64 internal helper body";
      return Result;
    }
  }

  const auto ModuleVec = Builder.Finalize();
  Result.WasmModuleBytes.assign(ModuleVec.begin(), ModuleVec.end());
  if (CacheActive) {
    (void)BlockCache.Store(CacheKeyHi, CacheKeyLo, static_cast<uint32_t>(Arch), Result.WasmModuleBytes);
  }
  Result.Success = true;
  return Result;
}

GuestBatchCompileResult GuestIRCompiler::CompileBatchRegions(
    FEXCore::GuestArch Arch,
    std::span<const GuestRegionSpec> Regions,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    bool EnableDirectModuleCalls,
    bool StaticAOT,
    bool AllowSkipFailed) {
  GuestBatchCompileResult Result;
  Result.Arch = Arch;
  Result.RegionCount = static_cast<uint32_t>(Regions.size());

  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
  }
  if (Regions.empty()) {
    Result.Error = "Empty batch region list";
    return Result;
  }

  BatchCaptureState Capture;

  FEXCore::CPU::BatchModuleCodeManager::Config MgrCfg;
  MgrCfg.BlocksPerGeneration = static_cast<uint32_t>(Regions.size());
  MgrCfg.MaximumMemoryPages = MemoryPages;
  MgrCfg.Commit = BatchCaptureState::Commit;
  MgrCfg.UserData = &Capture;
  if (EnableTailChaining) {
    FEXCore::CPU::BatchModuleCodeManager::FunctionImport TailImport;
    TailImport.Module = CodeEmitter::WasmName{"env"};
    TailImport.Field = CodeEmitter::WasmName{"WafexResolveTailTarget"};
    TailImport.Type = CodeEmitter::BlockABIType();
    MgrCfg.FunctionImports.push_back(TailImport);
  }

  FEXCore::CPU::WasmSystemImports BaseImports {};
  BaseImports.DirectFlatGuestMemory = true;
  BaseImports.NativeFloatMath = true;
  {
    static const bool UseRelaxedFma = []() {
      const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
      return !(DisableFma && DisableFma[0] == '1');
    }();
    BaseImports.UseRelaxedFma = UseRelaxedFma;
  }
  BaseImports.OmitDirectModuleEpochCheck = EnableTailChaining && EnableDirectModuleCalls && StaticAOT;

  uint32_t InitialDefinedIdx = 0;
  {
    FEXCore::CPU::BatchModuleCodeManager ProbeMgr{MgrCfg};
    InitialDefinedIdx = ProbeMgr.NextDefinedFunctionIndex().value_or(0);
    if (EnableTailChaining) {
      BaseImports.ResolveTailTarget = ProbeMgr.FindFunctionImport("env", "WafexResolveTailTarget");
      BaseImports.TailBlockType = ProbeMgr.TailBlockTypeIndex();
      if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64 ||
          Arch == FEXCore::GuestArch::X86_64) {
        BaseImports.InlineArm64GetpidOffset =
            offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
        BaseImports.InlineGetpidResultReg = (Arch == FEXCore::GuestArch::RiscV64) ? 10u : 0u;
        if (Arch == FEXCore::GuestArch::X86_64) {
          BaseImports.InlineGetpidNrOffset =
              offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
          BaseImports.InlineGetpidNr = 39;
          BaseImports.InlineGetpidRipAdvance = 2;
        }
      }
    }
  }

  std::vector<GuestRegionSpec> ActiveRegions;
  std::vector<uint32_t> ActiveIndices;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectTargets;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectReturnTargets;
  std::vector<size_t> ExpectedHelperCounts;
  if (AllowSkipFailed || (EnableDirectModuleCalls && Regions.size() > 1)) {
    ActiveRegions.reserve(Regions.size());
    ActiveIndices.reserve(Regions.size());
    DirectTargets.reserve(Regions.size());
    ExpectedHelperCounts.reserve(Regions.size());
    uint32_t NextIdx = InitialDefinedIdx;
    for (uint32_t idx = 0; idx < Regions.size(); ++idx) {
      const auto& Region = Regions[idx];
      FEXCore::CPU::WasmSystemImports Pass1Imports = BaseImports;
      Pass1Imports.DirectFunctionBaseIndex = NextIdx;
      uint32_t Decoded = 0;
      FEXCore::CPU::Wasm64IRCompileResult Pass1Comp;
      std::string RegionErr;
      if (!Impl_->CompileSingleRegionIR(
              Arch, Region, Pass1Imports,
              Decoded, nullptr, Pass1Comp, RegionErr) ||
          Pass1Comp.FunctionBody.empty()) {
        if (AllowSkipFailed) {
          ++Result.SkippedRegions;
          continue;
        }
        Result.Error = RegionErr.empty() ? "Batch region compilation failed" : std::move(RegionErr);
        return Result;
      }
      ActiveRegions.push_back(Region);
      ActiveIndices.push_back(idx);
      if (EnableDirectModuleCalls) {
        DirectTargets.push_back({Region.EntryPC, NextIdx});
        if (Region.IsReturnTarget) {
          DirectReturnTargets.push_back({Region.EntryPC, NextIdx});
        }
      }
      ExpectedHelperCounts.push_back(Pass1Comp.InternalHelpers.size());
      NextIdx += 1u + static_cast<uint32_t>(Pass1Comp.InternalHelpers.size());
    }
    if (ActiveRegions.empty()) {
      Result.Error = "All regions failed compilation";
      return Result;
    }
    if (EnableDirectModuleCalls && ActiveRegions.size() > 1) {
      std::sort(DirectReturnTargets.begin(), DirectReturnTargets.end(),
                [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
      BaseImports.DirectModuleTargets = DirectTargets;
      BaseImports.DirectModuleReturnTargets = DirectReturnTargets;
    } else {
      DirectTargets.clear();
      DirectReturnTargets.clear();
    }
  } else {
    ActiveRegions.assign(Regions.begin(), Regions.end());
    ActiveIndices.resize(Regions.size());
    for (uint32_t idx = 0; idx < Regions.size(); ++idx) {
      ActiveIndices[idx] = idx;
    }
  }

  Result.RegionCount = static_cast<uint32_t>(ActiveRegions.size());
  Capture.ExpectedCount = ActiveRegions.size();
  MgrCfg.BlocksPerGeneration = static_cast<uint32_t>(ActiveRegions.size());
  FEXCore::CPU::BatchModuleCodeManager Manager{MgrCfg};
  const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();

  Result.DecodedInstructions.reserve(ActiveRegions.size());
  for (size_t i = 0; i < ActiveRegions.size(); ++i) {
    const auto& Region = ActiveRegions[i];
    FEXCore::CPU::WasmSystemImports RegionImports = BaseImports;
    RegionImports.DirectFunctionBaseIndex = Manager.NextDefinedFunctionIndex();
    std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredReturnTargets;
    if (!Region.AllowedReturnTargets.empty() && !DirectReturnTargets.empty()) {
      for (const auto& T : DirectReturnTargets) {
        if (std::find(Region.AllowedReturnTargets.begin(), Region.AllowedReturnTargets.end(), T.GuestRIP) !=
            Region.AllowedReturnTargets.end()) {
          FilteredReturnTargets.push_back(T);
        }
      }
      RegionImports.DirectModuleReturnTargets = FilteredReturnTargets;
    }
    std::vector<FEXCore::CPU::WasmDirectModuleTarget> FilteredIndirectTargets;
    if (!Region.AllowedIndirectTargets.empty() && !DirectTargets.empty()) {
      for (const auto& T : DirectTargets) {
        if (std::find(Region.AllowedIndirectTargets.begin(), Region.AllowedIndirectTargets.end(), T.GuestRIP) !=
            Region.AllowedIndirectTargets.end()) {
          FilteredIndirectTargets.push_back(T);
          if (FilteredIndirectTargets.size() >= 4) break;
        }
      }
      std::sort(FilteredIndirectTargets.begin(), FilteredIndirectTargets.end(),
                [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
      RegionImports.DirectModuleIndirectTargets = FilteredIndirectTargets;
    }

    uint32_t Decoded = 0;
    FEXCore::CPU::Wasm64IRCompileResult Compilation;
    if (!Impl_->CompileSingleRegionIR(
            Arch, Region, RegionImports,
            Decoded, nullptr, Compilation, Result.Error)) {
      return Result;
    }
    if (!ExpectedHelperCounts.empty() && Compilation.InternalHelpers.size() != ExpectedHelperCounts[i]) {
      Result.Error = "Internal helper count changed between batch pass 1 and pass 2";
      return Result;
    }
    Result.DecodedInstructions.push_back(Decoded);

    std::vector<FEXCore::CPU::WasmInternalHelper> Helpers;
    Helpers.reserve(Compilation.InternalHelpers.size());
    for (const auto& Helper : Compilation.InternalHelpers) {
      Helpers.push_back({
          Helper.Type,
          {Helper.Body.data(), Helper.Body.size()},
          std::span<const CodeEmitter::BranchHint>{Helper.BranchHints},
      });
    }

    const CodeEmitter::WasmFunctionBody Body {
        Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
    const auto Handle = Manager.CreateFunction(
        Body, BlockType, nullptr, std::span<const uint32_t>{Compilation.UsedImports},
        std::span<const FEXCore::CPU::WasmInternalHelper>{Helpers},
        std::span<const CodeEmitter::BranchHint>{Compilation.BranchHints});
    if (!Handle.Valid()) {
      Result.Error = "BatchModuleCodeManager::CreateFunction failed";
      return Result;
    }
  }

  if (Capture.ModuleBytes.empty()) {
    Result.Error = "BatchModuleCodeManager did not commit module bytes";
    return Result;
  }

  Result.CompiledRegionIndices = std::move(ActiveIndices);
  Result.WasmModuleBytes = std::move(Capture.ModuleBytes);
  Result.Success = true;
  return Result;
}

} // namespace Wafex::GuestIR
