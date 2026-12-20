// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: BatchModuleCodeManager implementation. A generation remains pending
until the host transactionally publishes its module and returns real table
slots. Destruction invalidates handles immediately; host retirement is
reported separately and may be retried while the caller is quiescent.
$end_info$
*/

#include "Interface/Core/CodeManager.h"

#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace FEXCore::CPU {

namespace {
constexpr uint64_t InvalidTableSlot = ~uint64_t{0};

// Decimal export-name builder; no heap, no libc formatting.
CodeEmitter::WasmName BlockName(uint32_t FuncIndex) {
  CodeEmitter::WasmName Name{"b"};
  char Tmp[10];
  uint32_t N = 0;
  do {
    Tmp[N++] = static_cast<char>('0' + FuncIndex % 10);
    FuncIndex /= 10;
  } while (FuncIndex != 0);
  while (N != 0 && Name.Len < sizeof(Name.Buf) - 1) {
    Name.Buf[Name.Len++] = Tmp[--N];
  }
  return Name;
}

bool CopyName(CodeEmitter::WasmName const &Name, char *Output, size_t Capacity) {
  const size_t Length = Name.Size();
  if (!Name.IsValid() || Length > CodeEmitter::WasmName::Capacity ||
      Length >= Capacity) {
    return false;
  }
  std::memcpy(Output, Name.Buf, Length);
  Output[Length] = '\0';
  return true;
}

bool NameEquals(CodeEmitter::WasmName const &Name, const char *Value) {
  if (!Name.IsValid() || Value == nullptr) {
    return false;
  }
  const size_t Length = std::strlen(Value);
  return Length == Name.Size() &&
         std::memcmp(Name.Buf, Value, Length) == 0;
}
} // namespace

BatchModuleCodeManager::BatchModuleCodeManager(Config Config_) : Cfg{Config_} {
  LOGMAN_THROW_A_FMT(Cfg.Commit != nullptr,
                     "BatchModuleCodeManager requires a commit bridge");
  LOGMAN_THROW_A_FMT(
      Cfg.MaximumMemoryPages != 0,
      "BatchModuleCodeManager requires a non-zero maximum shared-memory size");
  if (Cfg.BlocksPerGeneration == 0) {
    Cfg.BlocksPerGeneration = 1;
  }
  if (Cfg.MaximumTableSlot != 0) {
    LOGMAN_THROW_A_FMT(Cfg.MaximumTableSlot < OccupiedTableSlots.max_size(),
                       "table-slot occupancy bound is too large");
    OccupiedTableSlots.resize(static_cast<size_t>(Cfg.MaximumTableSlot) + 1, 0);
  }
  if (Cfg.BlocksPerGeneration != 1) {
    StartGeneration();
  }
}

