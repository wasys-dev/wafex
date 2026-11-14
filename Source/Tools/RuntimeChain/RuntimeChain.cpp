// SPDX-License-Identifier: MIT
/*
$info$
tags: tool|wasm64
desc: Two-generation runtime-chain acceptance. Generated block functions use
the real one-argument frame ABI, read/write their state in shared memory64,
and alternate through dynamically published table64 slots.
$end_info$
*/

#if defined(FEX_WASM_LINUX_RUNTIME_MAIN)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include "Interface/Core/CodeManager.h"

#include <CodeEmitter/Wasm/Emitter.h>

#if !defined(FEX_WASM_NODE_MODULE_DUMP)
#include "Interface/Utils/LinuxModuleTransport.h"
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <new>
#include <optional>

#if defined(FEX_WASM_LINUX_RUNTIME_MAIN)
#include <cerrno>
#include <cstring>
#include <sys/mount.h>
#include <unistd.h>
#endif

#if defined(FEX_WASM_NODE_MODULE_DUMP)
#include <filesystem>
#include <fstream>
#include <string>
#else
#include <memory>
extern "C" uint64_t Wasm64Dispatch(uint64_t Frame, uint64_t Slot);
#endif

namespace {

using namespace CodeEmitter;
using FEXCore::CPU::BatchModuleCodeManager;
using FEXCore::CPU::CodeHandle;

struct RuntimeChainState {
  uint64_t Remaining;
  uint64_t NextSlot;
  uint64_t Value;
  uint64_t Slot0;
  uint64_t Slot1;
};

static_assert(offsetof(RuntimeChainState, Remaining) == 0);
static_assert(offsetof(RuntimeChainState, NextSlot) == 8);
static_assert(offsetof(RuntimeChainState, Value) == 16);
static_assert(offsetof(RuntimeChainState, Slot0) == 24);
static_assert(offsetof(RuntimeChainState, Slot1) == 32);
static_assert(sizeof(RuntimeChainState) == 40);

WasmFunctionBody EmitStep(FunctionEmitter& FE, uint32_t TypeIndex, uint64_t ValueIncrement,
                          uint64_t TargetSlotOffset) {
  // if (state.Remaining == 0) return state.Value;
  FE.LocalGet(0);
  if (!FE.I64Load(offsetof(RuntimeChainState, Remaining))) {
    return {};
  }
  FE.I64Eqz();
  FE.If();
  FE.LocalGet(0);
  if (!FE.I64Load(offsetof(RuntimeChainState, Value))) {
    return {};
  }
  FE.Return();
  FE.End();

  // --state.Remaining;
  FE.LocalGet(0);
  FE.LocalGet(0);
  if (!FE.I64Load(offsetof(RuntimeChainState, Remaining))) {
    return {};
  }
  FE.I64Const(1);
  FE.I64Sub();
  if (!FE.I64Store(offsetof(RuntimeChainState, Remaining))) {
    return {};
  }

  // state.Value += ValueIncrement;
  FE.LocalGet(0);
  FE.LocalGet(0);
  if (!FE.I64Load(offsetof(RuntimeChainState, Value))) {
    return {};
  }
  FE.I64Const(static_cast<int64_t>(ValueIncrement));
  FE.I64Add();
  if (!FE.I64Store(offsetof(RuntimeChainState, Value))) {
    return {};
  }

  // Store the next generation's real loader-published slot, then tail-call
  // through it. The slot is data in shared memory, never inferred from a
  // generation number or function index.
  FE.LocalGet(0);
  FE.LocalGet(0);
  if (!FE.I64Load(TargetSlotOffset)) {
    return {};
  }
  if (!FE.I64Store(offsetof(RuntimeChainState, NextSlot))) {
    return {};
  }

  // Block ABI: (i64 frame) -> i64. The table64 index is the final operand of
  // return_call_indirect, not an extra block parameter.
  FE.LocalGet(0);
  FE.LocalGet(0);
  if (!FE.I64Load(offsetof(RuntimeChainState, NextSlot))) {
    return {};
  }
  FE.ReturnCallIndirect(TypeIndex, 0);
  return FE.Finish();
}

WasmFunctionBody EmitBlock0(FunctionEmitter& FE, uint32_t TypeIndex) {
  return EmitStep(FE, TypeIndex, 1, offsetof(RuntimeChainState, Slot1));
}

WasmFunctionBody EmitBlock1(FunctionEmitter& FE, uint32_t TypeIndex) {
  return EmitStep(FE, TypeIndex, 10, offsetof(RuntimeChainState, Slot0));
}

#if defined(FEX_WASM_NODE_MODULE_DUMP)

struct DumpContext {
  std::filesystem::path Directory;
};

bool DumpGeneration(void* UserData, uint32_t Generation, uint8_t const* Bytes, size_t Size, uint64_t* Slots,
                    size_t FunctionCount) {
  auto* Context = static_cast<DumpContext*>(UserData);
  if (Context == nullptr || Bytes == nullptr || Size == 0 || Slots == nullptr || FunctionCount != 1) {
    return false;
  }

  std::filesystem::path Output = Context->Directory / ("generation-" + std::to_string(Generation) + ".wasm");
  std::ofstream File(Output, std::ios::binary | std::ios::trunc);
  if (!File) {
    return false;
  }
  File.write(reinterpret_cast<char const*>(Bytes), static_cast<std::streamsize>(Size));
  if (!File) {
    return false;
  }

  // This host-only dumper reserves consecutive table64 indices for the Node
  // harness, which installs the corresponding exported functions at exactly
  // these indices. Production Linux publication obtains them from dlsym.
  Slots[0] = Generation;
  return true;
}

FEXCore::CPU::CodeReleaseResult DumpRelease(void*, uint32_t, uint64_t const*, size_t) {
  return FEXCore::CPU::CodeReleaseResult::Released;
}

bool ParseUnsigned(char const* Text, uint64_t& Value) {
  if (Text == nullptr || *Text == '\0') {
    return false;
  }
  Value = 0;
  for (char const* Cursor = Text; *Cursor != '\0'; ++Cursor) {
    if (*Cursor < '0' || *Cursor > '9') {
      return false;
    }
    uint64_t Digit = static_cast<uint64_t>(*Cursor - '0');
    if (Value > (std::numeric_limits<uint64_t>::max() - Digit) / 10) {
      return false;
    }
    Value = Value * 10 + Digit;
  }
  return Value != 0;
}

int DumpNodeModules(int Argc, char** Argv) {
  if (Argc != 3) {
    std::fprintf(stderr, "usage: RuntimeChainModuleDump OUTPUT_DIRECTORY MAX_MEMORY_PAGES\n");
    return 2;
  }
  uint64_t MaximumMemoryPages = 0;
  if (!ParseUnsigned(Argv[2], MaximumMemoryPages)) {
    std::fprintf(stderr, "invalid maximum shared-memory page count\n");
    return 2;
  }

  DumpContext Context{Argv[1]};
  std::error_code Error;
  std::filesystem::create_directories(Context.Directory, Error);
  if (Error) {
    std::fprintf(stderr, "create output directory failed: %s\n", Error.message().c_str());
    return 1;
  }

  BatchModuleCodeManager::Config Config;
  Config.BlocksPerGeneration = 1;
  Config.Commit = DumpGeneration;
  Config.Release = DumpRelease;
  Config.UserData = &Context;
  Config.MaximumMemoryPages = MaximumMemoryPages;
  BatchModuleCodeManager Manager{Config};

  FunctionEmitter Block0{{ValType::I64}};
  CodeHandle Handle0 = Manager.CreateFunction(
    EmitBlock0(Block0, Manager.CurrentGenerationBlockTypeIndex()), BlockABIType(), nullptr);
  FunctionEmitter Block1{{ValType::I64}};
  CodeHandle Handle1 = Manager.CreateFunction(
    EmitBlock1(Block1, Manager.CurrentGenerationBlockTypeIndex()), BlockABIType(), nullptr);
  if (!Handle0.Valid() || !Handle1.Valid() || !Manager.ResolveFunction(Handle0) ||
      !Manager.ResolveFunction(Handle1) || !Manager.Flush()) {
    std::fprintf(stderr, "emitting or dumping a generation failed\n");
    return 1;
  }
  return 0;
}

#else

class RuntimeChainContext final {
public:
  explicit RuntimeChainContext(uint64_t MaximumMemoryPages)
    : Transport{FEXCore::CPU::LinuxModuleTransport::Config{MaximumMemoryPages}}
    , Manager{Transport.MakeCodeManagerConfig(1)} {}

