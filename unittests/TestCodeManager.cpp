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
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace FEXCore::Utils {
char const *FormatInto(char const *Format, ...) {
  (void)Format;
  return Format;
}

void LogMessage(char const *, char const *) {}

bool ThrowOnFatalForTest = false;
[[noreturn]] void LogFatal(char const *) {
  if (ThrowOnFatalForTest) throw std::runtime_error("expected broken bridge contract");
  std::abort();
}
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
  size_t ExpectedFunctionCount = 2;
  uint64_t NextSlot = 701;
  std::vector<uint8_t> ModuleBytes;

  static bool Commit(void *Opaque, uint32_t, uint8_t const *Bytes, size_t Size,
                     uint64_t *Slots, size_t FunctionCount) {
    auto &State = *static_cast<ImportCommitState *>(Opaque);
    assert(FunctionCount == State.ExpectedFunctionCount);
    State.ModuleBytes.assign(Bytes, Bytes + Size);
    for (size_t I = 0; I < FunctionCount; ++I) {
      Slots[I] = State.NextSlot;
      State.NextSlot += 8;
    }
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

void TestReentrantDestroySchedulesAnEarlierGeneration(uint64_t MaximumTableSlot = 0) {
  struct CallbackState {
    BatchModuleCodeManager *Manager {};
    CodeHandle Earlier;
    std::vector<uint32_t> Releases;
  } Callbacks;
  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 1;
  Config.MaximumTableSlot = MaximumTableSlot;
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

  CodeManager &Base = Manager;
  Base.DestroyFunctions(std::span<const CodeHandle>{&Later, 1});
  assert(Manager.GetRetirementStatus(Later) == CodeRetirementStatus::Deferred);
  assert(Manager.Flush());
  assert(Callbacks.Releases == std::vector<uint32_t>({1, 1}));
  assert(Manager.GetRetirementStatus(Later) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(Callbacks.Earlier) == CodeRetirementStatus::NotRetired);

  assert(Manager.Flush());
  assert(Callbacks.Releases == std::vector<uint32_t>({1, 1, 0}));
  assert(Manager.GetRetirementStatus(Callbacks.Earlier) == CodeRetirementStatus::Released);
}

void TestBoundedSlotRetryAndReuse() {
  struct State {
    bool Fail = true;
    uint32_t Releases = 0;
  } State;
  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 1;
  Config.MaximumMemoryPages = 262144;
  Config.MaximumTableSlot = 2;
  Config.UserData = &State;
  Config.Commit = [](void *Opaque, uint32_t Generation, uint8_t const *, size_t,
                     uint64_t *Slots, size_t Count) {
    auto &S = *static_cast<struct State *>(Opaque);
    assert(Count == 1);
    Slots[0] = S.Fail ? 12345 : Generation == 1 ? 2 : 0;
    if (S.Fail) {
      S.Fail = false;
      return false;
    }
    return true;
  };
  Config.Release = [](void *Opaque, uint32_t Generation, uint64_t const *, size_t) {
    auto &S = *static_cast<struct State *>(Opaque);
    if (Generation == 0) {
      ++S.Releases;
      if (S.Releases == 1) return CodeReleaseResult::Deferred;
      if (S.Releases == 2) return CodeReleaseResult::Unsupported;
    }
    return CodeReleaseResult::Released;
  };
  BatchModuleCodeManager Manager{Config};
  const auto Type = CodeEmitter::BlockABIType();
  auto First = Manager.CreateFunction(Body(), Type, nullptr);
  assert(First.Valid() && !Manager.ResolveFunction(First));
  assert(Manager.Flush());
  assert(Manager.ResolveFunction(First) == std::optional<uint64_t>{0});
  Manager.DestroyFunction(First);
  assert(Manager.GetRetirementStatus(First) == CodeRetirementStatus::Deferred);
  auto Second = Manager.CreateFunction(Body(), Type, nullptr);
  assert(Manager.ResolveFunction(Second) == std::optional<uint64_t>{2});
  assert(Manager.GetRetirementStatus(First) == CodeRetirementStatus::Unsupported);
  assert(Manager.Flush());
  assert(Manager.GetRetirementStatus(First) == CodeRetirementStatus::Released);
  auto Reused = Manager.CreateFunction(Body(), Type, nullptr);
  assert(Manager.ResolveFunction(Reused) == std::optional<uint64_t>{0});
  assert(Manager.ResolveFunction(Second) == std::optional<uint64_t>{2});
  Manager.DestroyFunction(Second);
  Manager.DestroyFunction(Reused);
  assert(Manager.GetRetirementStatus(Second) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(Reused) == CodeRetirementStatus::Released);
}

void TestBatchedRetirementNestingAndException() {
  struct State {
    BatchModuleCodeManager *Manager = nullptr;
    CodeHandle Nested;
    bool ThrowOnce = true;
    std::vector<uint32_t> Releases;
  } State;
  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 1;
  Config.MaximumMemoryPages = 262144;
  Config.MaximumTableSlot = 8;
  Config.UserData = &State;
  Config.Commit = [](void *, uint32_t Generation, uint8_t const *, size_t,
                     uint64_t *Slots, size_t Count) {
    assert(Count == 1);
    Slots[0] = Generation;
    return true;
  };
  Config.Release = [](void *Opaque, uint32_t Generation, uint64_t const *, size_t) {
    auto &S = *static_cast<struct State *>(Opaque);
    S.Releases.push_back(Generation);
    if (Generation == 1) {
      S.Manager->DestroyFunctions(std::span<const CodeHandle>{&S.Nested, 1});
      assert(!S.Manager->ResolveFunction(S.Nested));
    }
    if (Generation == 0 && S.ThrowOnce) {
      S.ThrowOnce = false;
      throw std::runtime_error("release failed once");
    }
    return CodeReleaseResult::Released;
  };
  BatchModuleCodeManager Manager{Config};
  State.Manager = &Manager;
  const auto Type = CodeEmitter::BlockABIType();
  auto First = Manager.CreateFunction(Body(), Type, nullptr);
  auto Second = Manager.CreateFunction(Body(), Type, nullptr);
  auto Keep = Manager.CreateFunction(Body(), Type, nullptr);
  State.Nested = Manager.CreateFunction(Body(), Type, nullptr);
  const CodeHandle Batch[] = {Second, Second, CodeHandle{}, First};
  bool Threw = false;
  try {
    Manager.DestroyFunctions(Batch);
  } catch (std::runtime_error const &) {
    Threw = true;
  }
  assert(Threw);
  assert(!Manager.ResolveFunction(First));
  assert(!Manager.ResolveFunction(Second));
  assert(!Manager.ResolveFunction(State.Nested));
  assert(Manager.GetRetirementStatus(Second) == CodeRetirementStatus::Released);
  assert(Manager.ResolveFunction(Keep) == std::optional<uint64_t>{2});
  assert(Manager.Flush());
  assert(State.Releases == std::vector<uint32_t>({1, 0, 0, 3}));
  assert(Manager.GetRetirementStatus(First) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(State.Nested) == CodeRetirementStatus::Released);
  assert(Manager.ResolveFunction(Keep) == std::optional<uint64_t>{2});
  Manager.DestroyFunctions(std::span<const CodeHandle>{&Keep, 1});
  assert(Manager.GetRetirementStatus(Keep) == CodeRetirementStatus::Released);
  assert(Manager.ResolveFunction(Manager.CreateFunction(Body(), Type, nullptr)) == std::optional<uint64_t>{4});
}

void TestBoundedSlotsRejectBrokenBridge() {
  for (uint32_t Mode = 0; Mode < 5; ++Mode) {
    BatchModuleCodeManager::Config Config;
    Config.MaximumMemoryPages = 262144;
    Config.MaximumTableSlot = 2;
    Config.BlocksPerGeneration = Mode == 2 ? 2 : 1;
    Config.UserData = &Mode;
    Config.Commit = [](void *Opaque, uint32_t, uint8_t const *, size_t,
                       uint64_t *Slots, size_t Count) {
      const auto Mode = *static_cast<uint32_t *>(Opaque);
      for (size_t I = 0; I < Count; ++I) {
        Slots[I] = Mode == 0 ? 3 : Mode == 1 ? ~uint64_t{0} : 0;
      }
      return true;
    };
    Config.Release = [](void *Opaque, uint32_t, uint64_t const *, size_t) {
      return *static_cast<uint32_t *>(Opaque) == 4 ? CodeReleaseResult::Unsupported
                                                 : CodeReleaseResult::Deferred;
    };
    BatchModuleCodeManager Manager{Config};
    const auto Type = CodeEmitter::BlockABIType();
    if (Mode >= 3) {
      const auto First = Manager.CreateFunction(Body(), Type, nullptr);
      Manager.DestroyFunction(First);
      assert(Manager.GetRetirementStatus(First) == (Mode == 4 ? CodeRetirementStatus::Unsupported
                                                           : CodeRetirementStatus::Deferred));
    }
    bool Rejected = false;
    FEXCore::Utils::ThrowOnFatalForTest = true;
    try {
      Manager.CreateFunction(Body(), Type, nullptr);
      if (Mode == 2) Manager.CreateFunction(Body(), Type, nullptr);
    } catch (std::runtime_error const &) {
      Rejected = true;
    }
    FEXCore::Utils::ThrowOnFatalForTest = false;
    assert(Rejected);
  }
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
  Import.Field = CodeEmitter::WasmName{"WafexThunk"};
  Import.Type = CodeEmitter::FunctionType{
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {}};
  Config.FunctionImports.push_back(Import);

  BatchModuleCodeManager Manager{Config};
  const auto ImportIndex = Manager.FindFunctionImport("env", "WafexThunk");
  assert(ImportIndex == std::optional<uint32_t>{0});
  assert(!Manager.FindFunctionImport("env", "missing").has_value());
  assert(!Manager.FindFunctionImport(nullptr, "WafexThunk").has_value());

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

  static constexpr char ImportField[] = "WafexThunk";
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

void TestPerModuleUsedImportsSubsetAndEmpty() {
  ImportCommitState Callbacks;
  Callbacks.ExpectedFunctionCount = 1;
  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 1;
  Config.MaximumMemoryPages = 262144;
  Config.UserData = &Callbacks;
  Config.Commit = ImportCommitState::Commit;

  BatchModuleCodeManager::FunctionImport FirstImport;
  FirstImport.Module = CodeEmitter::WasmName{"env"};
  FirstImport.Field = CodeEmitter::WasmName{"UnusedImportZero"};
  FirstImport.Type = CodeEmitter::FunctionType{
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {}};
  BatchModuleCodeManager::FunctionImport SecondImport;
  SecondImport.Module = CodeEmitter::WasmName{"env"};
  SecondImport.Field = CodeEmitter::WasmName{"SelectedImportOne"};
  SecondImport.Type = FirstImport.Type;
  Config.FunctionImports.push_back(FirstImport);
  Config.FunctionImports.push_back(SecondImport);

  BatchModuleCodeManager Manager{Config};
  const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();

  // 1. Explicit empty UsedImports: neither import emitted, export "b0" is index 0.
  CodeEmitter::FunctionEmitter PlainEmitter{{CodeEmitter::ValType::I64}};
  PlainEmitter.I64Const(0x1111);
  CodeHandle HEmpty = Manager.CreateFunction(
      PlainEmitter.Finish(), BlockType, nullptr, std::span<const uint32_t>{});
  assert(HEmpty.Valid() && Manager.ResolveFunction(HEmpty).has_value());
  assert(FindFunctionExportIndex(Callbacks.ModuleBytes, "b0") ==
         std::optional<uint32_t>{0});

  // 2. Explicit 1-element subset {1}: only SelectedImportOne emitted, export "b0" is index 1.
  CodeEmitter::FunctionEmitter CallEmitter{{CodeEmitter::ValType::I64}};
  for (int64_t I = 1; I <= 6; ++I) {
    CallEmitter.I64Const(I);
  }
  CallEmitter.Call(0);
  CallEmitter.I64Const(0x2222);
  const uint32_t Subset[] = {1};
  CodeHandle HSubset = Manager.CreateFunction(
      CallEmitter.Finish(), BlockType, nullptr, std::span<const uint32_t>{Subset});
  assert(HSubset.Valid() && Manager.ResolveFunction(HSubset).has_value());
  assert(FindFunctionExportIndex(Callbacks.ModuleBytes, "b0") ==
         std::optional<uint32_t>{1});

  // 3. Default std::nullopt: both imports emitted, export "b0" is index 2.
  CodeEmitter::FunctionEmitter DefaultEmitter{{CodeEmitter::ValType::I64}};
  DefaultEmitter.I64Const(0x3333);
  CodeHandle HDefault = Manager.CreateFunction(
      DefaultEmitter.Finish(), BlockType, nullptr);
  assert(HDefault.Valid() && Manager.ResolveFunction(HDefault).has_value());
  assert(FindFunctionExportIndex(Callbacks.ModuleBytes, "b0") ==
         std::optional<uint32_t>{2});
}

void TestResolveFunctionHotPathStates() {
  struct ResolveBridgeState {
    uint64_t NextSlot = 100;
    static bool Commit(void *UserData, uint32_t, uint8_t const *, size_t,
                       uint64_t *TableSlots, size_t Count) {
      auto *State = static_cast<ResolveBridgeState *>(UserData);
      for (size_t I = 0; I < Count; ++I) {
        TableSlots[I] = State->NextSlot++;
      }
      return true;
    }
    static CodeReleaseResult Release(void *, uint32_t, uint64_t const *, size_t) {
      return CodeReleaseResult::Released;
    }
  } Bridge;

  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 2;
  Config.MaximumMemoryPages = 262144;
  Config.MaximumTableSlot = 1024;
  Config.UserData = &Bridge;
  Config.Commit = ResolveBridgeState::Commit;
  Config.Release = ResolveBridgeState::Release;

  BatchModuleCodeManager Manager{Config};
  const CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();

  // 1. Invalid handle.
  assert(!Manager.ResolveFunction(CodeHandle{}).has_value());
  assert(Manager.GetRetirementStatus(CodeHandle{}) == CodeRetirementStatus::Unknown);

  // 2. Pending handle (batch size 2, only 1 created so far).
  CodeHandle H1 = Manager.CreateFunction(Body(), BlockType, nullptr);
  assert(H1.Valid());
  assert(!Manager.ResolveFunction(H1).has_value());
  assert(Manager.GetRetirementStatus(H1) == CodeRetirementStatus::NotRetired);

  // 3. Ready handles after automatic flush on 2nd function; repeated ResolveFunction hits.
  CodeHandle H2 = Manager.CreateFunction(Body(), BlockType, nullptr);
  assert(H2.Valid());
  assert(Manager.ResolveFunction(H1) == std::optional<uint64_t>{100});
  assert(Manager.ResolveFunction(H1) == std::optional<uint64_t>{100});
  assert(Manager.ResolveFunction(H2) == std::optional<uint64_t>{101});
  assert(Manager.GetRetirementStatus(H1) == CodeRetirementStatus::NotRetired);

  // 4. Destroyed + released handles.
  Manager.DestroyFunction(H1);
  assert(!Manager.ResolveFunction(H1).has_value());
  assert(Manager.ResolveFunction(H2) == std::optional<uint64_t>{101});
  Manager.DestroyFunction(H2);
  assert(!Manager.ResolveFunction(H2).has_value());
  assert(Manager.GetRetirementStatus(H1) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(H2) == CodeRetirementStatus::Released);
}

void TestAbandonedFlushAndDeferredSlotReuseInvariants() {
  struct State {
    bool AllowCommit = false;
    bool AllowRelease = false;
    uint32_t Commits = 0;
    uint32_t Releases = 0;
    uint64_t NextSlot = 1;
    bool ReuseFreed = false;
    uint64_t FreedSlot = 0;
  } S;

  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 2;
  Config.MaximumMemoryPages = 262144;
  Config.MaximumTableSlot = 4;
  Config.UserData = &S;
  Config.Commit = [](void *Opaque, uint32_t, uint8_t const *, size_t,
                     uint64_t *OutSlots, size_t Count) -> bool {
    auto &St = *static_cast<State *>(Opaque);
    ++St.Commits;
    if (!St.AllowCommit) {
      return false;
    }
    for (size_t I = 0; I < Count; ++I) {
      if (St.ReuseFreed && St.FreedSlot != 0) {
        OutSlots[I] = St.FreedSlot;
        St.FreedSlot = 0;
      } else {
        OutSlots[I] = St.NextSlot++;
      }
    }
    return true;
  };
  Config.Release = [](void *Opaque, uint32_t, uint64_t const *Slots,
                      size_t Count) -> CodeReleaseResult {
    auto &St = *static_cast<State *>(Opaque);
    ++St.Releases;
    if (!St.AllowRelease) {
      return CodeReleaseResult::Deferred;
    }
    if (Count > 0) {
      St.FreedSlot = Slots[0];
    }
    return CodeReleaseResult::Released;
  };

  BatchModuleCodeManager Manager{Config};
  CodeEmitter::FunctionType Type{{CodeEmitter::ValType::I64},
                                 {CodeEmitter::ValType::I64}};

  // 1. Failed automatic flush leaves H1, H2 pending; destroying only H1 keeps generation alive.
  const CodeHandle H1 = Manager.CreateFunction(Body(), Type, nullptr);
  const CodeHandle H2 = Manager.CreateFunction(Body(), Type, nullptr);
  assert(H1.Valid() && H2.Valid());
  assert(S.Commits == 1);
  Manager.DestroyFunction(H1);
  assert(Manager.GetRetirementStatus(H1) == CodeRetirementStatus::NotRetired);
  assert(!Manager.Flush()); // H2 still alive, so Commit is retried and fails again.

  // 2. Destroying H2 allows Flush() to discard the abandoned generation without calling Commit.
  Manager.DestroyFunction(H2);
  const uint32_t CommitsBeforeDiscard = S.Commits;
  assert(Manager.Flush());
  assert(S.Commits == CommitsBeforeDiscard);
  assert(Manager.GetRetirementStatus(H1) == CodeRetirementStatus::Released);
  assert(Manager.GetRetirementStatus(H2) == CodeRetirementStatus::Released);

  // 3. Publish a generation, destroy both handles with Deferred release, then retry and reuse slot.
  S.AllowCommit = true;
  const CodeHandle H3 = Manager.CreateFunction(Body(), Type, nullptr);
  const CodeHandle H4 = Manager.CreateFunction(Body(), Type, nullptr);
  assert(Manager.ResolveFunction(H3) == 1ULL);
  assert(Manager.ResolveFunction(H4) == 2ULL);
  Manager.DestroyFunction(H3);
  Manager.DestroyFunction(H4);
  assert(Manager.GetRetirementStatus(H3) == CodeRetirementStatus::Deferred);

  // Retry via Flush() once AllowRelease=true -> releases slots 1, 2 for reuse.
  S.AllowRelease = true;
  S.ReuseFreed = true;
  assert(Manager.Flush());
  assert(Manager.GetRetirementStatus(H3) == CodeRetirementStatus::Released);
  const CodeHandle H5 = Manager.CreateFunction(Body(), Type, nullptr);
  const CodeHandle H6 = Manager.CreateFunction(Body(), Type, nullptr);
  assert(Manager.ResolveFunction(H5) == 1ULL);
  assert(Manager.ResolveFunction(H6) == 3ULL);
}

void TestInternalHelpersAndCallPatching() {
  struct State {
    std::vector<uint8_t> ModuleBytes;
    size_t FunctionCount = 0;
  } St;

  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 1;
  Config.MaximumMemoryPages = 65536;
  Config.UserData = &St;
  Config.Commit = [](void *UserData, uint32_t, uint8_t const *Bytes, size_t Size,
                     uint64_t *Slots, size_t Count) -> bool {
    auto &S = *static_cast<State *>(UserData);
    S.ModuleBytes.assign(Bytes, Bytes + Size);
    S.FunctionCount = Count;
    if (Count > 0) {
      Slots[0] = 42;
    }
    return true;
  };
  BatchModuleCodeManager Manager{Config};

  // Emit main block function calling internal helper index 1 (0 imports, 1 exported func, 1 helper).
  CodeEmitter::FunctionEmitter MainFn{{CodeEmitter::ValType::I64}, {}};
  MainFn.LocalGet(0);
  const size_t PatchOff = MainFn.CallPlaceholder1Byte();
  assert(MainFn.PatchCall1Byte(PatchOff, 1));
  MainFn.Return();
  const auto MainBody = MainFn.Finish();

  CodeEmitter::FunctionEmitter HelperFn{{CodeEmitter::ValType::I64}, {}};
  HelperFn.LocalGet(0);
  HelperFn.I64Const(1);
  HelperFn.I64Add();
  HelperFn.Return();
  const auto HelperBody = HelperFn.Finish();

  CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();
  WasmInternalHelper Helper{BlockType, HelperBody};
  const CodeHandle Handle = Manager.CreateFunction(MainBody, BlockType, nullptr, std::nullopt,
                                                   std::span<const WasmInternalHelper>{&Helper, 1});
  assert(Handle.Valid());
  assert(Manager.ResolveFunction(Handle) == 42ULL);
  assert(St.FunctionCount == 1);
  assert(St.ModuleBytes.size() > 8);
  assert(St.ModuleBytes[0] == 0x00 && St.ModuleBytes[1] == 0x61 &&
         St.ModuleBytes[2] == 0x73 && St.ModuleBytes[3] == 0x6D);
}

void TestBatchedMultiFunctionWithInternalHelpers() {
  ImportCommitState Callbacks;
  Callbacks.ExpectedFunctionCount = 2;
  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 2;
  Config.MaximumMemoryPages = 262144;
  Config.UserData = &Callbacks;
  Config.Commit = ImportCommitState::Commit;

  BatchModuleCodeManager::FunctionImport Import;
  Import.Module = CodeEmitter::WasmName{"env"};
  Import.Field = CodeEmitter::WasmName{"WafexThunk"};
  Import.Type = CodeEmitter::FunctionType{
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {}};
  Config.FunctionImports.push_back(Import);

  BatchModuleCodeManager Manager{Config};
  CodeEmitter::FunctionType BlockType = CodeEmitter::BlockABIType();

  CodeEmitter::FunctionEmitter HelperFn{{CodeEmitter::ValType::I64}, {}};
  HelperFn.LocalGet(0);
  HelperFn.I64Const(7);
  HelperFn.I64Add();
  HelperFn.Return();
  const auto HelperBody = HelperFn.Finish();

  // Block 0 (index 1 = 1 import) + 1 internal helper (index 2).
  assert(Manager.NextDefinedFunctionIndex() == std::optional<uint32_t>{1u});
  CodeEmitter::FunctionEmitter Fn0{{CodeEmitter::ValType::I64}, {}};
  Fn0.I64Const(10);
  Fn0.Call(*Manager.NextDefinedFunctionIndex() + 1u);
  Fn0.Return();
  const auto Body0 = Fn0.Finish();
  WasmInternalHelper Helper0{BlockType, HelperBody};
  const CodeHandle H0 = Manager.CreateFunction(Body0, BlockType, nullptr, std::nullopt,
                                               std::span<const WasmInternalHelper>{&Helper0, 1});
  assert(H0.Valid());

  // Block 1 (index 3 = 1 import + 1 block + 1 helper) + 2 internal helpers (indices 4, 5).
  assert(Manager.NextDefinedFunctionIndex() == std::optional<uint32_t>{3u});
  CodeEmitter::FunctionEmitter Fn1{{CodeEmitter::ValType::I64}, {}};
  Fn1.I64Const(20);
  Fn1.Call(*Manager.NextDefinedFunctionIndex() + 1u);
  Fn1.Call(*Manager.NextDefinedFunctionIndex() + 2u);
  Fn1.Return();
  const auto Body1 = Fn1.Finish();
  WasmInternalHelper Helpers1[2] = {
      {BlockType, HelperBody},
      {BlockType, HelperBody},
  };
  const CodeHandle H1 = Manager.CreateFunction(Body1, BlockType, nullptr, std::nullopt,
                                               std::span<const WasmInternalHelper>{Helpers1, 2});
  assert(H1.Valid());
  assert(Manager.ResolveFunction(H0) == std::optional<uint64_t>{701});
  assert(Manager.ResolveFunction(H1) == std::optional<uint64_t>{709});
  assert(FindFunctionExportIndex(Callbacks.ModuleBytes, "b0") == std::optional<uint32_t>{1});
  assert(FindFunctionExportIndex(Callbacks.ModuleBytes, "b1") == std::optional<uint32_t>{3});
  // Next generation resets back to index 1.
  assert(Manager.NextDefinedFunctionIndex() == std::optional<uint32_t>{1u});

  // Abandoned partial generation also resets NextDefinedFunctionIndex() back to import count.
  const CodeHandle H2 = Manager.CreateFunction(Body0, BlockType, nullptr, std::nullopt,
                                               std::span<const WasmInternalHelper>{&Helper0, 1});
  assert(H2.Valid());
  assert(Manager.NextDefinedFunctionIndex() == std::optional<uint32_t>{3u});
  Manager.DestroyFunction(H2);
  assert(Manager.NextDefinedFunctionIndex() == std::optional<uint32_t>{1u});

  // Zero-import batch mode returns index 0 (valid, distinct from single-block std::nullopt).
  BatchModuleCodeManager::Config ZeroImportCfg;
  ZeroImportCfg.BlocksPerGeneration = 2;
  ZeroImportCfg.MaximumMemoryPages = 4;
  ZeroImportCfg.UserData = &Callbacks;
  ZeroImportCfg.Commit = ImportCommitState::Commit;
  BatchModuleCodeManager ZeroImportManager{ZeroImportCfg};
  assert(ZeroImportManager.NextDefinedFunctionIndex() == std::optional<uint32_t>{0u});

  // Single-block mode returns std::nullopt (compact UsedImports indexing).
  BatchModuleCodeManager::Config SingleCfg;
  SingleCfg.BlocksPerGeneration = 1;
  SingleCfg.MaximumMemoryPages = 4;
  SingleCfg.UserData = &Callbacks;
  SingleCfg.Commit = ImportCommitState::Commit;
  BatchModuleCodeManager SingleManager{SingleCfg};
  assert(!SingleManager.NextDefinedFunctionIndex().has_value());
}

void TestAdoptExternalSlotLifecycle() {
  struct State {
    uint32_t Releases = 0;
    uint32_t LastReleasedGen = 0;
    uint64_t LastReleasedSlot = 0;
    CodeReleaseResult NextResult = CodeReleaseResult::Released;
  } S;

  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 1;
  Config.MaximumMemoryPages = 262144;
  Config.MaximumTableSlot = 8;
  Config.UserData = &S;
  Config.Commit = [](void *, uint32_t, uint8_t const *, size_t, uint64_t *, size_t) -> bool {
    return false;
  };
  Config.Release = [](void *Opaque, uint32_t Gen, uint64_t const *Slots, size_t Count) -> CodeReleaseResult {
    auto &St = *static_cast<State *>(Opaque);
    ++St.Releases;
    St.LastReleasedGen = Gen;
    St.LastReleasedSlot = Count > 0 ? Slots[0] : 0;
    return St.NextResult;
  };

  BatchModuleCodeManager Manager{Config};
  const auto Gen0 = Manager.NextGenerationNumber();
  assert(Gen0.has_value());
  assert(!Manager.AdoptExternalSlot(*Gen0 + 1, 3).Valid());
  assert(!Manager.AdoptExternalSlot(*Gen0, 99).Valid());

  const CodeHandle H0 = Manager.AdoptExternalSlot(*Gen0, 3);
  assert(H0.Valid());
  assert(Manager.ResolveFunction(H0) == std::optional<uint64_t>{3});
  assert(Manager.GetRetirementStatus(H0) == CodeRetirementStatus::NotRetired);

  // Duplicate occupied slot must be rejected.
  const auto Gen1 = Manager.NextGenerationNumber();
  assert(Gen1.has_value() && *Gen1 == *Gen0 + 1);
  assert(!Manager.AdoptExternalSlot(*Gen1, 3).Valid());

  // Deferred release retains slot until Flush() retries.
  S.NextResult = CodeReleaseResult::Deferred;
  Manager.DestroyFunction(H0);
  assert(!Manager.ResolveFunction(H0).has_value());
  assert(Manager.GetRetirementStatus(H0) == CodeRetirementStatus::Deferred);
  assert(S.Releases == 1 && S.LastReleasedGen == *Gen0 && S.LastReleasedSlot == 3);
  assert(!Manager.AdoptExternalSlot(*Gen1, 3).Valid());

  // Once release succeeds, slot 3 becomes reusable.
  S.NextResult = CodeReleaseResult::Released;
  assert(Manager.Flush());
  assert(Manager.GetRetirementStatus(H0) == CodeRetirementStatus::Released);
  const CodeHandle H1 = Manager.AdoptExternalSlot(*Gen1, 3);
  assert(H1.Valid());
  assert(Manager.ResolveFunction(H1) == std::optional<uint64_t>{3});
  Manager.DestroyFunction(H1);
  assert(Manager.GetRetirementStatus(H1) == CodeRetirementStatus::Released);
}

} // namespace

int main(int Argc, char **Argv) {
  assert(Argc <= 2);
  TestPendingFailureRetryAndRetirement();
  TestReentrantDestroySchedulesAnEarlierGeneration();
  TestReentrantDestroySchedulesAnEarlierGeneration(64);
  TestBoundedSlotRetryAndReuse();
  TestBoundedSlotsRejectBrokenBridge();
  TestBatchedRetirementNestingAndException();
  TestAbandonedPublicationDoesNotPoisonNextCompilation();
  TestUnsupportedEnvironmentIsRejected();
  std::vector<uint8_t> ImportedModule;
  TestFunctionImportsUseAbsoluteIndicesAndDefinedExportNames(&ImportedModule);
  TestPerModuleUsedImportsSubsetAndEmpty();
  TestResolveFunctionHotPathStates();
  TestAbandonedFlushAndDeferredSlotReuseInvariants();
  TestInternalHelpersAndCallPatching();
  TestBatchedMultiFunctionWithInternalHelpers();
  TestAdoptExternalSlotLifecycle();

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
