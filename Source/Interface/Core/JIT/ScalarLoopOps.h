// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/IR/IntrusiveIRList.h"

namespace FEXCore::CPU::Wasm64 {
struct LoweringContext;
void EmitScalarLoopPrefix(LoweringContext& Context, IR::Ref Block);
void EmitByteSumLoopPrefix(LoweringContext& Context, IR::Ref Block);
void EmitArm64CopyLoopPrefix(LoweringContext& Context, IR::Ref Block);
void EmitArm64FillLoopPrefix(LoweringContext& Context, IR::Ref Block);
void EmitDualStreamVectorCopyLoopPrefix(LoweringContext& Context, IR::Ref Block);
void EmitVectorFillBurstLoopPrefix(LoweringContext& Context, IR::Ref Block);
void EmitVectorArithBurstLoopPrefix(LoweringContext& Context, IR::Ref Block);
void EmitVectorSearchBurstLoopPrefix(LoweringContext& Context, IR::Ref HeaderBlock, IR::Ref LatchBlock,
                                     uint32_t InsnsPerIter, uint32_t BudgetReserve);
} // namespace FEXCore::CPU::Wasm64