  bool Initialize() {
    FunctionEmitter Block0{{ValType::I64}};
    Handles[0] = Manager.CreateFunction(
      EmitBlock0(Block0, Manager.CurrentGenerationBlockTypeIndex()), BlockABIType(), nullptr);
    if (!Handles[0].Valid()) {
      std::fprintf(stderr, "runtime chain: block 0 function creation failed\n");
      return false;
    }

    FunctionEmitter Block1{{ValType::I64}};
    Handles[1] = Manager.CreateFunction(
      EmitBlock1(Block1, Manager.CurrentGenerationBlockTypeIndex()), BlockABIType(), nullptr);
    if (!Handles[1].Valid()) {
      std::fprintf(stderr, "runtime chain: block 1 function creation failed\n");
      return false;
    }
    if (!Manager.Flush()) {
      std::fprintf(stderr, "runtime chain: module generation flush/publication failed\n");
      return false;
    }
    std::optional<uint64_t> Block0Slot = Manager.ResolveFunction(Handles[0]);
    std::optional<uint64_t> Block1Slot = Manager.ResolveFunction(Handles[1]);
    if (!Block0Slot || !Block1Slot) {
      std::fprintf(stderr, "runtime chain: published block table slot lookup failed\n");
      return false;
    }
    if (*Block0Slot == *Block1Slot) {
      std::fprintf(stderr, "runtime chain: published blocks alias one table slot\n");
      return false;
    }
    Slots[0] = *Block0Slot;
    Slots[1] = *Block1Slot;
    return true;
  }

