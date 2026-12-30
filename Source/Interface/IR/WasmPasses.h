// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/IR/IR.h"

namespace FEXCore::IR {
class PassManager;
class IREmitter;
}

namespace FEXCore::CPU::Wasm64 {
void ConfigureWasmPasses(IR::PassManager &PassManager);
void SetPreserveGuestBoundaryFlags(bool Enabled) noexcept;
void PrepareWasmStage2FlagLiveness(IR::IREmitter *IREmit);
void RemoveWasmStage2FlagLiveness(IR::IREmitter *IREmit);
void RemoveWasmStage2GprLiveness(IR::IREmitter *IREmit);
void NormalizeWasmVectors(IR::IREmitter *IREmit);
void NormalizeWasmMemoryEffects(IR::IREmitter *IREmit);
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
