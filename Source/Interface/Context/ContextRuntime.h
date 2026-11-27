// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Context/Context.h"

#if defined(ARCHITECTURE_wasm64)
#include "Interface/Core/CodeManager.h"
#if defined(FEX_WASM_PRIVATE_CODE_ARENA) && FEX_WASM_PRIVATE_CODE_ARENA
#include "Interface/Utils/GeneratedCodeTransport.h"

#include <memory>
#include <mutex>
#else
#include "Interface/Utils/LinuxModuleTransport.h"
#endif
#include "FEXWasm/RuntimeImports.h"

namespace FEXCore::Context {
#if defined(FEX_WASM_PRIVATE_CODE_ARENA) && FEX_WASM_PRIVATE_CODE_ARENA
inline std::shared_ptr<CPU::GeneratedCodeTransport> RetainWasmCodeTransport(ContextImpl& Context, Core::InternalThreadState* Thread);
inline bool ResetWasmGeneratedCodeAfterFork(ContextImpl& Context, Core::InternalThreadState* Thread);
#endif

struct ContextImpl::WasmThreadRuntime {
#if defined(FEX_WASM_PRIVATE_CODE_ARENA) && FEX_WASM_PRIVATE_CODE_ARENA
  using TransportType = CPU::GeneratedCodeTransport;
  TransportType Transport {{FEX_WASM_MAX_MEMORY_PAGES, FEX_WASM_PRIVATE_CODE_ARENA_SLOTS}};
#else
  using TransportType = CPU::LinuxModuleTransport;
  TransportType Transport {{FEX_WASM_MAX_MEMORY_PAGES}};
#endif

  static CPU::BatchModuleCodeManager::Config MakeConfig(TransportType& Transport) {
    auto Config = Transport.MakeCodeManagerConfig(1);
    CPU::AddWasmRuntimeImports(Config);
    return Config;
  }

  CPU::BatchModuleCodeManager Manager {MakeConfig(Transport)};
  // Match both address and handle so invalidation/recompilation cannot make a
  // normal multi-instruction block eligible for a later single-step request.
  fextl::unordered_map<uint64_t, uint64_t> SingleStepBlocks;
#if defined(FEX_WASM_PRIVATE_CODE_ARENA) && FEX_WASM_PRIVATE_CODE_ARENA
  struct SlotReverseEntry {
    fextl::vector<uint64_t> Addresses;
    fextl::vector<uint64_t> CodePages;
  };
  fextl::unordered_map<uint64_t, SlotReverseEntry> SlotReverseIndex;
#endif

#if defined(FEX_WASM_PRIVATE_CODE_ARENA) && FEX_WASM_PRIVATE_CODE_ARENA
private:
  static bool ResetAfterFork(ContextImpl& Context, Core::InternalThreadState* Thread);

  static std::shared_ptr<TransportType> RetainTransport(ContextImpl& Context, Core::InternalThreadState* Thread) {
    std::scoped_lock Lock {Context.CodeBufferListLock};
    const auto& Runtime = Context.WasmRuntimes.at(Thread);
    return {Runtime, &Runtime->Transport};
  }

  friend std::shared_ptr<TransportType> RetainWasmCodeTransport(ContextImpl& Context, Core::InternalThreadState* Thread) {
    return RetainTransport(Context, Thread);
  }

  friend bool ResetWasmGeneratedCodeAfterFork(ContextImpl& Context, Core::InternalThreadState* Thread) {
    return ResetAfterFork(Context, Thread);
  }
#endif
};
} // namespace FEXCore::Context
#endif
