// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: LinuxModuleTransport commit rollback and retry tests.
$end_info$
*/

#include "Interface/Utils/LinuxModuleTransport.h"

#include <FEXCore/Utils/LogManager.h>

#include <dirent.h>
#include <dlfcn.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

namespace FEXCore::Utils {
char const *FormatInto(char const *Format, ...) {
  return Format;
}

void LogMessage(char const *, char const *) {}

[[noreturn]] void LogFatal(char const *) { std::abort(); }
} // namespace FEXCore::Utils

namespace {
struct LoaderState {
  uint32_t DlopenCalls = 0;
  uint32_t DlsymCalls = 0;
  uint32_t DlcloseCalls = 0;
  uint32_t FailB1Lookups = 1;
  bool ErrorPending = false;
  char Error[64]{};
  int ModuleToken = 0;
  int B0Token = 0;
  int B1Token = 0;
};

LoaderState Loader;

void SetLoaderError(char const *Message) {
  std::snprintf(Loader.Error, sizeof(Loader.Error), "%s", Message);
  Loader.ErrorPending = true;
}

struct CommitObserver {
  FEXCore::CPU::BatchModuleCodeManager::CommitFn Commit = nullptr;
  void *TransportUserData = nullptr;
  std::vector<uint8_t> ModuleBytes;
  uint32_t Calls = 0;
  bool FailedWithoutPublishingSlots = false;
};

bool ObserveCommit(void *Opaque, uint32_t Generation, uint8_t const *Bytes,
                   size_t Size, uint64_t *Slots, size_t FunctionCount) {
  auto &Observer = *static_cast<CommitObserver *>(Opaque);
  ++Observer.Calls;
  Observer.ModuleBytes.assign(Bytes, Bytes + Size);

  std::vector<uint64_t> Before(Slots, Slots + FunctionCount);
  const bool Succeeded = Observer.Commit(
      Observer.TransportUserData, Generation, Bytes, Size, Slots,
      FunctionCount);
  if (!Succeeded) {
    Observer.FailedWithoutPublishingSlots =
        std::equal(Before.begin(), Before.end(), Slots);
  }
  return Succeeded;
}

size_t CountOpenFileDescriptors() {
  DIR *Directory = opendir("/proc/self/fd");
  assert(Directory != nullptr);
  size_t Count = 0;
  while (dirent *Entry = readdir(Directory)) {
    if (Entry->d_name[0] == '.') {
      continue;
    }
    ++Count;
  }
  assert(closedir(Directory) == 0);
  return Count;
}

void TestDlsymFailureRollsBackAndCanRetry() {
  using namespace FEXCore::CPU;

  LinuxModuleTransport Transport{{262144}};
  BatchModuleCodeManager::Config Config =
      Transport.MakeCodeManagerConfig(/*BlocksPerGeneration=*/2);

  // Exercise a real function-import section alongside the two generated
  // exports. The transport must count the import when validating bN indices.
  Config.FunctionImports.push_back({
      CodeEmitter::WasmName{"env"},
      CodeEmitter::WasmName{"FEXWasmThunk"},
      CodeEmitter::FunctionType{{CodeEmitter::ValType::I64,
                                 CodeEmitter::ValType::I64,
                                 CodeEmitter::ValType::I64,
                                 CodeEmitter::ValType::I64,
                                 CodeEmitter::ValType::I64,
                                 CodeEmitter::ValType::I64},
                                {}},
  });

  CommitObserver Observer{};
  Observer.Commit = Config.Commit;
  Observer.TransportUserData = Config.UserData;
  Config.Commit = ObserveCommit;
  Config.UserData = &Observer;
  BatchModuleCodeManager Manager{Config};
  const auto Type = CodeEmitter::BlockABIType();

  CodeEmitter::FunctionEmitter FirstBody{{CodeEmitter::ValType::I64}};
  FirstBody.LocalGet(0);
  FirstBody.Return();
  CodeEmitter::FunctionEmitter SecondBody{{CodeEmitter::ValType::I64}};
  SecondBody.I64Const(42);
  SecondBody.Return();

  const size_t FDsBefore = CountOpenFileDescriptors();
  CodeHandle First = Manager.CreateFunction(FirstBody.Finish(), Type, nullptr);
  assert(First.Valid());
  CodeHandle Second = Manager.CreateFunction(SecondBody.Finish(), Type, nullptr);
  assert(Second.Valid());

  // The second dlsym fails after b0 resolved. Neither handle is made callable,
  // the output slots stay untouched, the loader ref is rolled back, and the
  // memfd is closed.
  assert(Observer.Calls == 1);
  assert(Observer.ModuleBytes.size() > 8);
  static constexpr char ImportedThunk[] = "FEXWasmThunk";
  assert(std::search(Observer.ModuleBytes.begin(), Observer.ModuleBytes.end(),
                     ImportedThunk, ImportedThunk + sizeof(ImportedThunk) - 1) !=
         Observer.ModuleBytes.end());
  assert(Observer.FailedWithoutPublishingSlots);
  assert(!Manager.ResolveFunction(First).has_value());
  assert(!Manager.ResolveFunction(Second).has_value());
  assert(Loader.DlopenCalls == 1);
  assert(Loader.DlsymCalls == 2);
  assert(Loader.DlcloseCalls == 1);
  assert(CountOpenFileDescriptors() == FDsBefore);

  // The same generation can be committed again after its partial admission
  // was erased. Both exports publish only after both dlsym calls succeed.
  assert(Manager.Flush());
  assert(Observer.Calls == 2);
  assert(Observer.ModuleBytes.size() > 8);
  assert(Loader.DlopenCalls == 2);
  assert(Loader.DlsymCalls == 4);
  assert(Loader.DlcloseCalls == 1);
  assert(Manager.ResolveFunction(First) ==
         std::optional<uint64_t>{reinterpret_cast<uintptr_t>(&Loader.B0Token)});
  assert(Manager.ResolveFunction(Second) ==
         std::optional<uint64_t>{reinterpret_cast<uintptr_t>(&Loader.B1Token)});
  assert(CountOpenFileDescriptors() == FDsBefore);

  // The successful generation remains owned by Transport until teardown.
}

void TestReleaseAndCommitGuardPaths() {
  const size_t FDsBefore = CountOpenFileDescriptors();
  FEXCore::CPU::LinuxModuleTransport Transport{{262144}};
  const auto Config = Transport.MakeCodeManagerConfig(1);
  CodeEmitter::ModuleBuilder Builder{
      CodeEmitter::ModuleConfig{CodeEmitter::TableIndexWidth::I64}};
  assert(Builder.ImportSharedMemory64("env", "memory", 0, 262144));
  assert(Builder.TryImportTable("env", "__indirect_function_table", 0));
  const uint32_t TypeIndex = Builder.GetOrAddType(
      CodeEmitter::FunctionType{{CodeEmitter::ValType::I64},
                                {CodeEmitter::ValType::I64}});
  const uint32_t FuncIndex = Builder.AddFunction(TypeIndex);
  const auto Body = [] {
    static constexpr uint8_t Code[] = {0x20, 0x00};
    return FEXCore::CPU::WasmFunctionBody{Code, sizeof(Code)};
  }();
  assert(Builder.SetCodeBody(FuncIndex, Body));
  assert(Builder.ExportFunction(FuncIndex, "b0"));
  const auto ModuleBytes = Builder.Finalize();

  uint64_t Slot = 0;
  // 1. Guard invalid Commit arguments without leaking FDs or Modules entries
  assert(!Config.Commit(Config.UserData, 10, ModuleBytes.data(), ModuleBytes.size(), nullptr, 1));
  assert(!Config.Commit(Config.UserData, 10, ModuleBytes.data(), ModuleBytes.size(), &Slot, 0));
  assert(CountOpenFileDescriptors() == FDsBefore);

  // 2. Valid Commit, then reject duplicate generation 10
  assert(Config.Commit(Config.UserData, 10, ModuleBytes.data(), ModuleBytes.size(), &Slot, 1));
  assert(Slot == static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&Loader.B0Token)));
  uint64_t DupSlot = 0;
  assert(!Config.Commit(Config.UserData, 10, ModuleBytes.data(), ModuleBytes.size(), &DupSlot, 1));
  assert(DupSlot == 0);
  assert(CountOpenFileDescriptors() == FDsBefore);

  // 3. Release guards: unknown generation, null slots, wrong count, wrong slot value
  assert(Config.Release(Config.UserData, 999, &Slot, 1) == FEXCore::CPU::CodeReleaseResult::Unsupported);
  assert(Config.Release(Config.UserData, 10, nullptr, 1) == FEXCore::CPU::CodeReleaseResult::Unsupported);
  assert(Config.Release(Config.UserData, 10, &Slot, 2) == FEXCore::CPU::CodeReleaseResult::Unsupported);
  const uint64_t WrongSlot = Slot + 1;
  assert(Config.Release(Config.UserData, 10, &WrongSlot, 1) == FEXCore::CPU::CodeReleaseResult::Unsupported);

  // 4. First valid Release closes handle once and returns Deferred; second Release is idempotent
  const size_t DlcloseBefore = Loader.DlcloseCalls;
  assert(Config.Release(Config.UserData, 10, &Slot, 1) == FEXCore::CPU::CodeReleaseResult::Deferred);
  assert(Loader.DlcloseCalls == DlcloseBefore + 1);
  assert(Config.Release(Config.UserData, 10, &Slot, 1) == FEXCore::CPU::CodeReleaseResult::Deferred);
  assert(Loader.DlcloseCalls == DlcloseBefore + 1);
}
} // namespace

