// SPDX-License-Identifier: MIT
#include "GuestIRCompiler.h"
#include <FEXCore/Core/GuestState.h>

#include "Common/HostFeatures.h"
#include "Interface/Context/Context.h"
#include "Interface/Core/CodeManager.h"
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
#include <utility>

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
  void HandleSyscall(FEXCore::Core::CpuStateFrame*) override {}
  FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*, uint64_t) override {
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
    Out.PostRA = IR.PostRA();
  }
}
} // namespace

struct GuestIRCompiler::Impl {
  DummySignalDelegator SignalDelegator;
  DummySyscallHandler SyscallHandler;
  fextl::unique_ptr<FEXCore::Context::Context> Context;
  FEXCore::Context::ContextImpl* CtxImpl {nullptr};
  FEXCore::Core::InternalThreadState* Thread {nullptr};

  Impl() {
    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::HostFeatures HostFeatures = FEX::FetchHostFeatures();
#if !defined(ARCHITECTURE_wasm64)
    FEX::ApplyWasmHostFeatures(HostFeatures);
#endif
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
    if (Context && Thread) {
      Context->DestroyThread(Thread);
      Thread = nullptr;
    }
    Context.reset();
    FEXCore::Config::Shutdown();
  }
};

GuestIRCompiler::GuestIRCompiler() : Impl_(std::make_unique<Impl>()) {}
GuestIRCompiler::~GuestIRCompiler() = default;

namespace {
bool CompileSingleRegionIR(
    FEXCore::Context::ContextImpl* CtxImpl,
    FEXCore::Core::InternalThreadState* Thread,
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
  if (Arch == FEXCore::GuestArch::Unknown || FEXCore::Frontend::GuestArchUsesNativeX86Frontend(Arch)) {
    OutError = "GuestIRCompiler only compiles non-x86 guest frontends (x86/x86_64 uses native FEX Frontend)";
    return false;
  }

  FEXCore::IR::OpDispatchBuilder Emitter {CtxImpl, Thread};
  Emitter.ResetWorkingList();

  OutDecodedInsns = 0;
  if (!FEXCore::Frontend::DecodeGuestRegion(
          Arch, Emitter, Region.Code, Region.CodeSize, Region.BasePC, Region.EntryPC,
          Region.MaxInstructions, Region.IsThumb, OutDecodedInsns)) {
    OutError = "Frontend IR emission failed";
    return false;
  }

  if (OutTelemetry) {
    CollectIRTelemetry(Emitter.ViewIR(), *OutTelemetry, false);
  }

  // Run the EXACT SAME FEXCore PassManager (ConfigureWasmPasses + RA) as x86/x86_64!
  Thread->PassManager->Run(&Emitter);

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
    bool EnableTailChaining) {
  GuestIRCompileResult Result;
  Result.Arch = Arch;
  Result.EntryPC = EntryPC;

  if (!Impl_ || !Impl_->CtxImpl || !Impl_->Thread || !Impl_->Thread->PassManager) {
    Result.Error = "FEXCore context initialization failed";
    return Result;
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
    if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64) {
      Imports.InlineArm64GetpidOffset =
          offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
      Imports.InlineGetpidResultReg = (Arch == FEXCore::GuestArch::RiscV64) ? 10u : 0u;
    }
  }

  const GuestRegionSpec Spec {Code, CodeSize, BasePC, EntryPC, MaxInstructions, IsThumb};
  FEXCore::CPU::Wasm64IRCompileResult Compilation;
  if (!CompileSingleRegionIR(
          Impl_->CtxImpl, Impl_->Thread, Arch, Spec, Imports,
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
  Result.Success = true;
  return Result;
}

GuestBatchCompileResult GuestIRCompiler::CompileBatchRegions(
    FEXCore::GuestArch Arch,
    std::span<const GuestRegionSpec> Regions,
    uint64_t MemoryPages,
    bool EnableTailChaining,
    bool EnableDirectModuleCalls,
    bool StaticAOT) {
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
  Capture.ExpectedCount = Regions.size();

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

  FEXCore::CPU::BatchModuleCodeManager Manager{MgrCfg};
  const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();

  FEXCore::CPU::WasmSystemImports BaseImports {};
  BaseImports.DirectFlatGuestMemory = true;
  BaseImports.NativeFloatMath = true;
  BaseImports.OmitDirectModuleEpochCheck = EnableTailChaining && EnableDirectModuleCalls && StaticAOT;
  if (EnableTailChaining) {
    BaseImports.ResolveTailTarget = Manager.FindFunctionImport("env", "WafexResolveTailTarget");
    BaseImports.TailBlockType = Manager.TailBlockTypeIndex();
    if (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64) {
      BaseImports.InlineArm64GetpidOffset =
          offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
      BaseImports.InlineGetpidResultReg = (Arch == FEXCore::GuestArch::RiscV64) ? 10u : 0u;
    }
  }

  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectTargets;
  std::vector<FEXCore::CPU::WasmDirectModuleTarget> DirectReturnTargets;
  std::vector<size_t> ExpectedHelperCounts;
  if (EnableDirectModuleCalls && Regions.size() > 1) {
    DirectTargets.reserve(Regions.size());
    ExpectedHelperCounts.reserve(Regions.size());
    uint32_t NextIdx = Manager.NextDefinedFunctionIndex().value_or(0);
    for (const auto& Region : Regions) {
      FEXCore::CPU::WasmSystemImports Pass1Imports = BaseImports;
      Pass1Imports.DirectFunctionBaseIndex = NextIdx;
      uint32_t Decoded = 0;
      FEXCore::CPU::Wasm64IRCompileResult Pass1Comp;
      if (!CompileSingleRegionIR(
              Impl_->CtxImpl, Impl_->Thread, Arch, Region, Pass1Imports,
              Decoded, nullptr, Pass1Comp, Result.Error)) {
        return Result;
      }
      DirectTargets.push_back({Region.EntryPC, NextIdx});
      if (Region.IsReturnTarget) {
        DirectReturnTargets.push_back({Region.EntryPC, NextIdx});
      }
      ExpectedHelperCounts.push_back(Pass1Comp.InternalHelpers.size());
      NextIdx += 1u + static_cast<uint32_t>(Pass1Comp.InternalHelpers.size());
    }
    std::sort(DirectReturnTargets.begin(), DirectReturnTargets.end(),
              [](const auto& A, const auto& B) { return A.GuestRIP < B.GuestRIP; });
    BaseImports.DirectModuleTargets = DirectTargets;
    BaseImports.DirectModuleReturnTargets = DirectReturnTargets;
  }

  Result.DecodedInstructions.reserve(Regions.size());
  for (size_t i = 0; i < Regions.size(); ++i) {
    const auto& Region = Regions[i];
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

    uint32_t Decoded = 0;
    FEXCore::CPU::Wasm64IRCompileResult Compilation;
    if (!CompileSingleRegionIR(
            Impl_->CtxImpl, Impl_->Thread, Arch, Region, RegionImports,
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

  Result.WasmModuleBytes = std::move(Capture.ModuleBytes);
  Result.Success = true;
  return Result;
}

} // namespace Wafex::GuestIR
