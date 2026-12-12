// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "ScalarLoopOps.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
  using Register = IR::PhysicalRegister;

  Register Operand(IR::OrderedNodeWrapper Value) {
    return Value.IsImmediate() ? Register(Value) : Register::Invalid();
  }

  bool IsGuestRegister(Register Reg) {
    return Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < 8;
  }

  // Match the entire post-RA block, including all definitions of registers
  // that survive a back edge. Only skip metadata and inlined constants.
  struct LoopBody {
    const IR::IRListView& IR;
    std::array<IR::Ref, 13> Nodes {};
    unsigned Count {};

    bool Collect(IR::Ref Block) {
      for (auto [Node, Op] : IR.GetCode(Block)) {
        switch (Op->Op) {
        case IR::OP_BEGINBLOCK:
        case IR::OP_ENDBLOCK:
        case IR::OP_GUESTOPCODE:
        case IR::OP_INLINECONSTANT: continue;
        default:
          if (Count == Nodes.size() || (!Count && Op->Op != IR::OP_WASMLOADMEMTSO && Op->Op != IR::OP_STOREMEMTSO)) {
            return false;
          }
          Nodes[Count++] = Node;
        }
      }
      return Count == 10 || Count == 13;
    }

    template<typename Op>
    const Op* Get(unsigned Index, IR::OpSize Size = IR::OpSize::i32Bit) const {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Nodes[Index]);
      return Header->Op == Op::OPCODE && Header->Size == Size ? IR.GetOp<Op>(Nodes[Index]) : nullptr;
    }

    bool Add(unsigned Index, Register Output, Register Base, int32_t Delta) const {
      const auto* Op = Get<IR::IROp_Add>(Index);
      if (!Op || Register(Nodes[Index]) != Output || Operand(Op->Src1) != Base || Op->Src2.IsInvalid() || Op->Src2.IsImmediate() ||
          IR.GetOp<IR::IROp_Header>(Op->Src2)->Op != IR::OP_INLINECONSTANT) {
        return false;
      }
      return static_cast<uint32_t>(IR.GetOp<IR::IROp_InlineConstant>(Op->Src2)->Constant) == static_cast<uint32_t>(Delta);
    }

    static bool PlainWord(const auto* Op) {
      return Op && Op->Class == IR::RegClass::GPR && Op->Offset.IsInvalid() && Op->Align == IR::OpSize::i8Bit && Op->OffsetScale == 1;
    }

    bool Store(unsigned Index, Register Value, Register Address) const {
      const auto* Op = Get<IR::IROp_StoreMemTSO>(Index);
      return PlainWord(Op) && Operand(Op->Value) == Value && Operand(Op->Addr) == Address;
    }

    // cmp dst, end / jne self. Leave the final iteration in the normal
    // lowering path, including its computation of all live flag values.
    bool CompareAndRepeat(IR::Ref Block, Register Dst, Register Limit) const {
      const auto I = Count - 5;
      const auto* Xor = Get<IR::IROp_Xor>(I, IR::OpSize::i64Bit);
      const auto* Sub = Get<IR::IROp_SubWithFlags>(I + 1);
      const auto* AF = Get<IR::IROp_StoreAF>(I + 2);
      const auto* PF = Get<IR::IROp_StorePF>(I + 3);
      const Register A {IR::RegClass::GPRFixed, GuestAFRegister};
      const Register P {IR::RegClass::GPRFixed, GuestPFRegister};
      if (!Xor || !Sub || !AF || !PF || Register(Nodes[I]) != A || Register(Nodes[I + 1]) != P ||
          Operand(Xor->Src1) != Dst || Operand(Xor->Src2) != Limit || Operand(Sub->Src1) != Dst || Operand(Sub->Src2) != Limit ||
          Operand(AF->Value) != A || Operand(PF->Value) != P ||
          IR.GetOp<IR::IROp_Header>(Nodes[I + 4])->Op != IR::OP_CONDJUMP) {
        return false;
      }
      const auto* Branch = IR.GetOp<IR::IROp_CondJump>(Nodes[I + 4]);
      return Branch->FromNZCV && Branch->Cond == IR::CondClass::NEQ && Branch->Cmp1.IsInvalid() && Branch->Cmp2.IsInvalid() &&
             Branch->TrueBlock.ID().Value == IR.WrapNode(Block).ID().Value;
    }

    bool Copy(Register Dst, Register Src, Register Limit) const {
      // value = *src; dst += 4; src += 4; *(dst - 4) = value
      const auto* Load = Get<IR::IROp_WasmLoadMemTSO>(0);
      const Register Value {Nodes[0]};
      const Register Address {Nodes[3]};
      return PlainWord(Load) && Operand(Load->Addr) == Src && IsGuestRegister(Value) && Value != Dst && Value != Src && Value != Limit &&
             Add(1, Dst, Dst, 4) && Add(2, Src, Src, 4) && Address.AsRegClass() == IR::RegClass::GPR &&
             Add(3, Address, Dst, -4) && Store(4, Value, Address);
    }

    bool Fill(Register Dst, Register Value) const {
      if (!Store(0, Value, Dst) || !Add(7, Dst, Dst, 16)) {
        return false;
      }
      for (unsigned I = 1; I < 4; ++I) {
        const Register Address {Nodes[2 * I - 1]};
        if (Address.AsRegClass() != IR::RegClass::GPR || !Add(2 * I - 1, Address, Dst, 4 * I) || !Store(2 * I, Value, Address)) {
          return false;
        }
      }
      return true;
    }
  };
} // namespace

