// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: CodeManager publication, retry, handle invalidation and retirement tests.
$end_info$
*/

#include "Interface/Core/CodeManager.h"

#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace FEXCore::Utils {
char const *FormatInto(char const *Format, ...) {
  (void)Format;
  return Format;
}

void LogMessage(char const *, char const *) {}

[[noreturn]] void LogFatal(char const *) { std::abort(); }
} // namespace FEXCore::Utils

namespace {
using namespace FEXCore::CPU;

constexpr uint8_t BodyBytes[] = {0x00, 0x42, 0x00, 0x0F, 0x0B};
WasmFunctionBody Body() { return {BodyBytes, sizeof(BodyBytes)}; }

uint32_t ReadULEB32(std::vector<uint8_t> const &Bytes, size_t &Cursor,
                    size_t End) {
  uint32_t Value = 0;
  uint32_t Shift = 0;
  while (Cursor < End && Shift < 35) {
    const uint8_t Byte = Bytes[Cursor++];
    assert(!(Shift == 28 && (Byte & 0xF0) != 0));
    Value |= static_cast<uint32_t>(Byte & 0x7F) << Shift;
    if ((Byte & 0x80) == 0) {
      return Value;
    }
    Shift += 7;
  }
  assert(false && "invalid ULEB32 in generated Wasm module");
  return 0;
}

std::optional<uint32_t> FindFunctionExportIndex(
    std::vector<uint8_t> const &Bytes, std::string_view WantedName) {
  static constexpr uint8_t Magic[] = {0x00, 0x61, 0x73, 0x6D,
                                      0x01, 0x00, 0x00, 0x00};
  assert(Bytes.size() >= sizeof(Magic));
  for (size_t I = 0; I < sizeof(Magic); ++I) {
    assert(Bytes[I] == Magic[I]);
  }

  size_t Cursor = sizeof(Magic);
  while (Cursor < Bytes.size()) {
    const uint8_t SectionID = Bytes[Cursor++];
    const uint32_t SectionSize = ReadULEB32(Bytes, Cursor, Bytes.size());
    assert(Bytes.size() - Cursor >= SectionSize);
    const size_t SectionEnd = Cursor + SectionSize;
    if (SectionID != 7) {
      Cursor = SectionEnd;
      continue;
    }

    const uint32_t ExportCount = ReadULEB32(Bytes, Cursor, SectionEnd);
    for (uint32_t I = 0; I < ExportCount; ++I) {
      const uint32_t NameSize = ReadULEB32(Bytes, Cursor, SectionEnd);
      assert(SectionEnd - Cursor >= NameSize + 1);
      std::string_view Name{reinterpret_cast<char const *>(Bytes.data() + Cursor),
                            NameSize};
      Cursor += NameSize;
      const uint8_t Kind = Bytes[Cursor++];
      const uint32_t Index = ReadULEB32(Bytes, Cursor, SectionEnd);
      if (Kind == 0 && Name == WantedName) {
        return Index;
      }
    }
    assert(Cursor == SectionEnd);
    return std::nullopt;
  }
  return std::nullopt;
}

struct CommitState {
  size_t FailuresRemaining = 3;
  std::vector<uint32_t> Generations;
  std::vector<size_t> FunctionCounts;
  std::vector<std::vector<uint8_t>> ModuleBytes;

  static bool Commit(void *Opaque, uint32_t Generation, uint8_t const *Bytes,
                     size_t Size, uint64_t *Slots, size_t FunctionCount) {
    auto &State = *static_cast<CommitState *>(Opaque);
    assert(Bytes != nullptr && Size >= 8);
    assert(Bytes[0] == 0x00 && Bytes[1] == 0x61 && Bytes[2] == 0x73 &&
           Bytes[3] == 0x6D);
    State.Generations.push_back(Generation);
    State.FunctionCounts.push_back(FunctionCount);
    State.ModuleBytes.emplace_back(Bytes, Bytes + Size);

    // Deliberately write slot output even on failure. The manager must not
    // expose it unless the callback returns true.
    for (size_t I = 0; I < FunctionCount; ++I) {
      Slots[I] = Generation == 0 ? 17 + I * 26 : 113 + I * 42;
    }
    if (State.FailuresRemaining != 0) {
      --State.FailuresRemaining;
      return false;
    }
    return true;
  }
};

struct ReleaseState {
  std::vector<uint32_t> Generations;
  std::vector<std::vector<uint64_t>> Slots;
  std::vector<CodeReleaseResult> Results{
      CodeReleaseResult::Deferred,
      CodeReleaseResult::Released,
      CodeReleaseResult::Unsupported,
      CodeReleaseResult::Released,
  };

