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
    case IR::OP_LOADREGISTER:
    case IR::OP_STOREREGISTER:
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
  // 8x unrolled balanced-tree byte-sum inner loop with zero MRU/budget checks.
  // Cuts loop-backedge overhead by 2x and critical-path add latency from 8 -> 3.
  Function.Loop();
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(8);
  Function.I64GeU();
  Function.IfLikely();
  Function.LocalGet(AccLocal);
  // ((b0 + b1) + (b2 + b3))
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(0, 0), "Wasm64 byte-sum fast load8[0]");
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(1, 0), "Wasm64 byte-sum fast load8[1]");
  Function.I64Add();
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(2, 0), "Wasm64 byte-sum fast load8[2]");
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(3, 0), "Wasm64 byte-sum fast load8[3]");
  Function.I64Add();
  Function.I64Add();
  // ((b4 + b5) + (b6 + b7))
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(4, 0), "Wasm64 byte-sum fast load8[4]");
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(5, 0), "Wasm64 byte-sum fast load8[5]");
  Function.I64Add();
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(6, 0), "Wasm64 byte-sum fast load8[6]");
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.I64Load8U(7, 0), "Wasm64 byte-sum fast load8[7]");
  Function.I64Add();
  Function.I64Add();
  Function.I64Add();
  Function.I64Add();
  Function.LocalSet(AccLocal);
  Function.LocalGet(WasmMemFastPtrLocal);
  Function.I64Const(8);
  Function.I64Add();
  Function.LocalSet(WasmMemFastPtrLocal);
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Const(8);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal2);
  Require(Function.Br(1), "Wasm64 byte-sum inner 8x backedge");
  Function.End();
  Function.End();

  // Scalar tail (0..7 bytes).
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

