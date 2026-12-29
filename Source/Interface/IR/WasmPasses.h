// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/IR/IR.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::IR {
class PassManager;
}

namespace FEXCore::CPU::Wasm64 {
enum CtxScanHints : uint32_t {
  kCtxHintDeadFlagOp = 1u << 0,
  kCtxHintNZCVSelect = 1u << 1,
  kCtxHintFormCtx = 1u << 2,
  kCtxHintFoldCand = 1u << 3,
};

void ConfigureWasmPasses(IR::PassManager &PassManager);
void NormalizeWasmVectors(IR::IREmitter *IREmit);
void NormalizeWasmVectorExtractsFromSpan(IR::IREmitter *IREmit, const IR::Ref *Nodes, size_t Count);
void NormalizeWasmVectorSignControlFromSpan(IR::IREmitter *IREmit, const IR::Ref *Nodes, size_t Count);
void NormalizeWasmMemoryEffects(IR::IREmitter *IREmit);
void NormalizeWasmMemoryEffectsFromSpans(IR::IREmitter *IREmit,
                                         const IR::Ref *LoadNodes, size_t LoadCount,
                                         const IR::Ref *VecElemNodes, size_t VecElemCount,
                                         const IR::Ref *VecBcastNodes, size_t VecBcastCount,
                                         bool MayHaveFormCtx = true);
void NormalizeWasmX87ControlWords(IR::IREmitter *IREmit);
void NormalizeWasmX87ControlWordsFromSpan(IR::IREmitter *IREmit, const IR::Ref *Nodes, size_t Count);
// Preserve full-SMC state while folding flags branches on their unique success
// edge.
void NormalizeWasmSMCBranches(IR::IREmitter *IREmit);
void NormalizeWasmContextAccesses(IR::IREmitter *IREmit);
void NormalizeWasmDeadFlagALU(IR::IREmitter *IREmit);
void NormalizeWasmFlagSelects(IR::IREmitter *IREmit);
void NormalizeWasmFlagSelectsWithHints(IR::IREmitter *IREmit, uint32_t CtxHints);
void NormalizeWasmAlgebraic(IR::IREmitter *IREmit);
void NormalizeWasmLocalContextForwarding(IR::IREmitter *IREmit);
uint32_t NormalizeWasmLocalContextForwardingWithHints(IR::IREmitter *IREmit);
// Fold a dead SubNZCV producer into a direct integer comparison branch.
// The caller must establish that NZCV is dead on every outgoing path.
bool FoldDeadCompareBranch(IR::IREmitter *IREmit, IR::IRListView &CurrentIR,
                           IR::IROp_CondJump *Op, IR::Ref CodeNode);
} // namespace FEXCore::CPU::Wasm64