  static CodeReleaseResult Release(void *Opaque, uint32_t Generation,
                                   uint64_t const *Slots,
                                   size_t FunctionCount) {
    auto &State = *static_cast<ReleaseState *>(Opaque);
    State.Generations.push_back(Generation);
    State.Slots.emplace_back(Slots, Slots + FunctionCount);
    assert(State.Generations.size() <= State.Results.size());
    return State.Results[State.Generations.size() - 1];
  }
};

struct ImportCommitState {
  std::vector<uint8_t> ModuleBytes;

  static bool Commit(void *Opaque, uint32_t, uint8_t const *Bytes, size_t Size,
                     uint64_t *Slots, size_t FunctionCount) {
    auto &State = *static_cast<ImportCommitState *>(Opaque);
    assert(FunctionCount == 2);
    State.ModuleBytes.assign(Bytes, Bytes + Size);
    Slots[0] = 701;
    Slots[1] = 709;
    return true;
  }
};

struct TestEnvironment final : JITEnvironment {
  uint32_t NumImports() const override { return 1; }
};

void TestPendingFailureRetryAndRetirement() {
  // Commit and release share the manager's opaque user-data pointer.
  struct CallbackState {
    CommitState Commit;
    ReleaseState Release;
  } Callbacks;
  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 2;
  Config.MaximumMemoryPages = 262144;
  Config.UserData = &Callbacks;
  Config.Commit = [](void *Opaque, uint32_t Generation, uint8_t const *Bytes,
                     size_t Size, uint64_t *Slots,
                     size_t FunctionCount) -> bool {
    auto &State = *static_cast<CallbackState *>(Opaque);
    return CommitState::Commit(&State.Commit, Generation, Bytes, Size, Slots,
                               FunctionCount);
  };
  Config.Release = [](void *Opaque, uint32_t Generation, uint64_t const *Slots,
                      size_t FunctionCount) -> CodeReleaseResult {
    auto &State = *static_cast<CallbackState *>(Opaque);
    return ReleaseState::Release(&State.Release, Generation, Slots,
                                 FunctionCount);
  };

  BatchModuleCodeManager Manager{Config};
  CodeEmitter::FunctionType Type{{CodeEmitter::ValType::I64},
                                 {CodeEmitter::ValType::I64}};
  CodeHandle H0 = Manager.CreateFunction(Body(), Type, nullptr);
  CodeHandle H1 =
      Manager.CreateFunction(Body(), Type, nullptr); // auto-flush fails
  assert(H0.Valid() && H1.Valid());
  assert(!Manager.ResolveFunction(H0).has_value());
  assert(!Manager.ResolveFunction(H1).has_value());
  assert(Manager.GetRetirementStatus(H0) == CodeRetirementStatus::NotRetired);

  assert(!Manager.Flush());
  assert(!Manager.ResolveFunction(H0).has_value());

  // A new function is refused until the failed generation can be retried.
  CodeHandle Rejected = Manager.CreateFunction(Body(), Type, nullptr);
  assert(!Rejected.Valid());
  assert(Callbacks.Commit.Generations == std::vector<uint32_t>({0, 0, 0}));
  assert(Callbacks.Commit.FunctionCounts == std::vector<size_t>({2, 2, 2}));
  assert(Callbacks.Commit.ModuleBytes[0] == Callbacks.Commit.ModuleBytes[1]);
  assert(Callbacks.Commit.ModuleBytes[1] == Callbacks.Commit.ModuleBytes[2]);
  assert(!Manager.ResolveFunction(H0).has_value());

  // Explicit retry commits the same pending generation and returns real slots
  // that are unrelated to either the generation number or opaque handle IDs.
  assert(Manager.Flush());
  assert(Manager.ResolveFunction(H0) == std::optional<uint64_t>{17});
  assert(Manager.ResolveFunction(H1) == std::optional<uint64_t>{43});
  assert(H0.Id() != 17 && H1.Id() != 43);

  CodeHandle H2 = Manager.CreateFunction(Body(), Type, nullptr);
  CodeHandle H3 =
      Manager.CreateFunction(Body(), Type, nullptr); // generation 1 commits
  assert(H2.Valid() && H3.Valid());
  assert(Manager.ResolveFunction(H2) == std::optional<uint64_t>{113});
  assert(Manager.ResolveFunction(H3) == std::optional<uint64_t>{155});
  assert(Callbacks.Commit.Generations ==
         std::vector<uint32_t>({0, 0, 0, 0, 1}));
  assert(Callbacks.Commit.FunctionCounts ==
         std::vector<size_t>({2, 2, 2, 2, 2}));

  Manager.DestroyFunction(H0);
  assert(!Manager.ResolveFunction(H0).has_value());
  assert(Manager.ResolveFunction(H1) == std::optional<uint64_t>{43});
  assert(Callbacks.Release.Generations.empty());

  Manager.DestroyFunction(H1);
  assert(!Manager.ResolveFunction(H1).has_value());
  assert(Callbacks.Release.Generations == std::vector<uint32_t>{0});
  assert(Callbacks.Release.Slots[0] == std::vector<uint64_t>({17, 43}));
  assert(Manager.GetRetirementStatus(H0) == CodeRetirementStatus::Deferred);
  assert(Manager.GetRetirementStatus(H1) == CodeRetirementStatus::Deferred);

  // Flush retries retirement without releasing an active generation.
  assert(Manager.Flush());
  assert(Manager.GetRetirementStatus(H0) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(H1) == CodeRetirementStatus::Released);
  assert(!Manager.ResolveFunction(H0).has_value());
  assert(!Manager.ResolveFunction(H1).has_value());
  assert(Manager.GetRetirementStatus(CodeHandle::FromId(4)) ==
         CodeRetirementStatus::Unknown);
  Manager.DestroyFunction(H0);
  assert(Manager.GetRetirementStatus(H0) == CodeRetirementStatus::Released);
  assert(Manager.ResolveFunction(H2) == std::optional<uint64_t>{113});

  Manager.DestroyFunction(H2);
  assert(Manager.GetRetirementStatus(H2) == CodeRetirementStatus::NotRetired);
  Manager.DestroyFunction(H3);
  assert(Manager.GetRetirementStatus(H3) == CodeRetirementStatus::Unsupported);
  assert(Callbacks.Release.Generations == std::vector<uint32_t>({0, 0, 1}));
  assert(Callbacks.Release.Slots[2] == std::vector<uint64_t>({113, 155}));

  assert(Manager.Flush());
  assert(Manager.GetRetirementStatus(H2) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(H3) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(CodeHandle::FromId(4)) ==
         CodeRetirementStatus::Unknown);
  assert(Manager.GetRetirementStatus(CodeHandle{}) ==
         CodeRetirementStatus::Unknown);
}

void TestReentrantDestroySchedulesAnEarlierGeneration() {
  struct CallbackState {
    BatchModuleCodeManager *Manager {};
    CodeHandle Earlier;
    std::vector<uint32_t> Releases;
  } Callbacks;
  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 1;
  Config.MaximumMemoryPages = 262144;
  Config.UserData = &Callbacks;
  Config.Commit = [](void *, uint32_t Generation, uint8_t const *, size_t,
                     uint64_t *Slots, size_t Count) {
    assert(Count == 1);
    Slots[0] = 17 + Generation;
    return true;
  };
  Config.Release = [](void *Opaque, uint32_t Generation, uint64_t const *Slots,
                      size_t Count) {
    auto &State = *static_cast<CallbackState *>(Opaque);
    assert(Count == 1 && Slots[0] == 17 + Generation);
    State.Releases.push_back(Generation);
    if (State.Releases.size() == 1) {
      return CodeReleaseResult::Deferred;
    }
    if (Generation == 1) {
      State.Manager->DestroyFunction(State.Earlier);
      assert(State.Releases.size() == 2);
      assert(!State.Manager->ResolveFunction(State.Earlier));
    }
    return CodeReleaseResult::Released;
  };
  BatchModuleCodeManager Manager{Config};
  Callbacks.Manager = &Manager;
  const auto Type = CodeEmitter::BlockABIType();
  Callbacks.Earlier = Manager.CreateFunction(Body(), Type, nullptr);
  const auto Later = Manager.CreateFunction(Body(), Type, nullptr);
  assert(Manager.ResolveFunction(Callbacks.Earlier) == std::optional<uint64_t>{17});
  assert(Manager.ResolveFunction(Later) == std::optional<uint64_t>{18});

  Manager.DestroyFunction(Later);
  assert(Manager.GetRetirementStatus(Later) == CodeRetirementStatus::Deferred);
  assert(Manager.Flush());
  assert(Callbacks.Releases == std::vector<uint32_t>({1, 1}));
  assert(Manager.GetRetirementStatus(Later) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(Callbacks.Earlier) == CodeRetirementStatus::NotRetired);

  assert(Manager.Flush());
  assert(Callbacks.Releases == std::vector<uint32_t>({1, 1, 0}));
  assert(Manager.GetRetirementStatus(Callbacks.Earlier) == CodeRetirementStatus::Released);
}

void TestAbandonedPublicationDoesNotPoisonNextCompilation() {
  struct State {
    unsigned Calls {};
    std::vector<uint8_t> RejectedModule;
  } Callback;
  BatchModuleCodeManager::Config Config;
  Config.MaximumMemoryPages = 262144;
  Config.UserData = &Callback;
  Config.Commit = [](void *Opaque, uint32_t, uint8_t const *Bytes, size_t Size, uint64_t *Slots, size_t FunctionCount) {
    auto &Data = *static_cast<State *>(Opaque);
    assert(FunctionCount == 1);
    std::vector<uint8_t> Module{Bytes, Bytes + Size};
    if (++Data.Calls == 1) {
      Data.RejectedModule = std::move(Module);
      return false;
    }
    assert(Module != Data.RejectedModule);
    Slots[0] = 91;
    return true;
  };
  BatchModuleCodeManager Manager{Config};
  const auto Type = CodeEmitter::BlockABIType();
  const auto Rejected = Manager.CreateFunction(Body(), Type, nullptr);
  assert(Rejected.Valid());
  assert(!Manager.Flush());
  Manager.DestroyFunction(Rejected);

  constexpr uint8_t NewBody[] = {0x00, 0x42, 0x01, 0x0f, 0x0b};
  const auto Replacement = Manager.CreateFunction({NewBody, sizeof(NewBody)}, Type, nullptr);
  assert(Replacement.Valid() && Replacement.Id() != Rejected.Id());
  assert(Manager.GetRetirementStatus(Rejected) == CodeRetirementStatus::Released);
  assert(Manager.Flush());
  assert(Callback.Calls == 2);
  assert(Manager.ResolveFunction(Replacement) == std::optional<uint64_t>{91});
  assert(!Manager.ResolveFunction(Rejected));
}

void TestUnsupportedEnvironmentIsRejected() {
  struct CallbackState {
    CommitState Commit;
  } Callbacks;
  BatchModuleCodeManager::Config Config;
  Config.MaximumMemoryPages = 262144;
  Config.Commit = [](void *Opaque, uint32_t Generation, uint8_t const *Bytes,
                     size_t Size, uint64_t *Slots,
                     size_t FunctionCount) -> bool {
    auto &State = *static_cast<CallbackState *>(Opaque);
    return CommitState::Commit(&State.Commit, Generation, Bytes, Size, Slots,
                               FunctionCount);
  };
  Config.UserData = &Callbacks;
  BatchModuleCodeManager Manager{Config};
  CodeEmitter::FunctionType Type{{CodeEmitter::ValType::I64},
                                 {CodeEmitter::ValType::I64}};
  TestEnvironment Env;
  assert(!Manager.CreateFunction(Body(), Type, &Env).Valid());
  assert(Manager.Flush());
  assert(Callbacks.Commit.Generations.empty());
}

void TestFunctionImportsUseAbsoluteIndicesAndDefinedExportNames(
    std::vector<uint8_t> *DumpModule) {
  ImportCommitState Callbacks;
  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 2;
  Config.MaximumMemoryPages = 262144;
  Config.UserData = &Callbacks;
  Config.Commit = ImportCommitState::Commit;

  BatchModuleCodeManager::FunctionImport Import;
  Import.Module = CodeEmitter::WasmName{"env"};
  Import.Field = CodeEmitter::WasmName{"FEXWasmThunk"};
  Import.Type = CodeEmitter::FunctionType{
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {}};
  Config.FunctionImports.push_back(Import);

  BatchModuleCodeManager Manager{Config};
  const auto ImportIndex = Manager.FindFunctionImport("env", "FEXWasmThunk");
  assert(ImportIndex == std::optional<uint32_t>{0});
  assert(!Manager.FindFunctionImport("env", "missing").has_value());
  assert(!Manager.FindFunctionImport(nullptr, "FEXWasmThunk").has_value());

  CodeEmitter::FunctionEmitter Emitter{{CodeEmitter::ValType::I64}};
  for (int64_t I = 1; I <= 6; ++I) {
    Emitter.I64Const(I);
  }
  Emitter.Call(*ImportIndex);
  Emitter.I64Const(0x1234);
  const WasmFunctionBody BodyWithImportCall = Emitter.Finish();
  const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();
  CodeHandle H0 = Manager.CreateFunction(BodyWithImportCall, BlockType, nullptr);
  CodeHandle H1 = Manager.CreateFunction(BodyWithImportCall, BlockType, nullptr);

  assert(H0.Valid() && H1.Valid());
  assert(Manager.ResolveFunction(H0) == std::optional<uint64_t>{701});
  assert(Manager.ResolveFunction(H1) == std::optional<uint64_t>{709});
  assert(!Callbacks.ModuleBytes.empty());

  static constexpr char ImportField[] = "FEXWasmThunk";
  assert(std::search(Callbacks.ModuleBytes.begin(), Callbacks.ModuleBytes.end(),
                     ImportField, ImportField + sizeof(ImportField) - 1) !=
         Callbacks.ModuleBytes.end());
  assert(FindFunctionExportIndex(Callbacks.ModuleBytes, "b0") ==
         std::optional<uint32_t>{1});
  assert(FindFunctionExportIndex(Callbacks.ModuleBytes, "b1") ==
         std::optional<uint32_t>{2});

  if (DumpModule != nullptr) {
    *DumpModule = Callbacks.ModuleBytes;
  }
}

} // namespace

int main(int Argc, char **Argv) {
  assert(Argc <= 2);
  TestPendingFailureRetryAndRetirement();
  TestReentrantDestroySchedulesAnEarlierGeneration();
  TestAbandonedPublicationDoesNotPoisonNextCompilation();
  TestUnsupportedEnvironmentIsRejected();
  std::vector<uint8_t> ImportedModule;
  TestFunctionImportsUseAbsoluteIndicesAndDefinedExportNames(&ImportedModule);

  // Optional binary output lets the private Node probe execute the actual
  // CodeManager module without making ordinary unit-test runs write files.
  if (Argc == 2) {
    std::ofstream Output{Argv[1], std::ios::binary};
    assert(Output.good());
    Output.write(reinterpret_cast<char const *>(ImportedModule.data()),
                 static_cast<std::streamsize>(ImportedModule.size()));
    assert(Output.good());
  }
  std::puts("TestCodeManager: all pass");
  return 0;
}
