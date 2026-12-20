// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Code management boundary for dynamically generated WebAssembly code.
Architecturally this sits where upstream FEXCore's SharedCodeBufferManager
sits: the backend hands off a compilation artifact, the manager owns how it
becomes callable. The environment interface is reserved until captured
environments are implemented.
$end_info$
*/

#pragma once

#include "Interface/Core/CodeHandle.h"

#include <FEXCore/fextl/map.h>
#include <FEXCore/fextl/unordered_map.h>
#include <FEXCore/fextl/vector.h>

#include <CodeEmitter/Wasm/Emitter.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace FEXCore::CPU {

/**
 * @brief Bare function body handed from the JIT to the manager.
 */
using WasmFunctionBody = CodeEmitter::WasmFunctionBody;

struct WasmInternalHelper {
  CodeEmitter::FunctionType Type;
  WasmFunctionBody Body;
  std::span<const CodeEmitter::BranchHint> BranchHints {};
};

/**
 * @brief Reserved environment interface for future captured functions.
 *
 * BatchModuleCodeManager currently rejects non-null environments explicitly;
 * the type does not imply that environment capture or lookup is implemented.
 */
class JITEnvironment {
public:
  virtual ~JITEnvironment() = default;
  virtual uint32_t NumImports() const = 0;
};

enum class CodeReleaseResult : uint8_t {
  Released,
  Deferred,
  Unsupported,
};

enum class CodeRetirementStatus : uint8_t {
  NotRetired,
  Released,
  Deferred,
  Unsupported,
  Unknown,
};

/**
 * @brief Turns bare bodies into callable code.
 *
 * Handle resolution only succeeds after a complete generation has been
 * published. Destruction logically invalidates the handle immediately.
 */
class CodeManager {
public:
  virtual ~CodeManager() = default;

  /**
   * @brief Registers one compiled function, or returns an invalid handle.
   */
  virtual CodeHandle CreateFunction(WasmFunctionBody Body,
                                    CodeEmitter::FunctionType Type,
                                    JITEnvironment *Env,
                                    std::optional<std::span<const uint32_t>> UsedImports = std::nullopt,
                                    std::span<const WasmInternalHelper> InternalHelpers = {},
                                    std::span<const CodeEmitter::BranchHint> BranchHints = {}) = 0;
  virtual void DestroyFunction(CodeHandle Handle) = 0;
  /** Same logical invalidation as individual calls; implementations may batch
   * structural retirement work while preserving callback ordering. */
  virtual void DestroyFunctions(std::span<const CodeHandle> Handles) {
    for (CodeHandle Handle : Handles) DestroyFunction(Handle);
  }

  /**
   * @brief Returns the real callable table slot only for a ready handle.
   */
  virtual std::optional<uint64_t> ResolveFunction(CodeHandle Handle) const = 0;

  /**
   * @brief Looks up an imported function by its Wasm module and field names.
   */
  virtual std::optional<uint32_t> FindFunctionImport(const char *Module, const char *Field) const {
    (void)Module;
    (void)Field;
    return std::nullopt;
  }

  /**
   * @brief Type index of the block ABI for indirect dispatch through table 0.
   */
  virtual std::optional<uint32_t> TailBlockTypeIndex() const { return std::nullopt; }

  /**
   * @brief Absolute Wasm function index that the next CreateFunction() primary
   * body will receive inside the active module generation, or std::nullopt when
   * single-block compact UsedImports indexing is active.
   */
  virtual std::optional<uint32_t> NextDefinedFunctionIndex() const { return std::nullopt; }

  /**
   * @brief Flushes batched compilation and retries deferred retirements.
   *
   * False means the current module generation was not committed. Its handles
   * remain pending and a later call may retry the same generation while
   * callers still own at least one of its handles.
   */
  virtual bool Flush() { return true; }

  /**
   * @brief Returns the next generation number when no uncommitted functions are
   * pending, or std::nullopt if external slot adoption is unavailable.
   */
  virtual std::optional<uint32_t> NextGenerationNumber() const { return std::nullopt; }

  /**
   * @brief Adopts a single host-bound table slot (e.g. Pre-IR guest-bytes cache hit)
   * into a Ready CodeHandle owned by GenerationNumber.
   */
  virtual CodeHandle AdoptExternalSlot(uint32_t GenerationNumber, uint64_t TableSlot) {
    (void)GenerationNumber;
    (void)TableSlot;
    return {};
  }
};

/**
 * @brief Today's implementation: batches bodies, commits per generation.
 *
 * This prototype is single-threaded and requires a quiescent caller when
 * destroying a handle. The host callback must commit transactionally: false
 * means it published no callable slot, while true fills one distinct real
 * table slot for every exported function in insertion order. A successful
 * release callback must detach all slots and release the generation's host
 * references; Deferred and Unsupported are retained and never treated as
 * successful reclamation. The host must not assign any slot owned by an
 * active or not-yet-released generation to a new generation.
 */
class BatchModuleCodeManager final : public CodeManager {
public:
  struct FunctionImport {
    CodeEmitter::WasmName Module;
    CodeEmitter::WasmName Field;
    CodeEmitter::FunctionType Type;
  };