void BatchModuleCodeManager::StartGeneration(std::optional<std::span<const uint32_t>> UsedImports) {
  CodeEmitter::ModuleConfig ModuleConfig{CodeEmitter::TableIndexWidth::I64};
  CodeEmitter::ModuleBuilder NewBuilder{ModuleConfig};
  // Register the uniform block ABI type first so TailBlockTypeIndex() stays
  // stable even when per-module used imports vary.
  BlockTypeIndex = NewBuilder.GetOrAddType(BlockType);
  // Generated modules share the host memory and LinkTable. No element segment
  // owns table slots; the host assigns them and returns their real indices.
  LOGMAN_THROW_A_FMT(
      NewBuilder.ImportSharedMemory64("env", "memory", 0, Cfg.MaximumMemoryPages),
      "invalid shared memory64 import configuration");
  LOGMAN_THROW_A_FMT(
      NewBuilder.TryImportTable("env", "__indirect_function_table", 0),
      "invalid shared table64 import configuration");
  if (Cfg.FunctionImports.size() > UINT32_MAX) {
    LOGMAN_MSG_A_FMT("CodeManager has too many function imports");
    GenerationExhausted = true;
    return;
  }
  uint32_t ExpectedImportIndex = 0;
  auto AddImport = [&](FunctionImport const &Import) -> bool {
    char ModuleName[sizeof(Import.Module.Buf) + 1];
    char FieldName[sizeof(Import.Field.Buf) + 1];
    if (!CopyName(Import.Module, ModuleName, sizeof(ModuleName)) ||
        !CopyName(Import.Field, FieldName, sizeof(FieldName))) {
      LOGMAN_MSG_A_FMT("CodeManager has an invalid function import name");
      GenerationExhausted = true;
      return false;
    }
    const uint32_t ImportTypeIndex = NewBuilder.GetOrAddType(Import.Type);
    const auto ImportIndex =
        NewBuilder.TryImportFunction(ModuleName, FieldName, ImportTypeIndex);
    if (!ImportIndex || *ImportIndex != ExpectedImportIndex) {
      LOGMAN_MSG_A_FMT("CodeManager failed to register a function import");
      GenerationExhausted = true;
      return false;
    }
    ++ExpectedImportIndex;
    return true;
  };
  if (Cfg.BlocksPerGeneration == 1 && UsedImports.has_value()) {
    for (uint32_t GlobalIndex : *UsedImports) {
      if (GlobalIndex >= Cfg.FunctionImports.size()) {
        LOGMAN_MSG_A_FMT("CodeManager received an out-of-range used import index");
        GenerationExhausted = true;
        return;
      }
      if (!AddImport(Cfg.FunctionImports[GlobalIndex])) {
        return;
      }
    }
  } else {
    for (FunctionImport const &Import : Cfg.FunctionImports) {
      if (!AddImport(Import)) {
        return;
      }
    }
  }
  LOGMAN_THROW_A_FMT(NewBuilder.SetDylinkInfo(CodeEmitter::DylinkInfo{0, 0, 0, 0}),
                     "invalid dylink.0 metadata");
  NewBuilder.SetTailDispatchV1();
  Builder = std::move(NewBuilder);
  DefinedFunctionsInGeneration = 0;
}

std::optional<uint32_t> BatchModuleCodeManager::NextDefinedFunctionIndex() const {
  if (Cfg.BlocksPerGeneration == 1) {
    return std::nullopt;
  }
  const bool GenerationAbandoned =
      !CurrentHandles.empty() &&
      std::all_of(CurrentHandles.begin(), CurrentHandles.end(), [&](uint64_t Id) {
        return Handles.at(Id).State == FunctionState::Destroyed;
      });
  const uint32_t PendingOffset =
      (BlocksInGeneration >= Cfg.BlocksPerGeneration || GenerationAbandoned)
          ? 0u
          : DefinedFunctionsInGeneration;
  return static_cast<uint32_t>(Cfg.FunctionImports.size()) + PendingOffset;
}