  uint64_t Run(uint64_t Remaining, uint32_t StartBlock) {
    if (StartBlock >= 2) {
      return std::numeric_limits<uint64_t>::max();
    }
    State = RuntimeChainState{Remaining, Slots[StartBlock], 0, Slots[0], Slots[1]};
    return Wasm64Dispatch(reinterpret_cast<uint64_t>(&State), Slots[StartBlock]);
  }

  bool Destroy() {
    Manager.DestroyFunction(Handles[0]);
    Manager.DestroyFunction(Handles[1]);
    if (!Manager.Flush()) {
      return false;
    }
    // Linux's dynamic loader uses resident-close semantics. Confirm the
    // manager records Deferred retirement instead of claiming reclamation.
    auto Status0 = Manager.GetRetirementStatus(Handles[0]);
    auto Status1 = Manager.GetRetirementStatus(Handles[1]);
    return Status0 == FEXCore::CPU::CodeRetirementStatus::Deferred &&
           Status1 == FEXCore::CPU::CodeRetirementStatus::Deferred;
  }

private:
  FEXCore::CPU::LinuxModuleTransport Transport;
  BatchModuleCodeManager Manager;
  CodeHandle Handles[2]{};
  uint64_t Slots[2]{};
  RuntimeChainState State{};
};

#endif

} // namespace

#if !defined(FEX_WASM_NODE_MODULE_DUMP)

extern "C" uint64_t RuntimeChainCreate(uint64_t MaximumMemoryPages) {
  if (MaximumMemoryPages == 0) {
    return 0;
  }
  RuntimeChainContext* Context = new (std::nothrow) RuntimeChainContext{MaximumMemoryPages};
  if (Context == nullptr) {
    return 0;
  }
  if (!Context->Initialize()) {
    delete Context;
    return 0;
  }
  return reinterpret_cast<uint64_t>(Context);
}

extern "C" uint64_t RuntimeChainRun(uint64_t ContextAddress, uint64_t Remaining, uint32_t StartBlock) {
  auto* Context = reinterpret_cast<RuntimeChainContext*>(ContextAddress);
  if (Context == nullptr) {
    return std::numeric_limits<uint64_t>::max();
  }
  return Context->Run(Remaining, StartBlock);
}

extern "C" uint32_t RuntimeChainDestroy(uint64_t ContextAddress) {
  auto* Context = reinterpret_cast<RuntimeChainContext*>(ContextAddress);
  if (Context == nullptr) {
    return 1;
  }
  bool Deferred = Context->Destroy();
  delete Context;
  return Deferred ? 0 : 1;
}

#if defined(FEX_WASM_LINUX_RUNTIME_MAIN)
#ifndef FEX_WASM64_MAX_MEMORY_PAGES
#error "FEX_WASM64_MAX_MEMORY_PAGES must come from the selected SDK profile"
#endif

int main() {
  if (mount("proc", "/proc", "proc", 0, nullptr) != 0) {
    const int Error = errno;
    std::fprintf(stderr, "mount /proc failed: %s (errno=%d)\n", std::strerror(Error), Error);
    return 1;
  }

  constexpr uint64_t MaximumMemoryPages = FEX_WASM64_MAX_MEMORY_PAGES;
  uint64_t Context = RuntimeChainCreate(MaximumMemoryPages);
  if (Context == 0) {
    std::fprintf(stderr, "runtime chain initialization failed\n");
    return 1;
  }

  uint64_t Odd = RuntimeChainRun(Context, 5, 0);
  uint64_t Even = RuntimeChainRun(Context, 5, 1);
  uint64_t Deep = RuntimeChainRun(Context, 5'000'000, 0);
  if (Odd != 23 || Even != 32 || Deep != 27'500'000) {
    std::fprintf(stderr, "runtime chain results mismatch: odd=%llu even=%llu deep=%llu\n",
                 static_cast<unsigned long long>(Odd), static_cast<unsigned long long>(Even),
                 static_cast<unsigned long long>(Deep));
    RuntimeChainDestroy(Context);
    return 1;
  }
  if (RuntimeChainDestroy(Context) != 0) {
    std::fprintf(stderr, "runtime chain retirement state was unexpected\n");
    return 1;
  }

  std::puts("runtime chain: two-generation mutual tail calls and state memory access passed");
  std::puts("runtime chain: Linux dlclose retirement correctly reported Deferred");
  std::puts("::vm-test::pass");
  std::fflush(stdout);
  // This executable runs as init in the acceptance image. Keep it alive until
  // the runner has checked the result and closed the machine.
  for (;;) {
    pause();
  }
}
#endif

#endif

#if defined(FEX_WASM_NODE_MODULE_DUMP)
int main(int Argc, char** Argv) {
  return DumpNodeModules(Argc, Argv);
}
#endif
