// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/CodeHandle.h"

#include <FEXCore/fextl/unordered_map.h>

#include <span>

namespace FEXCore::Context {
class ContextImpl;
}

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEXCore::CPU {
class CodeManager;

// Only the Wasm dispatch owner's backend reaches this quiescent operation.
void RetireWasm64Slots(CPUBackend& Backend, std::span<const uint64_t> SortedSlots);

void RegisterWasm64AdoptedSlot(CPUBackend& Backend, uint64_t Slot, CodeHandle Handle);

void AttachWasm64PersistentRuntime(CPUBackend& Backend, CodeManager& PersistentManager,
                                 fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots);

void DetachWasm64PersistentRuntime(CPUBackend& Backend, fextl::unordered_map<uint64_t, CodeHandle>& PersistentSlots,
                                 CodeManager* FallbackManager);

[[nodiscard]] fextl::vector<uint64_t> TakeWasm64ExtraCodePages(CPUBackend& Backend);

[[nodiscard]] fextl::unique_ptr<CPUBackend> CreateWasm64JITCore(FEXCore::Context::ContextImpl* Context,
                                                                 FEXCore::Core::InternalThreadState* Thread,
                                                                 CodeManager& CodeManager);
} // namespace FEXCore::CPU