CodeHandle
BatchModuleCodeManager::CreateFunction(WasmFunctionBody Body,
                                       CodeEmitter::FunctionType Type,
                                       JITEnvironment *Env,
                                       std::optional<std::span<const uint32_t>> UsedImports,
                                       std::span<const WasmInternalHelper> InternalHelpers,
                                       std::span<const CodeEmitter::BranchHint> BranchHints) {
  // Captured environments are not encoded in this module format yet.
  if (Env != nullptr) {
    LOGMAN_MSG_A_FMT(
        "BatchModuleCodeManager does not support captured environments");
    return {};
  }
  if (Body.Data == nullptr || Body.Size == 0) {
    LOGMAN_MSG_A_FMT(
        "BatchModuleCodeManager requires a non-empty function body");
    return {};
  }
  if (GenerationExhausted || NextHandleId == InvalidTableSlot) {
    LOGMAN_MSG_A_FMT(
        "BatchModuleCodeManager exhausted its handle or generation ID space");
    return {};
  }

  if (!DiscardAbandonedGeneration() || GenerationExhausted) {
    return {};
  }

  // An automatic flush may have failed after the previous function was
  // accepted. Retry that exact batch before admitting more functions.
  if (BlocksInGeneration >= Cfg.BlocksPerGeneration && !Flush()) {
    return {};
  }
  if (Cfg.BlocksPerGeneration == 1 && BlocksInGeneration == 0) {
    StartGeneration(UsedImports);
    if (GenerationExhausted) {
      return {};
    }
  }

  uint32_t TypeIndex = Builder.GetOrAddType(Type);
  const uint32_t DefinedOrdinal = BlocksInGeneration;
  uint32_t FuncIndex = Builder.AddFunction(TypeIndex);
  if (!Builder.SetCodeBody(FuncIndex, Body) ||
      !Builder.ExportFunction(FuncIndex, BlockName(DefinedOrdinal)) ||
      (!BranchHints.empty() && !Builder.SetBranchHints(FuncIndex, BranchHints))) {
    LOGMAN_MSG_A_FMT("CodeManager failed to emit a function definition");
    GenerationExhausted = true;
    return {};
  }
  if (!InternalHelpers.empty()) {
    for (const auto& Helper : InternalHelpers) {
      if (Helper.Body.Data == nullptr || Helper.Body.Size == 0) {
        LOGMAN_MSG_A_FMT("CodeManager received an empty internal helper body");
        GenerationExhausted = true;
        return {};
      }
      const uint32_t HelperTypeIndex = Builder.GetOrAddType(Helper.Type);
      const uint32_t HelperFuncIndex = Builder.AddFunction(HelperTypeIndex);
      if (!Builder.SetCodeBody(HelperFuncIndex, Helper.Body) ||
          (!Helper.BranchHints.empty() && !Builder.SetBranchHints(HelperFuncIndex, Helper.BranchHints))) {
        LOGMAN_MSG_A_FMT("CodeManager failed to emit an internal helper body");
        GenerationExhausted = true;
        return {};
      }
    }
  }
  DefinedFunctionsInGeneration += 1u + static_cast<uint32_t>(InternalHelpers.size());

  CodeHandle Handle = CodeHandle::FromId(NextHandleId++);
  CurrentHandles.push_back(Handle.Id());
  auto [Iter, Inserted] =
      Handles.emplace(Handle.Id(), HandleRecord{Generation, InvalidTableSlot,
                                                FunctionState::Pending});
  (void)Iter;
  LOGMAN_THROW_A_FMT(Inserted, "CodeManager generated a duplicate handle ID");
  ++BlocksInGeneration;

  // If this commit fails, Handle remains valid but pending. ResolveFunction
  // reports no slot, and the next CreateFunction/Flush retries this batch.
  if (BlocksInGeneration >= Cfg.BlocksPerGeneration) {
    (void)Flush();
  }
  return Handle;
}

bool BatchModuleCodeManager::DiscardAbandonedGeneration() {
  if (CurrentHandles.empty() || std::any_of(CurrentHandles.begin(), CurrentHandles.end(), [&](uint64_t Id) {
        return Handles.at(Id).State != FunctionState::Destroyed;
      })) {
    return true;
  }

  // No caller can use these bodies, and no commit ever exposed them. Remove
  // them before another compilation can inherit a failed publication.
  const size_t Count = ReleasedHandleRanges.size();
  const size_t Capacity = ReleasedHandleRanges.max_size() - Count;
  if (ReservedTombstoneSlots > Capacity || CurrentHandles.size() > Capacity - ReservedTombstoneSlots) {
    return false;
  }
  try {
    ReleasedHandleRanges.reserve(Count + ReservedTombstoneSlots + CurrentHandles.size());
    if (Cfg.BlocksPerGeneration != 1) {
      StartGeneration();
    }
  } catch (...) {
    return false;
  }
  for (uint64_t Id : CurrentHandles) {
    RememberReleasedHandle(Id);
    Handles.erase(Id);
  }
  CurrentHandles.clear();
  BlocksInGeneration = 0;
  DefinedFunctionsInGeneration = 0;
  return true;
}

