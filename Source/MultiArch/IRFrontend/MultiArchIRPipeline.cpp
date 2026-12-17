// SPDX-License-Identifier: MIT
#include "MultiArchIRPipeline.h"
#include "MultiArchCPUState.h"

#include "Common/HostFeatures.h"
#include "Interface/Context/Context.h"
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

#include <wafex/Passes.h>

#include <optional>
#include <utility>

#if !defined(ARCHITECTURE_wasm64)
namespace FEX {
void ApplyWasmHostFeatures(FEXCore::HostFeatures& HostFeatures);
} // namespace FEX
#endif

#if defined(WAFEX_MULTIARCH_PROVIDE_STUBS)
namespace FEXCore::CPU {
bool AccessWasmGuestIntegerStore(uint64_t, uint64_t, FEXCore::Core::CpuStateFrame*, uint32_t, bool) {
  return false;
}
} // namespace FEXCore::CPU
#endif

namespace Wafex::MultiArch::IRFrontend {

// Implemented in AArch64IRFrontend.cpp, Arm32IRFrontend.cpp, RiscVIRFrontend.cpp
bool EmitAArch64RegionToIR(FEXCore::IR::IREmitter& Emitter,
                           const uint8_t* Code,
                           size_t CodeSize,
                           uint64_t BasePC,
                           uint64_t EntryPC,
                           uint32_t MaxInstructions,
                           uint32_t& OutDecodedInsns);

bool EmitArm32RegionToIR(FEXCore::IR::IREmitter& Emitter,
                         const uint8_t* Code,
                         size_t CodeSize,
                         uint64_t BasePC,
                         uint64_t EntryPC,
                         uint32_t MaxInstructions,
                         bool IsThumb,
                         uint32_t& OutDecodedInsns);

bool EmitRiscVRegionToIR(FEXCore::IR::IREmitter& Emitter,
                         const uint8_t* Code,
                         size_t CodeSize,
                         uint64_t BasePC,
                         uint64_t EntryPC,
                         uint32_t MaxInstructions,
                         bool Is64Bit,
                         uint32_t& OutDecodedInsns);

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

struct MultiArchIRCompiler::Impl {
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

MultiArchIRCompiler::MultiArchIRCompiler() : Impl_(std::make_unique<Impl>()) {}
MultiArchIRCompiler::~MultiArchIRCompiler() = default;

MultiArchIRCompileResult MultiArchIRCompiler::CompileRegion(
    GuestArch Arch,
    const uint8_t* Code,
    size_t CodeSize,
    uint64_t BasePC,
    uint64_t EntryPC,
    uint32_t MaxInstructions,
    bool IsThumb,
    uint64_t MemoryPages) {
  MultiArchIRCompileResult Result;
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
  bool Emitted = false;
  switch (Arch) {
  case GuestArch::ARM64:
    Emitted = EmitAArch64RegionToIR(Emitter, Code, CodeSize, BasePC, EntryPC, MaxInstructions, DecodedInsns);
    break;
  case GuestArch::ARM32:
    Emitted = EmitArm32RegionToIR(Emitter, Code, CodeSize, BasePC, EntryPC, MaxInstructions, IsThumb, DecodedInsns);
    break;
  case GuestArch::RISCV64:
    Emitted = EmitRiscVRegionToIR(Emitter, Code, CodeSize, BasePC, EntryPC, MaxInstructions, true, DecodedInsns);
    break;
  case GuestArch::RISCV32:
    Emitted = EmitRiscVRegionToIR(Emitter, Code, CodeSize, BasePC, EntryPC, MaxInstructions, false, DecodedInsns);
    break;
  default:
    Result.Error = "Unsupported GuestArch for MultiArchIRCompiler";
    return Result;
  }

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
  FEXCore::CPU::WasmSystemImports Imports {};
  Imports.DirectFlatGuestMemory = true;
  const FEXCore::IR::OpSize AddrSize =
      (Arch == GuestArch::ARM64 || Arch == GuestArch::RISCV64)
          ? FEXCore::IR::OpSize::i64Bit
          : FEXCore::IR::OpSize::i32Bit;

  const auto Compilation = FEXCore::CPU::CompileWasm64IR(
      PostIR, EntryPC, false, std::nullopt, Imports, AddrSize);

  CodeEmitter::ModuleConfig Cfg {CodeEmitter::TableIndexWidth::I64};
  CodeEmitter::ModuleBuilder Builder {Cfg};
  if (!Builder.ImportSharedMemory64("env", "memory", MemoryPages, MemoryPages)) {
    Result.Error = "Failed to define shared memory64 import";
    return Result;
  }
  const uint32_t BlockTypeIdx = Builder.GetOrAddType(CodeEmitter::BlockABIType());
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

  const auto ModuleVec = Builder.Finalize();
  Result.WasmModuleBytes.assign(ModuleVec.begin(), ModuleVec.end());
  Result.Success = true;
  return Result;
}

} // namespace Wafex::MultiArch::IRFrontend
