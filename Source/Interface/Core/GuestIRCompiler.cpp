// SPDX-License-Identifier: MIT
#include "GuestIRCompiler.h"
#include <FEXCore/Core/GuestState.h>

#include "Common/HostFeatures.h"
#include "Interface/Context/Context.h"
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
  if (!Code || CodeSize == 0) {
    Result.Error = "Empty guest code buffer";
    return Result;
  }

  FEXCore::IR::OpDispatchBuilder Emitter {Impl_->CtxImpl, Impl_->Thread};
  Emitter.ResetWorkingList();

  uint32_t DecodedInsns = 0;
  if (Arch == FEXCore::GuestArch::Unknown || FEXCore::Frontend::GuestArchUsesNativeX86Frontend(Arch)) {
    Result.Error = "GuestIRCompiler only compiles non-x86 guest frontends (x86/x86_64 uses native FEX Frontend)";
    return Result;
  }
  const bool Emitted = FEXCore::Frontend::DecodeGuestRegion(
      Arch, Emitter, Code, CodeSize, BasePC, EntryPC, MaxInstructions, IsThumb, DecodedInsns);

  if (!Emitted) {
    Result.Error = "Frontend IR emission failed";
    return Result;
  }
  Result.DecodedInstructions = DecodedInsns;

  // Collect pre-pass telemetry
  CollectIRTelemetry(Emitter.ViewIR(), Result.Telemetry, false);

  // Run the EXACT SAME FEXCore PassManager (ConfigureWasmPasses + RA) as x86/x86_64!
  Impl_->Thread->PassManager->Run(&Emitter);

  const FEXCore::IR::IRListView PostIR = Emitter.ViewIR();
  CollectIRTelemetry(PostIR, Result.Telemetry, true);

  if (!PostIR.PostRA()) {
    Result.Error = "PassManager did not produce PostRA IR";
    return Result;
  }

  // Lower post-RA FEXCore::IR to Wasm64 via the EXACT SAME CompileWasm64IR backend!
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
    if (Arch == FEXCore::GuestArch::Arm64) {
      Imports.InlineArm64GetpidOffset =
          offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
    }
  }

  const FEXCore::IR::OpSize AddrSize =
      (Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64)
          ? FEXCore::IR::OpSize::i64Bit
          : FEXCore::IR::OpSize::i32Bit;

  const auto Compilation = FEXCore::CPU::CompileWasm64IR(
      PostIR, EntryPC, false, std::nullopt, Imports, AddrSize);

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

} // namespace Wafex::GuestIR
