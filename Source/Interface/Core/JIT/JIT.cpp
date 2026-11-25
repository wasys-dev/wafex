// SPDX-License-Identifier: MIT
#include "JITClass.h"
#include <FEXWasm/Backend.h>
#include <FEXWasm/Passes.h>

#include "Interface/Core/CodeManager.h"
#include "Interface/Core/JIT/Relocations.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Context/Context.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Utils/LogManager.h>

#include <algorithm>

namespace FEXCore::CPU {
Wasm64JITCore::Wasm64JITCore(FEXCore::Context::ContextImpl* Context, FEXCore::Core::InternalThreadState* Thread, CodeManager& CodeManager)
  : CPUBackend(*Context, Thread)
  , Manager(CodeManager) {
  Wasm64::ConfigureWasmPasses(*Thread->PassManager);
}

Wasm64JITCore::~Wasm64JITCore() {
  ClearCache();
}

CPUBackend::CompiledCode Wasm64JITCore::CompileCode(uint64_t Entry, uint64_t Size, bool SingleInst, const FEXCore::IR::IRListView* IR,
                                                    FEXCore::Core::DebugData* DebugData, bool CheckTF) {
  (void)Size;
  (void)SingleInst;
  (void)DebugData;

  if (IR == nullptr) {
    ERROR_AND_DIE_FMT("Wasm64 JIT requires an IR list");
  }
  const WasmSystemImports SystemImports {
    .MemoryLoad = Manager.FindFunctionImport("env", "FEXWasmMemoryLoad"),
    .MemoryStore = Manager.FindFunctionImport("env", "FEXWasmMemoryStore"),
    .MemoryLoadVector = Manager.FindFunctionImport("env", "FEXWasmMemoryLoadVector"),
    .MemoryStoreVector = Manager.FindFunctionImport("env", "FEXWasmMemoryStoreVector"),
    .MemoryAtomic = Manager.FindFunctionImport("env", "FEXWasmMemoryAtomic"),
    .MemoryCAS128 = Manager.FindFunctionImport("env", "FEXWasmMemoryCAS128"),
    .ValidateCodeBytes = Manager.FindFunctionImport("env", "FEXWasmValidateCodeBytes"),
    .CPUID = Manager.FindFunctionImport("env", "FEXWasmCPUID"),
    .XGetBV = Manager.FindFunctionImport("env", "FEXWasmXGetBV"),
    .CycleCounter = Manager.FindFunctionImport("env", "FEXWasmCycleCounter"),
    .ProcessorID = Manager.FindFunctionImport("env", "FEXWasmProcessorID"),
    .SegmentDescriptor = Manager.FindFunctionImport("env", "FEXWasmLoadSegmentDescriptor"),
    .TelemetrySetValue = Manager.FindFunctionImport("env", "FEXWasmTelemetrySetValue"),
    .Random = Manager.FindFunctionImport("env", "FEXWasmRandom"),
    .InvalidateCode = Manager.FindFunctionImport("env", "FEXWasmInvalidateCode"),
    .SoftFloatBinary = Manager.FindFunctionImport("env", "FEXWasmSoftFloatBinary"),
    .SoftFloatConvert = Manager.FindFunctionImport("env", "FEXWasmSoftFloatConvert"),
    .SoftFloatFromInteger = Manager.FindFunctionImport("env", "FEXWasmSoftFloatFromInteger"),
    .SoftFloatToInteger = Manager.FindFunctionImport("env", "FEXWasmSoftFloatToInteger"),
    .SoftFloatUnary = Manager.FindFunctionImport("env", "FEXWasmSoftFloatUnary"),
    .SoftFloatCompare = Manager.FindFunctionImport("env", "FEXWasmSoftFloatCompare"),
    .SSEFloat32 = Manager.FindFunctionImport("env", "FEXWasmSSEFloat32"),
    .SSEFloat64 = Manager.FindFunctionImport("env", "FEXWasmSSEFloat64"),
    .SSEFMA32 = Manager.FindFunctionImport("env", "FEXWasmSSEFMA32"),
    .SSEFMA64 = Manager.FindFunctionImport("env", "FEXWasmSSEFMA64"),
    .SSEHalfConvert = Manager.FindFunctionImport("env", "FEXWasmSSEHalfConvert"),
    .ResolveTailTarget = Manager.FindFunctionImport("env", "FEXWasmResolveTailTarget"),
    .TailBlockType = Manager.TailBlockTypeIndex(),
  };
  const auto* GuestContext = static_cast<const Context::ContextImpl*>(ThreadState->CTX);
  const auto GuestAddressSize = GuestContext->Config.Is64BitMode ? IR::OpSize::i64Bit : IR::OpSize::i32Bit;
  const Wasm64IRCompileResult Compilation =
    CompileWasm64IR(*IR, Entry, CheckTF, Manager.FindFunctionImport("env", "FEXWasmThunk"), SystemImports, GuestAddressSize);
  const CodeEmitter::WasmFunctionBody Body {Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
  const CodeHandle Handle = Manager.CreateFunction(Body, CodeEmitter::BlockABIType(), nullptr);
  if (!Handle.Valid() || !Manager.Flush() || !Manager.ResolveFunction(Handle).has_value()) {
    if (Handle.Valid()) {
      Manager.DestroyFunction(Handle);
    }
    CompiledCode Failed {};
    Failed.WasmStatus = WasmArtifactStatus::Failed;
    return Failed;
  }

  CompiledCode Result {};
  Result.WasmEntrypoints.emplace(Compilation.GuestEntry, Handle);
  for (const uint64_t GuestEntry : Compilation.GuestEntries) {
    Result.WasmEntrypoints.emplace(GuestEntry, Handle);
  }
  Result.WasmStatus = WasmArtifactStatus::Ready;
  OwnedHandles.push_back(Handle);
  return Result;
}

fextl::vector<FEXCore::CPU::Relocation> Wasm64JITCore::TakeRelocations(uint64_t GuestBaseAddress) {
  (void)GuestBaseAddress;
  return {};
}

void Wasm64JITCore::ClearCache() {
  Manager.DestroyFunctions(OwnedHandles);
  OwnedHandles.clear();
  (void)Manager.Flush();
}

void Wasm64JITCore::RetireSlots(std::span<const uint64_t> SortedSlots) {
  fextl::vector<CodeHandle> Retiring;
  Retiring.reserve(SortedSlots.size());
  for (const auto Handle : OwnedHandles) {
    const auto Slot = Manager.ResolveFunction(Handle);
    if (Slot && std::binary_search(SortedSlots.begin(), SortedSlots.end(), *Slot)) {
      Retiring.push_back(Handle);
    }
  }
  const auto ById = [](CodeHandle Left, CodeHandle Right) { return Left.Id() < Right.Id(); };
  std::sort(Retiring.begin(), Retiring.end(), ById);
  Manager.DestroyFunctions(Retiring);
  std::erase_if(OwnedHandles, [&](CodeHandle Handle) {
    return std::binary_search(Retiring.begin(), Retiring.end(), Handle, ById);
  });
  (void)Manager.Flush();
}

void RetireWasm64Slots(CPUBackend& Backend, std::span<const uint64_t> SortedSlots) {
  static_cast<Wasm64JITCore&>(Backend).RetireSlots(SortedSlots);
}

fextl::unique_ptr<CPUBackend>
CreateWasm64JITCore(FEXCore::Context::ContextImpl* Context, FEXCore::Core::InternalThreadState* Thread, CodeManager& CodeManager) {
  return fextl::make_unique<Wasm64JITCore>(Context, Thread, CodeManager);
}

} // namespace FEXCore::CPU
