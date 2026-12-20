// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "ScalarLoopOps.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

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

void EmitByteSumLoopPrefix(LoweringContext& Context, IR::Ref Block) {
  if (!Context.FastMem || !Context.HasHoistedPageCache || Context.GuestAddressSize != IR::OpSize::i64Bit) {
    return;
  }
  auto& IR = Context.IR;
  auto IsGPR = [](Register Reg) noexcept {
    return (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < 16) ||
           (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount);
  };
  auto TryConst64 = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept -> bool {
    if (W.IsInvalid() || W.IsImmediate()) {
      return false;
    }
    const auto* H = IR.GetOp<IR::IROp_Header>(W);
    if (H->Op == IR::OP_INLINECONSTANT) {
      Out = IR.GetOp<IR::IROp_InlineConstant>(W)->Constant;
      return true;
    }
    if (H->Op == IR::OP_CONSTANT) {
      Out = IR.GetOp<IR::IROp_Constant>(W)->Constant;
      return true;
    }
    return false;
  };

  // Match post-RA byte-sum self-loops (x86_64 register-acc, x86_64 flag-preserving tail, and arm64 context-acc):
  //   Val = (Wasm)LoadMem(TSO)(i8, Ptr)        [Offset.IsInvalid()]
  //   Ptr = Add(i64, Ptr, 1)                   [any order with Acc += Val]
  //   Acc = Add(i64, Acc, Val)                 OR  Tmp = LoadContext(i64, Off); Tmp += Val; StoreContext(i64, Tmp, Off)
  //   [optional: [Xor;] SubNZCV/SubWithFlags(i64, Ptr, Limit) [; StoreAF; StorePF]]
  //   CondJump(NEQ, compare_size=i64, Ptr != Limit, true_node=Block)
  std::array<IR::Ref, 10> Ops {};
  unsigned Count = 0;
  for (auto [Node, Op] : IR.GetCode(Block)) {
    switch (Op->Op) {
    case IR::OP_BEGINBLOCK:
    case IR::OP_ENDBLOCK:
    case IR::OP_GUESTOPCODE:
    case IR::OP_INLINECONSTANT:
    case IR::OP_CONSTANT:
      continue;
    default:
      if (Count == Ops.size()) {
        return;
      }
      Ops[Count++] = Node;
    }
  }
  if (Count < 4) {
    return;
  }

  const auto* LoadH = IR.GetOp<IR::IROp_Header>(Ops[0]);
  if (LoadH->Size != IR::OpSize::i8Bit) {
    return;
  }
  Register Ptr = Register::Invalid();
  auto CheckPlainByteLoad = [&](const auto* Load) noexcept -> bool {
    if (!Load || Load->Class != IR::RegClass::GPR || !Load->Offset.IsInvalid()) {
      return false;
    }
    Ptr = Operand(Load->Addr);
    return IsGPR(Ptr);
  };
  bool OkLoad = false;
  if (LoadH->Op == IR::OP_WASMLOADMEMTSO) {
    OkLoad = CheckPlainByteLoad(IR.GetOp<IR::IROp_WasmLoadMemTSO>(Ops[0]));
  } else if (LoadH->Op == IR::OP_WASMLOADMEM) {
    OkLoad = CheckPlainByteLoad(IR.GetOp<IR::IROp_WasmLoadMem>(Ops[0]));
  } else if (LoadH->Op == IR::OP_LOADMEM) {
    OkLoad = CheckPlainByteLoad(IR.GetOp<IR::IROp_LoadMem>(Ops[0]));
  }
  const Register Val {Ops[0]};
  if (!OkLoad || !IsGPR(Val) || Val == Ptr) {
    return;
  }

  const unsigned BranchIdx = Count - 1;
  const auto* BranchH = IR.GetOp<IR::IROp_Header>(Ops[BranchIdx]);
  if (BranchH->Op != IR::OP_CONDJUMP) {
    return;
  }
  const auto* Branch = IR.GetOp<IR::IROp_CondJump>(Ops[BranchIdx]);
  if (Branch->Cond != IR::CondClass::NEQ || Branch->TrueBlock.ID().Value != IR.WrapNode(Block).ID().Value) {
    return;
  }

  unsigned BodyEnd = BranchIdx;
  Register Limit = Register::Invalid();
  if (Branch->FromNZCV) {
    // Allow optional trailing StorePF/StoreAF produced by x86_64 SubWithFlags.
    while (BodyEnd > 1) {
      const auto TailOp = IR.GetOp<IR::IROp_Header>(Ops[BodyEnd - 1])->Op;
      if (TailOp == IR::OP_STOREPF || TailOp == IR::OP_STOREAF) {
        BodyEnd -= 1;
        continue;
      }
      break;
    }
    if (BodyEnd < 2) {
      return;
    }
    const auto* CmpH = IR.GetOp<IR::IROp_Header>(Ops[BodyEnd - 1]);
    if (CmpH->Size != IR::OpSize::i64Bit) {
      return;
    }
    if (CmpH->Op == IR::OP_SUBNZCV) {
      const auto* Cmp = IR.GetOp<IR::IROp_SubNZCV>(Ops[BodyEnd - 1]);
      if (Operand(Cmp->Src1) == Ptr) {
        Limit = Operand(Cmp->Src2);
      } else if (Operand(Cmp->Src2) == Ptr) {
        Limit = Operand(Cmp->Src1);
      }
      BodyEnd -= 1;
    } else if (CmpH->Op == IR::OP_SUBWITHFLAGS) {
      const auto* Cmp = IR.GetOp<IR::IROp_SubWithFlags>(Ops[BodyEnd - 1]);
      if (Operand(Cmp->Src1) == Ptr) {
        Limit = Operand(Cmp->Src2);
      } else if (Operand(Cmp->Src2) == Ptr) {
        Limit = Operand(Cmp->Src1);
      }
      BodyEnd -= 1;
      // Optional x86_64 AF helper: Xor(i64, Ptr, Limit) immediately before SubWithFlags.
      if (BodyEnd > 1) {
        const auto* PrevH = IR.GetOp<IR::IROp_Header>(Ops[BodyEnd - 1]);
        if (PrevH->Op == IR::OP_XOR && PrevH->Size == IR::OpSize::i64Bit) {
          const auto* XorOp = IR.GetOp<IR::IROp_Xor>(Ops[BodyEnd - 1]);
          if ((Operand(XorOp->Src1) == Ptr && Operand(XorOp->Src2) == Limit) ||
              (Operand(XorOp->Src2) == Ptr && Operand(XorOp->Src1) == Limit)) {
            BodyEnd -= 1;
          }
        }
      }
    } else {
      return;
    }
  } else {
    if (Branch->CompareSize != IR::OpSize::i64Bit) {
      return;
    }
    if (Operand(Branch->Cmp1) == Ptr) {
      Limit = Operand(Branch->Cmp2);
    } else if (Operand(Branch->Cmp2) == Ptr) {
      Limit = Operand(Branch->Cmp1);
    }
  }
  if (!IsGPR(Limit) || Limit == Ptr || Limit == Val) {
    return;
  }

  Register Acc = Register::Invalid();
  bool AccIsContext = false;
  uint32_t AccContextOffset = 0;
  bool MatchedPtrInc = false;
  bool MatchedAccAdd = false;
  unsigned Idx = 1;
  while (Idx < BodyEnd) {
    const auto* H = IR.GetOp<IR::IROp_Header>(Ops[Idx]);
    if (!MatchedPtrInc && H->Op == IR::OP_ADD && H->Size == IR::OpSize::i64Bit) {
      const auto* Add = IR.GetOp<IR::IROp_Add>(Ops[Idx]);
      const Register Dest {Ops[Idx]};
      uint64_t C = 0;
      if (Dest == Ptr &&
          ((Operand(Add->Src1) == Ptr && TryConst64(Add->Src2, C) && C == 1) ||
           (Operand(Add->Src2) == Ptr && TryConst64(Add->Src1, C) && C == 1))) {
        MatchedPtrInc = true;
        Idx += 1;
        continue;
      }
    }
    if (!MatchedAccAdd && H->Op == IR::OP_ADD && H->Size == IR::OpSize::i64Bit) {
      const auto* Add = IR.GetOp<IR::IROp_Add>(Ops[Idx]);
      const Register Dest {Ops[Idx]};
      if (IsGPR(Dest) && Dest != Ptr && Dest != Val && Dest != Limit &&
          ((Operand(Add->Src1) == Dest && Operand(Add->Src2) == Val) ||
           (Operand(Add->Src2) == Dest && Operand(Add->Src1) == Val))) {
        Acc = Dest;
        MatchedAccAdd = true;
        Idx += 1;
        continue;
      }
    }
    if (!MatchedAccAdd && Idx + 2 < BodyEnd && H->Op == IR::OP_LOADCONTEXT && H->Size == IR::OpSize::i64Bit) {
      const auto* LoadCtx = IR.GetOp<IR::IROp_LoadContext>(Ops[Idx]);
      const auto* AddH = IR.GetOp<IR::IROp_Header>(Ops[Idx + 1]);
      const auto* StoreH = IR.GetOp<IR::IROp_Header>(Ops[Idx + 2]);
      if (LoadCtx->Class == IR::RegClass::GPR && AddH->Op == IR::OP_ADD && AddH->Size == IR::OpSize::i64Bit &&
          StoreH->Op == IR::OP_STORECONTEXT && StoreH->Size == IR::OpSize::i64Bit) {
        const auto* Add = IR.GetOp<IR::IROp_Add>(Ops[Idx + 1]);
        const auto* StoreCtx = IR.GetOp<IR::IROp_StoreContext>(Ops[Idx + 2]);
        const Register LoadReg {Ops[Idx]};
        const Register AddReg {Ops[Idx + 1]};
        if (StoreCtx->Class == IR::RegClass::GPR && StoreCtx->Offset == LoadCtx->Offset &&
            IsGPR(LoadReg) && IsGPR(AddReg) && LoadReg != Ptr && LoadReg != Limit && AddReg != Ptr && AddReg != Limit &&
            Operand(StoreCtx->Value) == AddReg &&
            ((Operand(Add->Src1) == LoadReg && Operand(Add->Src2) == Val) ||
             (Operand(Add->Src2) == LoadReg && Operand(Add->Src1) == Val))) {
          AccIsContext = true;
          AccContextOffset = LoadCtx->Offset;
          MatchedAccAdd = true;
          Idx += 3;
          continue;
        }
      }
    }
    return;
  }
  if (!MatchedPtrInc || !MatchedAccAdd) {
    return;
  }

  auto& Function = Context.Function;
  const uint32_t PtrLocal = LocalForRegister(Ptr);
  const uint32_t AccLocal = AccIsContext ? WasmMemFastAddrLocal : LocalForRegister(Acc);
  const uint32_t LimitLocal = LocalForRegister(Limit);

  // Only accelerate non-wrapping spans of >= 17 bytes; leave the final byte
  // (Ptr == Limit - 1) to run in the normal loop so Val and all exit state stay exact.
  Function.LocalGet(PtrLocal);
  Function.LocalGet(LimitLocal);
  Function.I64LtU();
  Function.LocalGet(LimitLocal);
  Function.LocalGet(PtrLocal);
  Function.I64Sub();
  Function.LocalTee(WasmScratchLocal0);
  Function.I64Const(17);
  Function.I64GeU();
  Function.I32And();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(0x10000000ULL);
  Function.I64LtU();
  Function.I32And();
  Function.If();
  if (AccIsContext) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(AccContextOffset, 3), "Wasm64 byte-sum load context accumulator");
    Function.LocalSet(AccLocal);
  }
  // Remaining = (Limit - Ptr) - 1
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(1);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal0);

  // Outer page loop: at most 1 ProbeReadSpan per 4 KiB page (4,096x fewer checks).
  Function.Loop();
  // BytesToPageEnd = WasmMemoryPageSize - (Ptr & WasmMemoryPageMask)
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
  Function.LocalGet(PtrLocal);
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
  Function.I64And();
  Function.I64Sub();
  Function.LocalTee(WasmScratchLocal1);
  // Chunk = min(Remaining, BytesToPageEnd)
  Function.LocalGet(WasmScratchLocal0);
  Function.LocalGet(WasmScratchLocal1);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64LtU();
  Function.Select();
  Function.LocalSet(WasmScratchLocal1);

  // ProbeReadSpan(Ptr, WasmMemoryPageSize - Chunk, PageCache, SeqReadTag)
  Function.LocalGet(PtrLocal);
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Sub();
  Function.LocalGet(WasmPageCacheLocal);
  Function.LocalGet(WasmMemorySeqReadTagLocal);
  Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
  Function.LocalTee(WasmMemFastPtrLocal);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.IfLikely();
  // Save Chunk as inner-loop counter (WasmScratchLocal2).
  Function.LocalGet(WasmScratchLocal1);
  Function.LocalSet(WasmScratchLocal2);
  // 4x unrolled byte-sum inner loop with zero MRU/budget checks.
  Function.Loop();
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(4);
  Function.I64GeU();
  Function.IfLikely();
  Function.LocalGet(AccLocal);
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(0, 0), "Wasm64 byte-sum fast load8[0]");
  Function.I64Add();
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(1, 0), "Wasm64 byte-sum fast load8[1]");
  Function.I64Add();
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(2, 0), "Wasm64 byte-sum fast load8[2]");
  Function.I64Add();
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(3, 0), "Wasm64 byte-sum fast load8[3]");
  Function.I64Add();
  Function.LocalSet(AccLocal);
  Function.LocalGet(WasmMemFastPtrLocal);
  Function.I64Const(4);
  Function.I64Add();
  Function.LocalSet(WasmMemFastPtrLocal);
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(4);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal2);
  Require(Function.Br(1), "Wasm64 byte-sum inner 4x backedge");
  Function.End();
  Function.End();

  // Scalar tail (0..3 bytes).
  Function.Loop();
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.If();
  Function.LocalGet(AccLocal);
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(0, 0), "Wasm64 byte-sum fast tail load8");
  Function.I64Add();
  Function.LocalSet(AccLocal);
  Function.LocalGet(WasmMemFastPtrLocal);
  Function.I64Const(1);
  Function.I64Add();
  Function.LocalSet(WasmMemFastPtrLocal);
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(1);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal2);
  Require(Function.Br(1), "Wasm64 byte-sum tail backedge");
  Function.End();
  Function.End();

  // Advance Ptr and Remaining; continue outer page loop if Remaining > 0.
  Function.LocalGet(PtrLocal);
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Add();
  Function.LocalSet(PtrLocal);
  Function.LocalGet(WasmScratchLocal0);
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Sub();
  Function.LocalTee(WasmScratchLocal0);
  Function.I64Eqz();
  Function.I32Eqz();
  Require(Function.BrIfLikely(1), "Wasm64 byte-sum outer page loop");
  Function.End(); // End IfLikely(HostPtr != 0)
  Function.End(); // End outer Loop
  if (AccIsContext) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(AccLocal);
    Require(Function.I64Store(AccContextOffset, 3), "Wasm64 byte-sum store context accumulator");
  }
  Function.End(); // End outer If(guard)
}
} // namespace FEXCore::CPU::Wasm64