bool BatchModuleCodeManager::CommitCurrentGeneration() {
  if (BlocksInGeneration == 0) {
    return true;
  }

  fextl::vector<uint8_t> Module = Builder.Finalize();
  fextl::vector<uint64_t> TableSlots(CurrentHandles.size(), InvalidTableSlot);
  // Ensure push_back cannot allocate after host publication. Grow only when
  // full so successive commits do not repeatedly move the existing records.
  const size_t Capacity = CommittedGenerations.capacity();
  if (CommittedGenerations.size() == Capacity) {
    const size_t Limit = CommittedGenerations.max_size();
    if (Capacity == Limit) {
      return false;
    }
    const size_t Growth = std::min(std::max(Capacity, size_t{1}), Limit - Capacity);
    CommittedGenerations.reserve(Capacity + Growth);
  }
  if (!Cfg.Commit(Cfg.UserData, Generation, Module.data(), Module.size(),
                  TableSlots.data(), TableSlots.size())) {
    // The callback contract says a false result leaves every host slot
    // unpublished. Keep Builder and CurrentHandles intact for retry.
    return false;
  }

  // A successful callback is required to return one real, distinct table
  // slot for every exported function. Invalid output is a broken bridge
  // contract; never expose an uninitialized or aliased slot as callable.
  for (size_t I = 0; I < TableSlots.size(); ++I) {
    LOGMAN_THROW_A_FMT(TableSlots[I] != InvalidTableSlot,
                       "commit bridge omitted an output table slot");
    if (Cfg.MaximumTableSlot != 0) {
      LOGMAN_THROW_A_FMT(TableSlots[I] <= Cfg.MaximumTableSlot,
                         "commit bridge exceeded the configured table-slot bound");
      auto &Occupied = OccupiedTableSlots[static_cast<size_t>(TableSlots[I])];
      LOGMAN_THROW_A_FMT(!Occupied,
                         "commit bridge aliased an occupied output table slot");
      Occupied = 1;
      continue;
    }
    for (size_t J = 0; J < I; ++J) {
      LOGMAN_THROW_A_FMT(TableSlots[I] != TableSlots[J],
                         "commit bridge aliased two output table slots");
    }
    for (GenerationRecord const &Existing : CommittedGenerations) {
      if (Existing.RetirementStatus == CodeRetirementStatus::Released) {
        continue;
      }
      for (uint64_t ExistingSlot : Existing.TableSlots) {
        LOGMAN_THROW_A_FMT(
            TableSlots[I] != ExistingSlot,
            "commit bridge reused a slot owned by an unretired generation");
      }
    }
  }

  GenerationRecord Record;
  Record.Number = Generation;
  Record.HandleIds = std::move(CurrentHandles);
  Record.TableSlots = std::move(TableSlots);
  for (size_t I = 0; I < Record.HandleIds.size(); ++I) {
    auto Iter = Handles.find(Record.HandleIds[I]);
    LOGMAN_THROW_A_FMT(Iter != Handles.end(),
                       "committed function handle is missing");
    HandleRecord &Handle = Iter->second;
    Handle.TableSlot = Record.TableSlots[I];
    if (Handle.State != FunctionState::Destroyed) {
      Handle.State = FunctionState::Ready;
    }
  }
  CommittedGenerations.push_back(std::move(Record));

  GenerationRecord &Committed = CommittedGenerations.back();
  if (!TryRetireGeneration(Committed)) {
    LOGMAN_MSG_A_FMT(
        "CodeManager could not reserve released-handle retirement metadata");
  }
  // TryRetireGeneration may update this record and its handles, but never
  // erases it while callers can hold a reference or iterate the vector.
  PruneReleasedGenerations();

  CurrentHandles.clear();
  BlocksInGeneration = 0;
  DefinedFunctionsInGeneration = 0;
  if (Generation == UINT32_MAX) {
    GenerationExhausted = true;
    return true;
  }
  ++Generation;
  if (Cfg.BlocksPerGeneration != 1) {
    StartGeneration();
  }
  return true;
}

bool BatchModuleCodeManager::Flush() {
  if (!RetryRetirements() || !DiscardAbandonedGeneration()) {
    return false;
  }
  return CommitCurrentGeneration();
}

std::optional<uint32_t> BatchModuleCodeManager::NextGenerationNumber() const {
  if (GenerationExhausted || BlocksInGeneration != 0 || NextHandleId == InvalidTableSlot) {
    return std::nullopt;
  }
  return Generation;
}

