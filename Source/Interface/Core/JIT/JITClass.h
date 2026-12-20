// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Core/JIT/Relocations.h"

#include <FEXCore/fextl/memory.h>
#include <FEXCore/fextl/unordered_map.h>
#include <FEXCore/fextl/vector.h>

#include <optional>
#include <span>

namespace FEXCore::Context {
class ContextImpl;
}

namespace FEXCore::CPU {
class CodeManager;

class Wasm64JITCore final : public CPUBackend {
public:
  Wasm64JITCore(FEXCore::Context::ContextImpl* Context, FEXCore::Core::InternalThreadState* Thread, CodeManager& CodeManager);
  ~Wasm64JITCore() override;

  [[nodiscard]]
  CompiledCode EmitJITCode(uint64_t Entry, uint64_t Size, bool SingleInst, const FEXCore::IR::IRListView* IR,
                           FEXCore::Core::DebugData* DebugData, bool CheckTF) override;

  [[nodiscard]]
  fextl::vector<FEXCore::CPU::Relocation> TakeRelocations(uint64_t GuestBaseAddress) override;

  void ClearCache() override;

  // Caller has removed every RIP alias and excluded active generated frames.
  void RetireSlots(std::span<const uint64_t> SortedSlots);

  void RegisterAdoptedSlot(uint64_t Slot, CodeHandle Handle);

  void AttachPersistentRuntime(CodeManager& PersistentManager,
                               fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots);

  void DetachPersistentRuntime(fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots,
                               CodeManager* FallbackManager);

  [[nodiscard]] fextl::vector<uint64_t> TakeExtraCodePages();

private:
  CodeManager* Manager;
  WasmSystemImports CachedSystemImports {};
  std::optional<uint32_t> CachedThunkImport {};
  bool ImportsCached = false;
  fextl::unordered_map<uint64_t, CodeHandle> SlotToHandle;
  fextl::vector<uint64_t> LastExtraCodePages;
};

} // namespace FEXCore::CPU