void EmitScalarLoopPrefix(LoweringContext& Context, IR::Ref Block) {
  LoopBody Body {Context.IR};
  if (!Context.SystemImports || !Body.Collect(Block)) {
    return;
  }
  const bool Copy = Body.Count == 10;
  const auto Import = Copy ? Context.SystemImports->MemoryBulkCopy : Context.SystemImports->MemoryBulkSet;
  const auto* Compare = Body.Get<IR::IROp_SubWithFlags>(Body.Count - 4);
  const auto* FirstStore = Body.Get<IR::IROp_StoreMemTSO>(0);
  if (!Import || !Compare || (!Copy && !FirstStore)) {
    return;
  }
  const Register Dst = Operand(Compare->Src1);
  const Register Limit = Operand(Compare->Src2);
  const Register Input = Copy ? Register(Body.Nodes[2]) : Operand(FirstStore->Value);
  if (!IsGuestRegister(Dst) || !IsGuestRegister(Input) || !IsGuestRegister(Limit) || Dst == Input || Dst == Limit || Input == Limit ||
      !Body.CompareAndRepeat(Block, Dst, Limit) || !(Copy ? Body.Copy(Dst, Input, Limit) : Body.Fill(Dst, Input))) {
    return;
  }

  auto& Function = Context.Function;
  // Do not repeatedly cross the import boundary for short, wrapping or
  // unaligned loops. The runtime independently checks the complete range.
  const uint32_t Stride = Copy ? 4 : 16;
  const uint32_t Minimum = 4 * Stride;
  Function.LocalGet(LocalForRegister(Limit));
  Function.LocalGet(LocalForRegister(Dst));
  Function.I64Sub();
  Function.LocalTee(WasmScratchLocal0);
  Function.I64Const(Minimum);
  Function.I64Sub();
  Function.I64Const(std::numeric_limits<uint32_t>::max() - Minimum);
  Function.I64LeU();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(Stride - 1);
  Function.I64And();
  Function.LocalGet(LocalForRegister(Dst));
  if (Copy) {
    Function.LocalGet(LocalForRegister(Input));
    Function.I64Or();
  }
  Function.I64Const(3);
  Function.I64And();
  Function.I64Or();
  Function.I64Eqz();
  Function.I32And();
  Function.If();
  Function.LocalGet(WasmScratchLocal0);
  Function.LocalGet(LocalForRegister(Dst));
  Function.LocalGet(LocalForRegister(Input));
  Function.LocalGet(WasmScratchLocal0);
  Function.I32Const(static_cast<int32_t>(Copy ? WasmScalarLoop::CopyDword : WasmScalarLoop::FillFourDwords));
  Function.LocalGet(WasmStateParameter);
  Context.CallImport(*Import);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal0);

  // Only the induction variables are inputs to the last iteration.
  // On refusal the helper returns the original byte count, so delta is 0.
  auto Advance = [&](Register Reg) {
    Function.LocalGet(LocalForRegister(Reg));
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Add();
    Function.LocalSet(LocalForRegister(Reg));
  };
  Advance(Dst);
  if (Copy) {
    Advance(Input);
  }
  Function.End();
}
} // namespace FEXCore::CPU::Wasm64