void EmitArm64CopyLoopPrefix(LoweringContext& Context, IR::Ref Block) {
  if (!Context.SystemImports || !Context.SystemImports->MemoryBulkCopy || !Context.FastMem ||
      !Context.HasHoistedPageCache || Context.GuestAddressSize != IR::OpSize::i64Bit) {
    return;
  }
  auto& IR = Context.IR;
  auto IsGPR = [](Register Reg) noexcept {
    return (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < 16) ||
           (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount);
  };
  auto IsFPR = [](Register Reg) noexcept {
    return Reg.AsRegClass() == IR::RegClass::FPR || Reg.AsRegClass() == IR::RegClass::FPRFixed;
  };
  auto TryConst64 = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept -> bool {
    if (W.IsInvalid()) {
      Out = 0;
      return true;
    }
    if (W.IsImmediate()) {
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

  // Match glibc arm64 __memcpy_generic 64-byte software-pipelined ldp/stp loop:
  //   stp q0, q1, [dst, dstOff + 0]
  //   ldp q0, q1, [src, srcOff + 0]
  //   stp q2, q3, [dst, dstOff + 32]
  //   ldp q2, q3, [src, srcOff + 32]
  //   add src, src, 64
  //   add dst, dst, 64
  //   subs len, len, 64
  //   b.hi self
  std::array<IR::Ref, 12> Ops {};
  std::array<std::pair<Register, Register>, 8> Copies {{
    {Register::Invalid(), Register::Invalid()}, {Register::Invalid(), Register::Invalid()},
    {Register::Invalid(), Register::Invalid()}, {Register::Invalid(), Register::Invalid()},
    {Register::Invalid(), Register::Invalid()}, {Register::Invalid(), Register::Invalid()},
    {Register::Invalid(), Register::Invalid()}, {Register::Invalid(), Register::Invalid()},
  }};
  unsigned CopyCount = 0;
  unsigned Count = 0;
  for (auto [Node, Op] : IR.GetCode(Block)) {
    switch (Op->Op) {
    case IR::OP_BEGINBLOCK:
    case IR::OP_ENDBLOCK:
    case IR::OP_GUESTOPCODE:
    case IR::OP_INLINECONSTANT:
    case IR::OP_CONSTANT:
    case IR::OP_LOADREGISTER:
    case IR::OP_STOREREGISTER:
      continue;
    case IR::OP_COPY: {
      const Register CpDest(Node);
      if (!IsFPR(CpDest) || Count < 8 || CopyCount == Copies.size()) {
        return;
      }
      const auto* Cp = IR.GetOp<IR::IROp_Copy>(Node);
      Copies[CopyCount++] = {CpDest, Operand(Cp->Source)};
      continue;
    }
    default:
      if (Count == Ops.size()) {
        return;
      }
      Ops[Count++] = Node;
    }
  }
  if (Count != 12) {
    return;
  }

  auto CheckStore = [&](unsigned I, Register& OutBase, Register& OutVal, uint64_t& OutOff) noexcept -> bool {
    const auto* H = IR.GetOp<IR::IROp_Header>(Ops[I]);
    if (H->Size != IR::OpSize::i128Bit) {
      return false;
    }
    auto CheckTyped = [&](const auto* St) noexcept -> bool {
      if (!St || St->Class != IR::RegClass::FPR || St->OffsetScale != 1) {
        return false;
      }
      OutBase = Operand(St->Addr);
      OutVal = Operand(St->Value);
      return IsGPR(OutBase) && IsFPR(OutVal) && TryConst64(St->Offset, OutOff);
    };
    if (H->Op == IR::OP_STOREMEM) {
      return CheckTyped(IR.GetOp<IR::IROp_StoreMem>(Ops[I]));
    }
    if (H->Op == IR::OP_WASMSTOREMEM) {
      return CheckTyped(IR.GetOp<IR::IROp_WasmStoreMem>(Ops[I]));
    }
    return false;
  };
  auto CheckLoad = [&](unsigned I, Register& OutBase, Register& OutVal, uint64_t& OutOff) noexcept -> bool {
    const auto* H = IR.GetOp<IR::IROp_Header>(Ops[I]);
    if (H->Size != IR::OpSize::i128Bit) {
      return false;
    }
    auto CheckTyped = [&](const auto* Ld) noexcept -> bool {
      if (!Ld || Ld->Class != IR::RegClass::FPR || Ld->OffsetScale != 1) {
        return false;
      }
      OutBase = Operand(Ld->Addr);
      OutVal = Register(Ops[I]);
      return IsGPR(OutBase) && IsFPR(OutVal) && TryConst64(Ld->Offset, OutOff);
    };
    if (H->Op == IR::OP_LOADMEM) {
      return CheckTyped(IR.GetOp<IR::IROp_LoadMem>(Ops[I]));
    }
    if (H->Op == IR::OP_WASMLOADMEM) {
      return CheckTyped(IR.GetOp<IR::IROp_WasmLoadMem>(Ops[I]));
    }
    return false;
  };

  auto ResolvesCopyTo = [&](Register SrcReg, Register DstReg) noexcept -> bool {
    if (SrcReg == DstReg) {
      return true;
    }
    for (unsigned C = 0; C < CopyCount; ++C) {
      if (Copies[C].first == DstReg && Copies[C].second == SrcReg) {
        return true;
      }
    }
    return false;
  };

  std::array<Register, 4> StBase {Register::Invalid(), Register::Invalid(), Register::Invalid(), Register::Invalid()};
  std::array<Register, 4> LdBase {Register::Invalid(), Register::Invalid(), Register::Invalid(), Register::Invalid()};
  std::array<Register, 4> Q {Register::Invalid(), Register::Invalid(), Register::Invalid(), Register::Invalid()};
  std::array<Register, 4> LdQ {Register::Invalid(), Register::Invalid(), Register::Invalid(), Register::Invalid()};
  std::array<uint64_t, 4> StOff {}, LdOff {};
  if (!CheckStore(0, StBase[0], Q[0], StOff[0]) ||
      !CheckStore(1, StBase[1], Q[1], StOff[1]) ||
      !CheckLoad(2, LdBase[0], LdQ[0], LdOff[0]) ||
      !CheckLoad(3, LdBase[1], LdQ[1], LdOff[1]) ||
      !CheckStore(4, StBase[2], Q[2], StOff[2]) ||
      !CheckStore(5, StBase[3], Q[3], StOff[3]) ||
      !CheckLoad(6, LdBase[2], LdQ[2], LdOff[2]) ||
      !CheckLoad(7, LdBase[3], LdQ[3], LdOff[3])) {
    return;
  }

  const Register Dst = StBase[0];
  const Register Src = LdBase[0];
  const uint64_t DstOff = StOff[0];
  const uint64_t SrcOff = LdOff[0];
  if (Dst == Src || DstOff > 4032 || SrcOff < 64 || SrcOff > 4032 || ((DstOff | SrcOff) & 7ULL) != 0) {
    return;
  }
  for (unsigned I = 0; I < 4; ++I) {
    if (StBase[I] != Dst || LdBase[I] != Src || StOff[I] != DstOff + I * 16ULL ||
        LdOff[I] != SrcOff + I * 16ULL || !ResolvesCopyTo(LdQ[I], Q[I])) {
      return;
    }
    for (unsigned J = I + 1; J < 4; ++J) {
      if (Q[I] == Q[J]) {
        return;
      }
    }
  }

  // Match add src, 64; add dst, 64 (either order).
  bool SawSrcAdd = false;
  bool SawDstAdd = false;
  for (unsigned I = 8; I <= 9; ++I) {
    const auto* H = IR.GetOp<IR::IROp_Header>(Ops[I]);
    if (H->Op != IR::OP_ADD || H->Size != IR::OpSize::i64Bit) {
      return;
    }
    const auto* Add = IR.GetOp<IR::IROp_Add>(Ops[I]);
    const Register Out {Ops[I]};
    uint64_t C = 0;
    if (!SawSrcAdd && Out == Src &&
        ((Operand(Add->Src1) == Src && TryConst64(Add->Src2, C) && C == 64) ||
         (Operand(Add->Src2) == Src && TryConst64(Add->Src1, C) && C == 64))) {
      SawSrcAdd = true;
      continue;
    }
    if (!SawDstAdd && Out == Dst &&
        ((Operand(Add->Src1) == Dst && TryConst64(Add->Src2, C) && C == 64) ||
         (Operand(Add->Src2) == Dst && TryConst64(Add->Src1, C) && C == 64))) {
      SawDstAdd = true;
      continue;
    }
    return;
  }
  if (!SawSrcAdd || !SawDstAdd) {
    return;
  }

  // Match subs len, len, 64; b.hi self.
  const auto* SubH = IR.GetOp<IR::IROp_Header>(Ops[10]);
  const auto* BranchH = IR.GetOp<IR::IROp_Header>(Ops[11]);
  if (SubH->Op != IR::OP_SUBWITHFLAGS || SubH->Size != IR::OpSize::i64Bit ||
      BranchH->Op != IR::OP_CONDJUMP) {
    return;
  }
  const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(Ops[10]);
  const Register Len {Ops[10]};
  uint64_t SubC = 0;
  if (!IsGPR(Len) || Len == Src || Len == Dst || Operand(Sub->Src1) != Len ||
      !TryConst64(Sub->Src2, SubC) || SubC != 64) {
    return;
  }
  const auto* Branch = IR.GetOp<IR::IROp_CondJump>(Ops[11]);
  if (!Branch->FromNZCV || Branch->Cond != IR::CondClass::UGT ||
      Branch->TrueBlock.ID().Value != IR.WrapNode(Block).ID().Value) {
    return;
  }

  auto& Function = Context.Function;
  const uint32_t SrcLocal = LocalForRegister(Src);
  const uint32_t DstLocal = LocalForRegister(Dst);
  const uint32_t LenLocal = LocalForRegister(Len);

  // Guard: Len > 128 && Len < 256 MiB, and [Dst+DstOff, +SkipBytes+64) does not overlap [Src+SrcOff, +SkipBytes+64).
  Function.LocalGet(LenLocal);
  Function.I64Const(128);
  Function.I64GtU();
  Function.LocalGet(LenLocal);
  Function.I64Const(0x10000000ULL);
  Function.I64LtU();
  Function.I32And();
  Function.If();

  // SkipBytes = ((Len - 1) & ~63) - 64   (multiple of 64, >= 64, leaves 65..128 bytes for final iteration).
  Function.LocalGet(LenLocal);
  Function.I64Const(1);
  Function.I64Sub();
  Function.I64Const(static_cast<int64_t>(~63ULL));
  Function.I64And();
  Function.I64Const(64);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal0);

  // Non-overlap check: (Dst+DstOff + Span <= Src+SrcOff) || (Src+SrcOff + Span <= Dst+DstOff), Span = SkipBytes + 64.
  Function.LocalGet(DstLocal);
  Function.I64Const(static_cast<int64_t>(DstOff + 64));
  Function.I64Add();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Add();
  Function.LocalGet(SrcLocal);
  Function.I64Const(static_cast<int64_t>(SrcOff));
  Function.I64Add();
  Function.I64LeU();
  Function.LocalGet(SrcLocal);
  Function.I64Const(static_cast<int64_t>(SrcOff + 64));
  Function.I64Add();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Add();
  Function.LocalGet(DstLocal);
  Function.I64Const(static_cast<int64_t>(DstOff));
  Function.I64Add();
  Function.I64LeU();
  Function.I32Or();
  Function.If();

  // Probe write span for initial 64-byte flush of (q0..q3) at [Dst + DstOff .. +64).
  Function.LocalGet(DstLocal);
  Function.I64Const(static_cast<int64_t>(DstOff));
  Function.I64Add();
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 64));
  Function.LocalGet(WasmPageCacheLocal);
  Function.LocalGet(WasmMemorySeqReadTagLocal);
  Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
  Function.LocalTee(WasmMemFastPtrLocal);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.If();

  // Flush initial (q0..q3) to [Dst + DstOff .. +64).
  for (unsigned I = 0; I < 4; ++I) {
    Function.LocalGet(WasmMemFastPtrLocal);
    Function.LocalGet(LocalForRegister(Q[I]));
    Require(Function.I64Store(I * 16, 3), "Wasm64 arm64-copy flush q lo");
    Function.LocalGet(WasmMemFastPtrLocal);
    Function.LocalGet(HighLocalForRegister(Q[I]));
    Require(Function.I64Store(I * 16 + 8, 3), "Wasm64 arm64-copy flush q hi");
  }

  // Probe read span for final (q0..q3) reload at [Src + SkipBytes + SrcOff - 64 .. +64).
  Function.LocalGet(SrcLocal);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Add();
  Function.I64Const(static_cast<int64_t>(SrcOff - 64));
  Function.I64Add();
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 64));
  Function.LocalGet(WasmPageCacheLocal);
  Function.LocalGet(WasmMemorySeqReadTagLocal);
  Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
  Function.LocalTee(WasmMemFastPtrLocal);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.If();

  // Bulk copy SkipBytes from (Src + SrcOff) to (Dst + DstOff + 64) via WafexMemoryBulkCopy (memory.copy).
  Function.LocalGet(DstLocal);
  Function.I64Const(static_cast<int64_t>(DstOff + 64));
  Function.I64Add();
  Function.LocalGet(SrcLocal);
  Function.I64Const(static_cast<int64_t>(SrcOff));
  Function.I64Add();
  Function.LocalGet(WasmScratchLocal0);
  Function.I32Const(1);
  Function.LocalGet(WasmStateParameter);
  Context.CallImport(*Context.SystemImports->MemoryBulkCopy);
  Function.I64Eqz();
  Function.If();

  // Reload final (q0..q3) from [Src + SkipBytes + SrcOff - 64 .. +64).
  for (unsigned I = 0; I < 4; ++I) {
    Function.LocalGet(WasmMemFastPtrLocal);
    Require(Function.I64Load(I * 16, 3), "Wasm64 arm64-copy reload q lo");
    Function.LocalSet(LocalForRegister(Q[I]));
    Function.LocalGet(WasmMemFastPtrLocal);
    Require(Function.I64Load(I * 16 + 8, 3), "Wasm64 arm64-copy reload q hi");
    Function.LocalSet(HighLocalForRegister(Q[I]));
  }

  // Advance Src, Dst, Len by SkipBytes; normal loop finishes final iteration + flags.
  Function.LocalGet(SrcLocal);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Add();
  Function.LocalSet(SrcLocal);
  Function.LocalGet(DstLocal);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Add();
  Function.LocalSet(DstLocal);
  Function.LocalGet(LenLocal);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Sub();
  Function.LocalSet(LenLocal);

  Function.End(); // End If(Uncopied == 0)
  Function.End(); // End If(ReadSpan != 0)
  Function.End(); // End If(WriteSpan != 0)
  Function.End(); // End If(non-overlapping)
  Function.End(); // End If(Len guard)
}