CodeHandle BatchModuleCodeManager::AdoptExternalSlot(uint32_t GenerationNumber, uint64_t TableSlot) {
  if (GenerationExhausted || BlocksInGeneration != 0 || GenerationNumber != Generation ||
      TableSlot == InvalidTableSlot || NextHandleId == InvalidTableSlot) {
    return {};
  }
  if (Cfg.MaximumTableSlot != 0) {
    if (TableSlot > Cfg.MaximumTableSlot || OccupiedTableSlots[static_cast<size_t>(TableSlot)]) {
      return {};
    }
  } else {
    for (GenerationRecord const &Existing : CommittedGenerations) {
      if (Existing.RetirementStatus == CodeRetirementStatus::Released) {
        continue;
      }
      for (uint64_t ExistingSlot : Existing.TableSlots) {
        if (ExistingSlot == TableSlot) {
          return {};
        }
      }
    }
  }

  const size_t Capacity = CommittedGenerations.capacity();
  if (CommittedGenerations.size() == Capacity) {
    const size_t Limit = CommittedGenerations.max_size();
    if (Capacity == Limit) {
      return {};
    }
    const size_t Growth = std::min(std::max(Capacity, size_t{1}), Limit - Capacity);
    CommittedGenerations.reserve(Capacity + Growth);
  }

  const uint64_t HandleId = NextHandleId++;
  Handles.emplace(HandleId, HandleRecord{Generation, TableSlot, FunctionState::Ready});
  if (Cfg.MaximumTableSlot != 0) {
    OccupiedTableSlots[static_cast<size_t>(TableSlot)] = 1;
  }

  GenerationRecord Record;
  Record.Number = Generation;
  Record.HandleIds.push_back(HandleId);
  Record.TableSlots.push_back(TableSlot);
  CommittedGenerations.push_back(std::move(Record));

  if (Generation == UINT32_MAX) {
    GenerationExhausted = true;
  } else {
    ++Generation;
    if (Cfg.BlocksPerGeneration != 1) {
      StartGeneration();
    }
  }
  return CodeHandle::FromId(HandleId);
}

bool BatchModuleCodeManager::RetryRetirements() {
  bool MetadataAvailable = true;
  // Clear the flag before walking the records. A callback can destroy the
  // last handle of a generation we have already visited.
  if (std::exchange(RetirementRetryPending, false)) {
    for (GenerationRecord &Record : CommittedGenerations) {
      MetadataAvailable &= TryRetireGeneration(Record);
    }
  }
  PruneReleasedGenerations();
  return MetadataAvailable;
}

bool BatchModuleCodeManager::TryRetireGeneration(GenerationRecord &Record) {
  if (Record.RetirementStatus == CodeRetirementStatus::Released) {
    return true;
  }
  for (uint64_t HandleId : Record.HandleIds) {
    auto Iter = Handles.find(HandleId);
    if (Iter == Handles.end() ||
        Iter->second.State != FunctionState::Destroyed) {
      return true;
    }
  }

  if (Cfg.Release == nullptr) {
    Record.RetirementStatus = CodeRetirementStatus::Unsupported;
    return true;
  }
  // A Release callback may re-enter DestroyFunction. Do not recursively
  // release this generation (or another one) from that callback; the outer
  // safe point or a later Flush will retry it.
  if (ReleaseCallbackDepth != 0) {
    RetirementRetryPending = true;
    return true;
  }

  // Reserve the worst-case number of new intervals before Release can detach
  // the host generation. If allocation fails, keep it intact and retry later.
  const size_t RangeCount = ReleasedHandleRanges.size();
  const size_t MaxRangeCount = ReleasedHandleRanges.max_size();
  if (RangeCount > MaxRangeCount ||
      ReservedTombstoneSlots > MaxRangeCount - RangeCount ||
      Record.HandleIds.size() >
          MaxRangeCount - RangeCount - ReservedTombstoneSlots) {
    RetirementRetryPending = true;
    LOGMAN_MSG_A_FMT(
        "CodeManager cannot represent released handle IDs without overflow");
    return false;
  }
  try {
    ReleasedHandleRanges.reserve(RangeCount + ReservedTombstoneSlots +
                                  Record.HandleIds.size());
  } catch (...) {
    RetirementRetryPending = true;
    LOGMAN_MSG_A_FMT(
        "CodeManager could not allocate released-handle retirement metadata");
    return false;
  }

  struct ReleaseCallbackScope {
    uint32_t &Depth;
    size_t &ReservedSlots;
    size_t SlotCount;
    ReleaseCallbackScope(uint32_t &Depth_, size_t &ReservedSlots_,
                         size_t SlotCount_)
        : Depth{Depth_}, ReservedSlots{ReservedSlots_},
          SlotCount{SlotCount_} {
      ++Depth;
      ReservedSlots += SlotCount;
    }
    ~ReleaseCallbackScope() {
      ReservedSlots -= SlotCount;
      --Depth;
    }
  };
  CodeReleaseResult ReleaseResult;
  try {
    ReleaseCallbackScope Scope{ReleaseCallbackDepth, ReservedTombstoneSlots,
                               Record.HandleIds.size()};
    ReleaseResult = Cfg.Release(Cfg.UserData, Record.Number,
                                Record.TableSlots.data(),
                                Record.TableSlots.size());
  } catch (...) {
    RetirementRetryPending = true;
    throw;
  }

  switch (ReleaseResult) {
  case CodeReleaseResult::Released:
    // Keep slots reserved throughout the host callback, including any
    // reentrant DestroyFunction calls, until release is confirmed.
    if (Cfg.MaximumTableSlot != 0) {
      for (uint64_t Slot : Record.TableSlots) {
        OccupiedTableSlots[static_cast<size_t>(Slot)] = 0;
      }
    }
    Record.RetirementStatus = CodeRetirementStatus::Released;
    ReleasedGenerationsPending = true;
    for (uint64_t HandleId : Record.HandleIds) {
      RememberReleasedHandle(HandleId);
      Handles.erase(HandleId);
    }
    // Release the potentially large per-generation slot and handle buffers.
    fextl::vector<uint64_t>{}.swap(Record.HandleIds);
    fextl::vector<uint64_t>{}.swap(Record.TableSlots);
    break;
  case CodeReleaseResult::Deferred:
    Record.RetirementStatus = CodeRetirementStatus::Deferred;
    RetirementRetryPending = true;
    break;
  case CodeReleaseResult::Unsupported:
  default:
    Record.RetirementStatus = CodeRetirementStatus::Unsupported;
    RetirementRetryPending = true;
    break;
  }
  return true;
}

