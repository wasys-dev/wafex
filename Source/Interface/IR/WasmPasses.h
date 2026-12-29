// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/IR/IR.h"
#include <span>

namespace FEXCore::IR {
class PassManager;
}

namespace FEXCore::CPU::Wasm64 {
void ConfigureWasmPasses(IR::PassManager &PassManager);
void NormalizeWasmVectors(IR::IREmitter *IREmit);
void NormalizeWasmMemoryEffects(IR::IREmitter *IREmit);
void NormalizeWasmMemoryEffectsCollected(IR::IREmitter *IREmit,
                                         std::span<const IR::Ref> LoadNodes,
                                         std::span<const IR::Ref> VectorElementLoadNodes,
                                         std::span<const IR::Ref> VectorBroadcastLoadNodes);
void NormalizeWasmX87ControlWords(IR::IREmitter *IREmit);
// Preserve full-SMC state while folding flags branches on their unique success
// edge.
void NormalizeWasmSMCBranches(IR::IREmitter *IREmit);
void NormalizeWasmContextAccesses(IR::IREmitter *IREmit);
void NormalizeWasmDeadFlagALU(IR::IREmitter *IREmit);
void NormalizeWasmFlagSelects(IR::IREmitter *IREmit);
void NormalizeWasmAlgebraic(IR::IREmitter *IREmit);
void NormalizeWasmLocalContextForwarding(IR::IREmitter *IREmit);
// Fold a dead SubNZCV producer into a direct integer comparison branch.
// The caller must establish that NZCV is dead on every outgoing path.
bool FoldDeadCompareBranch(IR::IREmitter *IREmit, IR::IRListView &CurrentIR,
                           IR::IROp_CondJump *Op, IR::Ref CodeNode);
} // namespace FEXCore::CPU::Wasm64