void EmitArm64FillLoopPrefix(LoweringContext& Context, IR::Ref Block) {
  if (!Context.SystemImports || !Context.SystemImports->MemoryBulkSet || !Context.FastMem ||
      !Context.HasHoistedPageCache || Context.GuestAddressSize != IR::OpSize::i64Bit) {
    return;
  }
  auto& IR = Context.IR;
  auto IsGPR = [](Register Reg) noexcept {
    return (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < 16) ||
           (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount);
  };
  auto IsFPR = [](Register Reg) noexcept {
    return Reg.AsRegClass() == IR::RegClass::FPR || Reg.AsRegClass() == IR::RegClass::FPRFixed;
  };
  auto TryConst64 = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept -> bool {
    if (W.IsInvalid()) {
      Out = 0;
      return true;
    }
    if (W.IsImmediate()) {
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

  // Match glibc arm64 __memset_generic 64-byte loops:
  //   (A) dc zva zero loop (0x40ae50..0x40ae5c, 9 ops):
  //       Base = And(i64, Dst, ~63); Zero = VectorImm(i128, 0);
  //       4x StoreMem(FPR, i128, Zero, Base, {0,16,32,48});
  //       Dst += 64; Len = SubWithFlags(i64, Len, 64); CondJump(UGT, FromNZCV=true)
  //   (B) non-zero stp q0, q0 loop (0x40adf8..0x40ae04, 7 ops):
  //       4x StoreMem(FPR, i128, Q0, Dst, {DstOff + 0,16,32,48});
  //       Dst += 64; Len = SubWithFlags(i64, Len, 64); CondJump(UGT, FromNZCV=true)
  std::array<IR::Ref, 9> Ops {};
  unsigned Count = 0;
  for (auto [Node, Op] : IR.GetCode(Block)) {
    switch (Op->Op) {
    case IR::OP_BEGINBLOCK:
    case IR::OP_ENDBLOCK:
    case IR::OP_GUESTOPCODE:
    case IR::OP_INLINECONSTANT:
    case IR::OP_CONSTANT:
    case IR::OP_LOADREGISTER:
    case IR::OP_STOREREGISTER:
      continue;
    default:
      if (Count == Ops.size()) {
        return;
      }
      Ops[Count++] = Node;
    }
  }
  if (Count != 9 && Count != 7) {
    return;
  }

  const bool IsZeroLoop = (Count == 9);
  Register Dst = Register::Invalid();
  Register Base = Register::Invalid();
  Register FillVec = Register::Invalid();
  uint64_t DstOff = 0;
  unsigned StoreStart = 0;

  auto CheckStoreMem128 = [&](IR::Ref Node, Register& OutAddr, Register& OutVal, uint64_t& OutOff) noexcept -> bool {
    const auto* H = IR.GetOp<IR::IROp_Header>(Node);
    if (H->Size != IR::OpSize::i128Bit) {
      return false;
    }
    auto CheckTyped = [&](const auto* St) noexcept -> bool {
      if (!St || St->Class != IR::RegClass::FPR || St->OffsetScale != 1) {
        return false;
      }
      OutAddr = Operand(St->Addr);
      OutVal = Operand(St->Value);
      return TryConst64(St->Offset, OutOff);
    };
    if (H->Op == IR::OP_STOREMEM) {
      return CheckTyped(IR.GetOp<IR::IROp_StoreMem>(Node));
    }
    if (H->Op == IR::OP_WASMSTOREMEM) {
      return CheckTyped(IR.GetOp<IR::IROp_WasmStoreMem>(Node));
    }
    return false;
  };

  if (IsZeroLoop) {
    const auto* AndH = IR.GetOp<IR::IROp_Header>(Ops[0]);
    const auto* VecH = IR.GetOp<IR::IROp_Header>(Ops[1]);
    if (AndH->Op != IR::OP_AND || AndH->Size != IR::OpSize::i64Bit ||
        VecH->Op != IR::OP_VECTORIMM || VecH->Size != IR::OpSize::i128Bit) {
      return;
    }
    const auto* AndOp = IR.GetOp<IR::IROp_And>(Ops[0]);
    Base = Register(Ops[0]);
    uint64_t Mask = 0;
    if (TryConst64(AndOp->Src2, Mask) && Mask == ~63ULL) {
      Dst = Operand(AndOp->Src1);
    } else if (TryConst64(AndOp->Src1, Mask) && Mask == ~63ULL) {
      Dst = Operand(AndOp->Src2);
    }
    if (!IsGPR(Base) || !IsGPR(Dst) || Base == Dst) {
      return;
    }
    const auto* VecOp = IR.GetOp<IR::IROp_VectorImm>(Ops[1]);
    FillVec = Register(Ops[1]);
    if (!IsFPR(FillVec) || VecOp->Immediate != 0) {
      return;
    }
    StoreStart = 2;
  } else {
    if (!CheckStoreMem128(Ops[0], Dst, FillVec, DstOff) || !IsGPR(Dst) || !IsFPR(FillVec) || DstOff > 4032) {
      return;
    }
    Base = Dst;
    StoreStart = 0;
  }

  for (unsigned I = 0; I < 4; ++I) {
    Register StAddr = Register::Invalid();
    Register StVal = Register::Invalid();
    uint64_t Off = 0;
    if (!CheckStoreMem128(Ops[StoreStart + I], StAddr, StVal, Off) ||
        StAddr != Base || StVal != FillVec || Off != DstOff + I * 16ULL) {
      return;
    }
  }

  const unsigned TailBase = StoreStart + 4;
  const auto* AddH = IR.GetOp<IR::IROp_Header>(Ops[TailBase]);
  const auto* SubH = IR.GetOp<IR::IROp_Header>(Ops[TailBase + 1]);
  const auto* BranchH = IR.GetOp<IR::IROp_Header>(Ops[TailBase + 2]);
  if (AddH->Op != IR::OP_ADD || AddH->Size != IR::OpSize::i64Bit ||
      SubH->Op != IR::OP_SUBWITHFLAGS || SubH->Size != IR::OpSize::i64Bit ||
      BranchH->Op != IR::OP_CONDJUMP) {
    return;
  }
  const auto* AddOp = IR.GetOp<IR::IROp_Add>(Ops[TailBase]);
  uint64_t AddC = 0;
  if (Register(Ops[TailBase]) != Dst ||
      !((Operand(AddOp->Src1) == Dst && TryConst64(AddOp->Src2, AddC) && AddC == 64) ||
        (Operand(AddOp->Src2) == Dst && TryConst64(AddOp->Src1, AddC) && AddC == 64))) {
    return;
  }
  const auto* SubOp = IR.GetOp<IR::IROp_SubWithFlags>(Ops[TailBase + 1]);
  const Register Len {Ops[TailBase + 1]};
  uint64_t SubC = 0;
  if (!IsGPR(Len) || Len == Dst || Len == Base || Operand(SubOp->Src1) != Len ||
      !TryConst64(SubOp->Src2, SubC) || SubC != 64) {
    return;
  }
  const auto* Branch = IR.GetOp<IR::IROp_CondJump>(Ops[TailBase + 2]);
  if (!Branch->FromNZCV || Branch->Cond != IR::CondClass::UGT ||
      Branch->TrueBlock.ID().Value != IR.WrapNode(Block).ID().Value) {
    return;
  }

  auto& Function = Context.Function;
  const uint32_t DstLocal = LocalForRegister(Dst);
  const uint32_t LenLocal = LocalForRegister(Len);

  // Guard: Len > 128 && Len < 256 MiB; leave final 65..128 bytes for normal loop + exact NZCV.
  Function.LocalGet(LenLocal);
  Function.I64Const(128);
  Function.I64GtU();
  Function.LocalGet(LenLocal);
  Function.I64Const(0x10000000ULL);
  Function.I64LtU();
  Function.I32And();
  if (!IsZeroLoop) {
    // Verify FillVec holds 16 identical bytes: Lo == Hi && Lo == (Lo & 0xff) * 0x0101010101010101.
    const uint32_t Lo = LocalForRegister(FillVec);
    const uint32_t Hi = HighLocalForRegister(FillVec);
    Function.LocalGet(Lo);
    Function.LocalGet(Hi);
    Function.I64Eq();
    Function.I32And();
    Function.LocalGet(Lo);
    Function.LocalGet(Lo);
    Function.I64Const(0xFF);
    Function.I64And();
    Function.I64Const(0x0101010101010101LL);
    Function.I64Mul();
    Function.I64Eq();
    Function.I32And();
  }
  Function.If();

  // SkipBytes = ((Len - 1) & ~63) - 64
  Function.LocalGet(LenLocal);
  Function.I64Const(1);
  Function.I64Sub();
  Function.I64Const(static_cast<int64_t>(~63ULL));
  Function.I64And();
  Function.I64Const(64);
  Function.I64Sub();
  Function.LocalSet(WasmScratchLocal0);

  // MemoryBulkSet(DstAddr, ByteVal, SkipBytes, ElemWidth=1, State) -> returns Unfilled bytes.
  Function.LocalGet(DstLocal);
  if (IsZeroLoop) {
    Function.I64Const(static_cast<int64_t>(~63ULL));
    Function.I64And();
    Function.I64Const(0);
  } else {
    if (DstOff != 0) {
      Function.I64Const(static_cast<int64_t>(DstOff));
      Function.I64Add();
    }
    Function.LocalGet(LocalForRegister(FillVec));
    Function.I64Const(0xFF);
    Function.I64And();
  }
  Function.LocalGet(WasmScratchLocal0);
  Function.I32Const(1);
  Function.LocalGet(WasmStateParameter);
  Context.CallImport(*Context.SystemImports->MemoryBulkSet);
  Function.I64Eqz();
  Function.If();

  Function.LocalGet(DstLocal);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Add();
  Function.LocalSet(DstLocal);
  Function.LocalGet(LenLocal);
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Sub();
  Function.LocalSet(LenLocal);

  Function.End(); // End If(Unfilled == 0)
  Function.End(); // End If(Len guard)
}
} // namespace FEXCore::CPU::Wasm64