void BatchModuleCodeManager::PruneReleasedGenerations() {
  // Release callbacks may re-enter DestroyFunction. Keep records stable until
  // the outer callback and its caller have returned to a safe point. A batch
  // similarly compacts only after its outermost destruction loop has ended.
  if (ReleaseCallbackDepth != 0 || DestroyBatchDepth != 0 ||
      !std::exchange(ReleasedGenerationsPending, false)) {
    return;
  }
  CommittedGenerations.erase(
      std::remove_if(CommittedGenerations.begin(), CommittedGenerations.end(),
                     [](GenerationRecord const &Record) {
                       return Record.RetirementStatus == CodeRetirementStatus::Released;
                     }),
      CommittedGenerations.end());
}

void BatchModuleCodeManager::RememberReleasedHandle(uint64_t HandleId) {
  auto Next = std::lower_bound(
      ReleasedHandleRanges.begin(), ReleasedHandleRanges.end(), HandleId,
      [](ReleasedHandleRange const &Range, uint64_t Id) {
        return Range.First < Id;
      });
  auto Previous = Next == ReleasedHandleRanges.begin()
                      ? ReleasedHandleRanges.end()
                      : Next - 1;

  if (Next != ReleasedHandleRanges.end() && Next->First == HandleId) {
    return;
  }
  if (Previous != ReleasedHandleRanges.end() && Previous->Last >= HandleId) {
    return;
  }

  const bool JoinsPrevious =
      Previous != ReleasedHandleRanges.end() &&
      Previous->Last != UINT64_MAX && Previous->Last + 1 == HandleId;
  const bool JoinsNext =
      Next != ReleasedHandleRanges.end() && HandleId != UINT64_MAX &&
      HandleId + 1 == Next->First;

  if (JoinsPrevious && JoinsNext) {
    Previous->Last = Next->Last;
    ReleasedHandleRanges.erase(Next);
  } else if (JoinsPrevious) {
    Previous->Last = HandleId;
  } else if (JoinsNext) {
    Next->First = HandleId;
  } else {
    ReleasedHandleRanges.insert(Next, ReleasedHandleRange{HandleId, HandleId});
  }
}

bool BatchModuleCodeManager::IsReleasedHandle(uint64_t HandleId) const {
  auto Iter = std::lower_bound(
      ReleasedHandleRanges.begin(), ReleasedHandleRanges.end(), HandleId,
      [](ReleasedHandleRange const &Range, uint64_t Id) {
        return Range.Last < Id;
      });
  return Iter != ReleasedHandleRanges.end() && Iter->First <= HandleId;
}

