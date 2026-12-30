// SPDX-License-Identifier: MIT
#include "Interface/IR/WasmPasses.h"

#include "Interface/Core/Helpers/X87ControlWord.h"
#include "Interface/IR/IREmitter.h"

#include <cstddef>

namespace FEXCore::CPU::Wasm64 {
void NormalizeWasmX87ControlWordsFromSpan(IR::IREmitter* IREmit, const IR::Ref* FCWStores, size_t Count) {
  if (IREmit == nullptr || Count == 0) {
    return;
  }

  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  const IR::Ref RestoredWriteCursor = IREmit->GetWriteCursor();
  for (size_t I = 0; I < Count; ++I) {
    const IR::Ref Node = FCWStores[I];
    // Preserve the low 16 guest bits, clear reserved bits, and set the x87
    // control word's architecturally fixed bit 6 before the context write.
    const auto* Store = CurrentIR.GetOp<IR::IROp_StoreContext>(Node);
    if (Store->Value.IsInvalid()) {
      continue;
    }
    const IR::Ref Value = CurrentIR.GetNode(Store->Value);

    IREmit->SetWriteCursorBefore(Node);
    const IR::Ref Low16 = IREmit->_Bfe(IR::OpSize::i32Bit, 16, 0, Value).Node;
    // This pass rewrites stores in several blocks. Give each mask its own
    // inline operand because the emitter's constant pool is block-local.
    const IR::Ref WritableMask = IREmit->_InlineConstant(X87ControlWord::WritableMask);
    const IR::Ref Masked = IREmit->_And(IR::OpSize::i32Bit, Low16, WritableMask);
    const IR::Ref RequiredOneBits = IREmit->_InlineConstant(X87ControlWord::RequiredOneBits);
    const IR::Ref Normalized = IREmit->_Or(IR::OpSize::i32Bit, Masked, RequiredOneBits);
    IREmit->ReplaceNodeArgument(Node, IR::IROp_StoreContext::Value_Index, Normalized);
    CurrentIR = IREmit->ViewIR();
  }
  IREmit->SetWriteCursor(RestoredWriteCursor);
}

void NormalizeWasmX87ControlWords(IR::IREmitter* IREmit) {
  if (IREmit == nullptr) {
    return;
  }

  IR::IRListView CurrentIR = IREmit->ViewIR();
  if (CurrentIR.PostRA()) {
    return;
  }

  // Collect stable refs before inserting IR. Inserting operations can grow
  // the arena and invalidate typed pointers into existing nodes.
  thread_local fextl::vector<IR::Ref> FCWStores;
  FCWStores.clear();
  for (auto [BlockNode, BlockHeader] : CurrentIR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : CurrentIR.GetCode(BlockNode)) {
      if (Op->Op != IR::OP_STORECONTEXT) {
        continue;
      }

      const auto* Header = CurrentIR.GetOp<IR::IROp_Header>(CodeNode);
      const auto* Store = CurrentIR.GetOp<IR::IROp_StoreContext>(CodeNode);
      if (Header->Size == IR::OpSize::i16Bit && Store->Class == IR::RegClass::GPR &&
          Store->Offset == offsetof(FEXCore::Core::CPUState, FCW)) {
        FCWStores.push_back(CodeNode);
      }
    }
  }

  NormalizeWasmX87ControlWordsFromSpan(IREmit, FCWStores.data(), FCWStores.size());
}
} // namespace FEXCore::CPU::Wasm64