  // ModuleBytes and TableSlots are borrowed for this synchronous callback.
  // False must leave the host table and generation registry unchanged.
  using CommitFn = bool (*)(void *UserData, uint32_t Generation,
                            uint8_t const *ModuleBytes, size_t Size,
                            uint64_t *TableSlots, size_t FunctionCount);
  // A Released result confirms slots and host references are detached;
  // Deferred/Unsupported preserve the generation and its slot reservations.
  using ReleaseFn = CodeReleaseResult (*)(void *UserData, uint32_t Generation,
                                          uint64_t const *TableSlots,
                                          size_t FunctionCount);

  struct Config {
    uint32_t BlocksPerGeneration = 128;
    CommitFn Commit = nullptr;
    void *UserData = nullptr;
    ReleaseFn Release = nullptr;
    // Required maximum for the shared memory64 import, supplied by the target
    // SDK/profile rather than guessed by the manager.
    uint64_t MaximumMemoryPages = 0;
    // Optional inclusive table-slot upper bound. Zero preserves arbitrary
    // bridge slots; a bound preallocates occupancy (including valid slot 0).
    uint64_t MaximumTableSlot = 0;
    // Owned imports are declared in this order in every generation. Their
    // absolute function indices remain stable across generations.
    fextl::vector<FunctionImport> FunctionImports;
  };

  explicit BatchModuleCodeManager(Config Config_);

  CodeHandle CreateFunction(WasmFunctionBody Body,
                            CodeEmitter::FunctionType Type,
                            JITEnvironment *Env,
                            std::optional<std::span<const uint32_t>> UsedImports = std::nullopt,
                            std::span<const WasmInternalHelper> InternalHelpers = {},
                            std::span<const CodeEmitter::BranchHint> BranchHints = {}) override;
  void DestroyFunction(CodeHandle Handle) override;
  void DestroyFunctions(std::span<const CodeHandle> Handles) override;
  std::optional<uint64_t> ResolveFunction(CodeHandle Handle) const override;
  std::optional<uint32_t> FindFunctionImport(const char *Module, const char *Field) const override;
  std::optional<uint32_t> TailBlockTypeIndex() const override { return BlockTypeIndex; }
  std::optional<uint32_t> NextDefinedFunctionIndex() const override;
  bool Flush() override;
  std::optional<uint32_t> NextGenerationNumber() const override;
  CodeHandle AdoptExternalSlot(uint32_t GenerationNumber, uint64_t TableSlot) override;

  /**
   * @brief Last retirement result for a handle's generation.
   *
   * Deferred and Unsupported generations are retained so Flush() can retry a
   * later quiescent release. Invalid or unknown handles return Unknown.
   */
  CodeRetirementStatus GetRetirementStatus(CodeHandle Handle) const;

  /**
   * @brief Type index of the uniform block ABI inside the current generation.
   */
  uint32_t CurrentGenerationBlockTypeIndex() const { return BlockTypeIndex; }

private:
  enum class FunctionState : uint8_t {
    Pending,
    Ready,
    Destroyed,
  };

  struct HandleRecord {
    uint32_t Generation = 0;
    uint64_t TableSlot = ~uint64_t{0};
    FunctionState State = FunctionState::Pending;
  };

  struct GenerationRecord {
    uint32_t Number = 0;
    fextl::vector<uint64_t> HandleIds;
    fextl::vector<uint64_t> TableSlots;
    CodeRetirementStatus RetirementStatus = CodeRetirementStatus::NotRetired;
  };

  struct ReleasedHandleRange {
    uint64_t First;
    uint64_t Last;
  };

  void StartGeneration(std::optional<std::span<const uint32_t>> UsedImports = std::nullopt);
  bool DiscardAbandonedGeneration();
  bool CommitCurrentGeneration();
  bool RetryRetirements();
  bool TryRetireGeneration(GenerationRecord &Record);
  void PruneReleasedGenerations();
  void RememberReleasedHandle(uint64_t HandleId);
  bool IsReleasedHandle(uint64_t HandleId) const;
  HandleRecord *FindHandle(CodeHandle Handle);
  HandleRecord const *FindHandle(CodeHandle Handle) const;
  GenerationRecord *FindGeneration(uint32_t Number);
  GenerationRecord const *FindGeneration(uint32_t Number) const;

  Config Cfg;
  CodeEmitter::ModuleBuilder Builder{
      CodeEmitter::ModuleConfig{CodeEmitter::TableIndexWidth::I64}};
  CodeEmitter::FunctionType const BlockType = CodeEmitter::BlockABIType();
  fextl::vector<uint64_t> CurrentHandles;
  fextl::unordered_map<uint64_t, HandleRecord> Handles;
  fextl::vector<GenerationRecord> CommittedGenerations;
  fextl::vector<uint8_t> OccupiedTableSlots;
  // Exact, sorted, disjoint ID intervals keep Released observable without
  // retaining per-handle or per-generation records forever.
  fextl::vector<ReleasedHandleRange> ReleasedHandleRanges;
  uint32_t BlockTypeIndex = 0;
  uint32_t BlocksInGeneration = 0;
  uint32_t DefinedFunctionsInGeneration = 0;
  uint32_t Generation = 0;
  uint64_t NextHandleId = 0;
  uint32_t ReleaseCallbackDepth = 0;
  uint32_t DestroyBatchDepth = 0;
  size_t ReservedTombstoneSlots = 0;
  bool RetirementRetryPending = false;
  bool ReleasedGenerationsPending = false;
  bool GenerationExhausted = false;
};

} // namespace FEXCore::CPU