void BatchModuleCodeManager::DestroyFunctions(std::span<const CodeHandle> Handles) {
  LOGMAN_THROW_A_FMT(DestroyBatchDepth != UINT32_MAX, "CodeManager destruction nesting exhausted");
  struct BatchScope {
    BatchModuleCodeManager &Manager;
    explicit BatchScope(BatchModuleCodeManager &Manager_) : Manager{Manager_} {
      ++Manager.DestroyBatchDepth;
    }
    ~BatchScope() {
      --Manager.DestroyBatchDepth;
      Manager.PruneReleasedGenerations();
    }
  } Scope{*this};
  for (CodeHandle Handle : Handles) DestroyFunction(Handle);
}

void BatchModuleCodeManager::DestroyFunction(CodeHandle Handle) {
  HandleRecord *Function = FindHandle(Handle);
  if (Function == nullptr || Function->State == FunctionState::Destroyed) {
    return;
  }

  // This is a logical invalidation. The caller must be quiescent; table/module
  // retirement is attempted only after every handle in the generation dies.
  Function->State = FunctionState::Destroyed;
  if (GenerationRecord *Record = FindGeneration(Function->Generation)) {
    if (!TryRetireGeneration(*Record)) {
      LOGMAN_MSG_A_FMT(
          "CodeManager could not reserve released-handle retirement metadata");
    }
    // Function and Record may be invalidated below; neither is used again.
    PruneReleasedGenerations();
  }
}

std::optional<uint64_t>
BatchModuleCodeManager::ResolveFunction(CodeHandle Handle) const {
  HandleRecord const *Function = FindHandle(Handle);
  if (Function == nullptr || Function->State != FunctionState::Ready) {
    return std::nullopt;
  }
  return Function->TableSlot;
}

std::optional<uint32_t>
BatchModuleCodeManager::FindFunctionImport(const char *Module,
                                           const char *Field) const {
  if (Module == nullptr || Field == nullptr) {
    return std::nullopt;
  }
  uint32_t ImportIndex = 0;
  for (FunctionImport const &Import : Cfg.FunctionImports) {
    if (NameEquals(Import.Module, Module) && NameEquals(Import.Field, Field)) {
      return ImportIndex;
    }
    if (ImportIndex == UINT32_MAX) {
      return std::nullopt;
    }
    ++ImportIndex;
  }
  return std::nullopt;
}

CodeRetirementStatus
BatchModuleCodeManager::GetRetirementStatus(CodeHandle Handle) const {
  HandleRecord const *Function = FindHandle(Handle);
  if (Function == nullptr) {
    return Handle.Valid() && IsReleasedHandle(Handle.Id())
               ? CodeRetirementStatus::Released
               : CodeRetirementStatus::Unknown;
  }
  if (GenerationRecord const *Record = FindGeneration(Function->Generation)) {
    return Record->RetirementStatus;
  }
  return CodeRetirementStatus::NotRetired;
}

BatchModuleCodeManager::HandleRecord *
BatchModuleCodeManager::FindHandle(CodeHandle Handle) {
  if (!Handle.Valid()) {
    return nullptr;
  }
  auto Iter = Handles.find(Handle.Id());
  return Iter == Handles.end() ? nullptr : &Iter->second;
}

BatchModuleCodeManager::HandleRecord const *
BatchModuleCodeManager::FindHandle(CodeHandle Handle) const {
  if (!Handle.Valid()) {
    return nullptr;
  }
  auto Iter = Handles.find(Handle.Id());
  return Iter == Handles.end() ? nullptr : &Iter->second;
}

BatchModuleCodeManager::GenerationRecord *
BatchModuleCodeManager::FindGeneration(uint32_t Number) {
  const auto Iter = std::lower_bound(CommittedGenerations.begin(), CommittedGenerations.end(), Number,
                                    [](GenerationRecord const &Record, uint32_t Value) { return Record.Number < Value; });
  return Iter != CommittedGenerations.end() && Iter->Number == Number ? &*Iter : nullptr;
}

BatchModuleCodeManager::GenerationRecord const *
BatchModuleCodeManager::FindGeneration(uint32_t Number) const {
  const auto Iter = std::lower_bound(CommittedGenerations.begin(), CommittedGenerations.end(), Number,
                                    [](GenerationRecord const &Record, uint32_t Value) { return Record.Number < Value; });
  return Iter != CommittedGenerations.end() && Iter->Number == Number ? &*Iter : nullptr;
}

} // namespace FEXCore::CPU
