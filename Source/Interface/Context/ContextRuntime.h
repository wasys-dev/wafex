// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Context/Context.h"

#if defined(ARCHITECTURE_wasm64)
#include "Interface/Core/CodeManager.h"
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
#include "Interface/Utils/GeneratedCodeTransport.h"

#include <memory>
#include <mutex>
#else
#include "Interface/Utils/LinuxModuleTransport.h"
#endif
#include "Interface/Core/Runtime/RuntimeImports.h"

namespace FEXCore::Context {
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
inline std::shared_ptr<CPU::GeneratedCodeTransport> RetainWasmCodeTransport(ContextImpl& Context, Core::InternalThreadState* Thread);
inline bool ResetWasmGeneratedCodeAfterFork(ContextImpl& Context, Core::InternalThreadState* Thread);
inline bool ResetWasmGeneratedCodeForExec(ContextImpl& Context, Core::InternalThreadState* Thread,
                                          bool PreserveCodeCache = false);
#endif

class ScopedWasmWorkerCodeCache final {
public:
  ScopedWasmWorkerCodeCache(ContextImpl* Context, Core::InternalThreadState* Thread, bool Enable);
  ~ScopedWasmWorkerCodeCache();

  ScopedWasmWorkerCodeCache(const ScopedWasmWorkerCodeCache&) = delete;
  ScopedWasmWorkerCodeCache& operator=(const ScopedWasmWorkerCodeCache&) = delete;
  ScopedWasmWorkerCodeCache(ScopedWasmWorkerCodeCache&&) = delete;
  ScopedWasmWorkerCodeCache& operator=(ScopedWasmWorkerCodeCache&&) = delete;

private:
  ContextImpl* Context {nullptr};
  Core::InternalThreadState* Thread {nullptr};
  std::shared_ptr<void> SavedTempRuntime;
  bool Active {false};
};

bool AttachWasmWorkerCodeCache(ContextImpl& Context, Core::InternalThreadState* Thread,
                               std::shared_ptr<void>& SavedTempRuntime);
void DetachWasmWorkerCodeCache(ContextImpl& Context, Core::InternalThreadState* Thread,
                               std::shared_ptr<void>& SavedTempRuntime);
void DestroyCurrentWasmWorkerCodeCache() noexcept;
void ClearWasmWorkerRuntimeHandles(void* Runtime,
                                   fextl::unordered_map<uint64_t, CPU::CodeHandle>& SlotToHandle);

struct ContextImpl::WasmThreadRuntime {
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
  using TransportType = CPU::GeneratedCodeTransport;
  TransportType Transport {{WAFEX_MAX_MEMORY_PAGES, WAFEX_CODE_ARENA_SLOTS}};
#else
  using TransportType = CPU::LinuxModuleTransport;
  TransportType Transport {{WAFEX_MAX_MEMORY_PAGES}};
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
#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
  struct SlotReverseEntry {
    fextl::vector<uint64_t> Addresses;
    fextl::vector<uint64_t> CodePages;
  };
  fextl::unordered_map<uint64_t, SlotReverseEntry> SlotReverseIndex;
#endif

#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
private:
  static bool ResetAfterFork(ContextImpl& Context, Core::InternalThreadState* Thread);
  static bool ResetForExec(ContextImpl& Context, Core::InternalThreadState* Thread,
                           bool PreserveCodeCache = false);
#endif

private:
  static bool AttachWorkerCodeCache(ContextImpl& Context, Core::InternalThreadState* Thread,
                                    std::shared_ptr<void>& SavedTempRuntime);
  static void DetachWorkerCodeCache(ContextImpl& Context, Core::InternalThreadState* Thread,
                                    std::shared_ptr<void>& SavedTempRuntime);
  static void DestroyCurrentWorkerCodeCache() noexcept;
  static void ClearRuntimeHandles(WasmThreadRuntime& Runtime,
                                  fextl::unordered_map<uint64_t, CPU::CodeHandle>& SlotToHandle);

  friend bool AttachWasmWorkerCodeCache(ContextImpl& Context, Core::InternalThreadState* Thread,
                                        std::shared_ptr<void>& SavedTempRuntime) {
    return AttachWorkerCodeCache(Context, Thread, SavedTempRuntime);
  }
  friend void DetachWasmWorkerCodeCache(ContextImpl& Context, Core::InternalThreadState* Thread,
                                        std::shared_ptr<void>& SavedTempRuntime) {
    DetachWorkerCodeCache(Context, Thread, SavedTempRuntime);
  }
  friend void DestroyCurrentWasmWorkerCodeCache() noexcept {
    DestroyCurrentWorkerCodeCache();
  }
  friend void ClearWasmWorkerRuntimeHandles(void* Runtime,
                                            fextl::unordered_map<uint64_t, CPU::CodeHandle>& SlotToHandle) {
    ClearRuntimeHandles(*static_cast<WasmThreadRuntime*>(Runtime), SlotToHandle);
  }

#if defined(WAFEX_CODE_ARENA) && WAFEX_CODE_ARENA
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
  friend bool ResetWasmGeneratedCodeForExec(ContextImpl& Context, Core::InternalThreadState* Thread,
                                            bool PreserveCodeCache) {
    return ResetForExec(Context, Thread, PreserveCodeCache);
  }
#endif
};
} // namespace FEXCore::Context

extern "C" FEX_DEFAULT_VISIBILITY void WafexDestroyWorkerCodeCache() noexcept;
#endif
