// SPDX-License-Identifier: MIT
#include "JITClass.h"
#include "Interface/Core/Backend.h"
#include "Interface/Core/Runtime/GuestThreadSegments.h"
#include "Interface/Core/Helpers/InstructionFetch.h"
#include "Interface/IR/WasmPasses.h"
#include "Interface/Core/TailCache.h"

#include "Interface/Core/CodeManager.h"
#include "Interface/Core/JIT/Relocations.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Context/Context.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Core/GuestArch.h>
#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <span>

namespace FEXCore::CPU {
Wasm64JITCore::Wasm64JITCore(FEXCore::Context::ContextImpl* Context, FEXCore::Core::InternalThreadState* Thread, CodeManager& CodeManager)
  : CPUBackend(*Context, Thread)
  , Manager(&CodeManager) {
  LOGMAN_THROW_A_FMT(Context != nullptr && Thread != nullptr && static_cast<bool>(Thread->PassManager),
                     "Wasm64 JIT requires a valid context, thread, and pass manager");
  Wasm64::ConfigureWasmPasses(*Thread->PassManager);
}

Wasm64JITCore::~Wasm64JITCore() {
  if (!SlotToHandle.empty()) {
    ClearCache();
  }
}

CPUBackend::CompiledCode Wasm64JITCore::EmitJITCode(uint64_t Entry, uint64_t Size, bool SingleInst, const FEXCore::IR::IRListView* IR,
                                                    FEXCore::Core::DebugData* DebugData, bool CheckTF) {
  (void)Size;
  (void)SingleInst;
  (void)DebugData;

  if (IR == nullptr || ThreadState == nullptr || ThreadState->CTX == nullptr) {
    ERROR_AND_DIE_FMT("Wasm64 JIT requires a valid IR list and thread context");
  }
  if (!ImportsCached) {
    CachedSystemImports = WasmSystemImports {
      .MemoryLoad = Manager->FindFunctionImport("env", "WafexMemoryLoad"),
      .MemoryStore = Manager->FindFunctionImport("env", "WafexMemoryStore"),
      .MemoryLoadVector = Manager->FindFunctionImport("env", "WafexMemoryLoadVector"),
      .MemoryStoreVector = Manager->FindFunctionImport("env", "WafexMemoryStoreVector"),
      .MemoryAtomic = Manager->FindFunctionImport("env", "WafexMemoryAtomic"),
      .MemoryCAS128 = Manager->FindFunctionImport("env", "WafexMemoryCAS128"),
      .MemoryBulkSet = Manager->FindFunctionImport("env", "WafexMemoryBulkSet"),
      .MemoryBulkCopy = Manager->FindFunctionImport("env", "WafexMemoryBulkCopy"),
      .ValidateCodeBytes = Manager->FindFunctionImport("env", "WafexValidateCodeBytes"),
      .CPUID = Manager->FindFunctionImport("env", "WafexCPUID"),
      .XGetBV = Manager->FindFunctionImport("env", "WafexXGetBV"),
      .CycleCounter = Manager->FindFunctionImport("env", "WafexCycleCounter"),
      .ProcessorID = Manager->FindFunctionImport("env", "WafexProcessorID"),
      .SegmentDescriptor = Manager->FindFunctionImport("env", "WafexLoadSegmentDescriptor"),
      .TelemetrySetValue = Manager->FindFunctionImport("env", "WafexTelemetrySetValue"),
      .Random = Manager->FindFunctionImport("env", "WafexRandom"),
      .InvalidateCode = Manager->FindFunctionImport("env", "WafexInvalidateCode"),
      .SoftFloatBinary = Manager->FindFunctionImport("env", "WafexSoftFloatBinary"),
      .SoftFloatConvert = Manager->FindFunctionImport("env", "WafexSoftFloatConvert"),
      .SoftFloatFromInteger = Manager->FindFunctionImport("env", "WafexSoftFloatFromInteger"),
      .SoftFloatToInteger = Manager->FindFunctionImport("env", "WafexSoftFloatToInteger"),
      .SoftFloatUnary = Manager->FindFunctionImport("env", "WafexSoftFloatUnary"),
      .SoftFloatCompare = Manager->FindFunctionImport("env", "WafexSoftFloatCompare"),
      .SSEFloat32 = Manager->FindFunctionImport("env", "WafexSSEFloat32"),
      .SSEFloat64 = Manager->FindFunctionImport("env", "WafexSSEFloat64"),
      .SSEFMA32 = Manager->FindFunctionImport("env", "WafexSSEFMA32"),
      .SSEFMA64 = Manager->FindFunctionImport("env", "WafexSSEFMA64"),
      .SSEHalfConvert = Manager->FindFunctionImport("env", "WafexSSEHalfConvert"),
      .ResolveTailTarget = Manager->FindFunctionImport("env", "WafexResolveTailTarget"),
      .FastSyscall = Manager->FindFunctionImport("env", "WafexFastSyscall"),
      .RawSyscall0 = Manager->FindFunctionImport("env", "WafexRawSyscall0"),
      .RawSyscall3 = Manager->FindFunctionImport("env", "WafexRawSyscall3"),
      .RawSyscallFlags = Manager->FindFunctionImport("env", "WafexRawSyscallFlags"),
      .TailBlockType = Manager->TailBlockTypeIndex(),
    };
    CachedThunkImport = Manager->FindFunctionImport("env", "WafexThunk");
    ImportsCached = true;
  }
  LastExtraCodePages.clear();
  const auto* GuestContext = static_cast<const Context::ContextImpl*>(ThreadState->CTX);
  const auto GuestArch = static_cast<FEXCore::GuestArch>(ThreadState->CurrentFrame->State.GuestExt.GuestArchTag);
  const bool IsNonX86Guest =
    GuestArch == FEXCore::GuestArch::Arm64 || GuestArch == FEXCore::GuestArch::Arm32 ||
    GuestArch == FEXCore::GuestArch::RiscV64 || GuestArch == FEXCore::GuestArch::RiscV32;
  const bool EffectiveIs64BitMode =
    IsNonX86Guest ? (GuestArch == FEXCore::GuestArch::Arm64 || GuestArch == FEXCore::GuestArch::RiscV64)
                  : FEX::HLE::WafexIs64BitCodeSegment(ThreadState->CurrentFrame, GuestContext->Config.Is64BitMode);
  const auto GuestAddressSize = EffectiveIs64BitMode ? IR::OpSize::i64Bit : IR::OpSize::i32Bit;
  WasmSystemImports EffectiveImports = CachedSystemImports;
  if (IsNonX86Guest) {
    EffectiveImports.NativeFloatMath = true;
    static const bool UseRelaxedFma = []() {
      const char* DisableFma = std::getenv("WAFEX_DISABLE_RELAXED_FMA");
      return !(DisableFma && DisableFma[0] == '1');
    }();
    EffectiveImports.UseRelaxedFma = UseRelaxedFma;
  }
  EffectiveImports.IsArm64Guest = (GuestArch == FEXCore::GuestArch::Arm64);
  EffectiveImports.DirectFunctionBaseIndex = Manager->NextDefinedFunctionIndex();
  const WasmReadOnlyMemoryReader ReadOnlyReader {
    .Read = [](void* Ud, uint64_t Addr, void* Dst, size_t Len) noexcept {
      return Wasm64ReadGuestReadOnlyData(static_cast<FEXCore::Core::InternalThreadState*>(Ud), Addr, Dst, Len);
    },
    .TranslatePage = [](void* Ud, uint64_t GuestPage, uint64_t* HostPageOut) noexcept {
      return Wasm64TranslateGuestReadOnlyPage(static_cast<FEXCore::Core::InternalThreadState*>(Ud), GuestPage, HostPageOut);
    },
    .UserData = ThreadState,
  };
  Wasm64IRCompileResult Compilation =
    CompileWasm64IR(*IR, Entry, CheckTF, CachedThunkImport, EffectiveImports, GuestAddressSize, ReadOnlyReader);
  static const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();
  const CodeEmitter::WasmFunctionBody Body {Compilation.FunctionBody.data(), Compilation.FunctionBody.size()};
  fextl::vector<WasmInternalHelper> InternalHelpers;
  InternalHelpers.reserve(Compilation.InternalHelpers.size());
  for (const auto& Helper : Compilation.InternalHelpers) {
    InternalHelpers.push_back(
      {Helper.Type, {Helper.Body.data(), Helper.Body.size()}, std::span<const CodeEmitter::BranchHint>{Helper.BranchHints}});
  }
  const CodeHandle Handle = Manager->CreateFunction(
    Body, BlockType, nullptr, std::span<const uint32_t>{Compilation.UsedImports},
    std::span<const WasmInternalHelper>{InternalHelpers},
    std::span<const CodeEmitter::BranchHint>{Compilation.BranchHints});
  const bool Flushed = Handle.Valid() && Manager->Flush();
  const auto Slot = Flushed ? Manager->ResolveFunction(Handle) : std::nullopt;
  if (!Slot.has_value()) {
    if (Handle.Valid()) {
      Manager->DestroyFunction(Handle);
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
  SlotToHandle.insert_or_assign(*Slot, Handle);
  LastExtraCodePages = std::move(Compilation.ExtraCodePages);
  return Result;
}

fextl::vector<FEXCore::CPU::Relocation> Wasm64JITCore::TakeRelocations(uint64_t GuestBaseAddress) {
  (void)GuestBaseAddress;
  return {};
}

void Wasm64JITCore::ClearCache() {
  WafexBumpTailCacheEpoch();
  fextl::vector<CodeHandle> Handles;
  Handles.reserve(SlotToHandle.size());
  for (const auto& [Slot, Handle] : SlotToHandle) {
    (void)Slot;
    Handles.push_back(Handle);
  }
  SlotToHandle.clear();
  Manager->DestroyFunctions(Handles);
  (void)Manager->Flush();
}

void Wasm64JITCore::RetireSlots(std::span<const uint64_t> SortedSlots) {
  WafexBumpTailCacheEpoch();
  fextl::vector<CodeHandle> Retiring;
  Retiring.reserve(SortedSlots.size());
  for (const uint64_t Slot : SortedSlots) {
    if (const auto It = SlotToHandle.find(Slot); It != SlotToHandle.end()) {
      Retiring.push_back(It->second);
      SlotToHandle.erase(It);
    }
  }
  Manager->DestroyFunctions(Retiring);
  (void)Manager->Flush();
}

void Wasm64JITCore::AttachPersistentRuntime(CodeManager& PersistentManager,
                                            fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots) {
  Manager = &PersistentManager;
  SlotToHandle.swap(PersistentSlots);
  ImportsCached = false;
}

void Wasm64JITCore::DetachPersistentRuntime(fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots,
                                            CodeManager* FallbackManager) {
  PersistentSlots.swap(SlotToHandle);
  SlotToHandle.clear();
  if (FallbackManager != nullptr) {
    Manager = FallbackManager;
  }
  ImportsCached = false;
}

void RetireWasm64Slots(CPUBackend& Backend, std::span<const uint64_t> SortedSlots) {
  static_cast<Wasm64JITCore&>(Backend).RetireSlots(SortedSlots);
}

void AttachWasm64PersistentRuntime(CPUBackend& Backend, CodeManager& PersistentManager,
                                 fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots) {
  static_cast<Wasm64JITCore&>(Backend).AttachPersistentRuntime(PersistentManager, PersistentSlots);
}

void DetachWasm64PersistentRuntime(CPUBackend& Backend, fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots,
                                 CodeManager* FallbackManager) {
  static_cast<Wasm64JITCore&>(Backend).DetachPersistentRuntime(PersistentSlots, FallbackManager);
}

fextl::vector<uint64_t> Wasm64JITCore::TakeExtraCodePages() {
  fextl::vector<uint64_t> Result = std::move(LastExtraCodePages);
  LastExtraCodePages.clear();
  return Result;
}

fextl::vector<uint64_t> TakeWasm64ExtraCodePages(CPUBackend& Backend) {
  return static_cast<Wasm64JITCore&>(Backend).TakeExtraCodePages();
}

fextl::unique_ptr<CPUBackend>
CreateWasm64JITCore(FEXCore::Context::ContextImpl* Context, FEXCore::Core::InternalThreadState* Thread, CodeManager& CodeManager) {
  return fextl::make_unique<Wasm64JITCore>(Context, Thread, CodeManager);
}

} // namespace FEXCore::CPU