extern "C" void *__wrap_dlopen(char const *Filename, int Flags) noexcept {
  assert(Filename != nullptr);
  assert(std::string_view{Filename}.starts_with("/proc/self/fd/"));
  assert(Flags == (RTLD_NOW | RTLD_LOCAL));
  ++Loader.DlopenCalls;
  return &Loader.ModuleToken;
}

extern "C" void *__wrap_dlsym(void *Handle, char const *Symbol) noexcept {
  assert(Handle == &Loader.ModuleToken);
  ++Loader.DlsymCalls;
  if (std::strcmp(Symbol, "b0") == 0) {
    return &Loader.B0Token;
  }
  if (std::strcmp(Symbol, "b1") == 0) {
    if (Loader.FailB1Lookups != 0) {
      --Loader.FailB1Lookups;
      SetLoaderError("injected b1 lookup failure");
      return nullptr;
    }
    return &Loader.B1Token;
  }
  SetLoaderError("unexpected symbol");
  return nullptr;
}

extern "C" char *__wrap_dlerror() noexcept {
  if (!Loader.ErrorPending) {
    return nullptr;
  }
  Loader.ErrorPending = false;
  return Loader.Error;
}

extern "C" int __wrap_dlclose(void *Handle) noexcept {
  assert(Handle == &Loader.ModuleToken);
  ++Loader.DlcloseCalls;
  return 0;
}

int main() {
  TestDlsymFailureRollsBackAndCanRetry();
  // Successful admission is closed when the transport leaves scope.
  assert(Loader.DlcloseCalls == 2);
  TestReleaseAndCommitGuardPaths();
  std::puts("TestLinuxModuleTransport: all pass");
  return 0;
}
