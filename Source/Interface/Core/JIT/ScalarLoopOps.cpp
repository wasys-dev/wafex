// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "DualStreamVectorCopy.h"
#include "PureStoreSpanProbe.h"
#include "VectorFillBurst.h"
#include "VectorSearchBurst.h"
#ifdef WAFEX_ENABLE_VEC_ARITH_BURST
#include "VectorArithBurst.h"
#endif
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
        case IR::OP_INVALIDATEFLAGS:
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

  // Pure-store write span probe for initial 64-byte flush of (q0..q3) at [Dst + DstOff .. +64).
  Function.LocalGet(DstLocal);
  Function.I64Const(static_cast<int64_t>(DstOff));
  Function.I64Add();
  Function.LocalSet(WasmMemFastAddrLocal);
  EmitInlinePureStoreSpanProbe(Function, WasmMemFastAddrLocal, WasmMemoryPageSize - 64,
                               WasmMemFastPtrLocal, WasmPageCacheLocal, WasmMemorySeqReadTagLocal);
  Function.LocalGet(WasmMemFastPtrLocal);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.If();

  // Flush initial (q0..q3) to [Dst + DstOff .. +64).
  for (unsigned I = 0; I < 4; ++I) {
    Function.LocalGet(WasmMemFastPtrLocal);
    Function.LocalGet(LocalForRegister(Q[I]));
    Require(Function.V128Store(I * 16, 3), "Wasm64 arm64-copy flush q");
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
    Require(Function.V128Load(I * 16, 3), "Wasm64 arm64-copy reload q");
    Function.LocalSet(LocalForRegister(Q[I]));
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
    const uint32_t VecLocal = LocalForRegister(FillVec);
    Function.LocalGet(VecLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract fill vector low lane");
    Function.LocalTee(WasmScratchLocal0);
    Function.LocalGet(VecLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract fill vector high lane");
    Function.I64Eq();
    Function.I32And();
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal0);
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
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract fill byte lane");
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

// Z2 W337/W338: Match contiguous 2..4-load + 2..4-store 16B vector-copy self-loops
// across ALL 3 real x86-64 loop shapes:
//   Shape A (countdown): add src, Stride; add dst, Stride; sub/subwithflags cnt, Stride; jnz self
//   Shape B (indexed, oversight/20261227-isa/fixed.S::ssecopy):
//     movdqa [src+idx+{0..}], xmm; movdqa xmm, [dst+idx+{0..}];
//     add idx32/idx64, Stride; cmp idx32/idx64, Limit; jne self
//   Shape C (pointer-compare, canonical glibc SSE2 movdqa):
//     add src, Stride; add dst, Stride; cmp src/dst, EndReg; jne/jb self
// Emits a multi-page, zero-per-iter-check burst prefix using independent
// ProbeReadSpan (src read) and ProbeWriteSpan (dst RW, rejects RO & SMC/code pages).
// Always leaves >= 1 iteration for the normal self-loop body so exit RFLAGS,
// exact RIP, cross-page tails, #GP-before-#PF, and partial store commits remain
// 100% semantically identical to sequential MOVDQA execution.
namespace {
inline bool IsBurstGPR(Register Reg) noexcept {
  return (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < 16) ||
         (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount);
}
inline bool IsBurstFPR(Register Reg) noexcept {
  return Reg.AsRegClass() == IR::RegClass::FPR || Reg.AsRegClass() == IR::RegClass::FPRFixed;
}
inline bool TryBurstConst64(const IR::IRListView& IR, IR::OrderedNodeWrapper W, uint64_t& Out) noexcept {
  if (W.IsInvalid()) { Out = 0; return true; }
  if (W.IsImmediate()) { return false; }
  const auto* H = IR.GetOp<IR::IROp_Header>(W);
  if (H->Op == IR::OP_INLINECONSTANT) { Out = IR.GetOp<IR::IROp_InlineConstant>(W)->Constant; return true; }
  if (H->Op == IR::OP_CONSTANT) { Out = IR.GetOp<IR::IROp_Constant>(W)->Constant; return true; }
  return false;
}
template <size_t Cap>
struct BurstAddrTracker {
  struct AddrExpr {
    bool Valid {false};
    Register Dst {Register::Invalid()};
    Register Base {Register::Invalid()};
    Register Index {Register::Invalid()};
    uint64_t Off {0};
  };
  std::array<AddrExpr, Cap> Exprs {};
  uint32_t ExprCount {0};

  const AddrExpr* Lookup(Register Reg) const noexcept {
    for (uint32_t I = 0; I < ExprCount; ++I) {
      if (Exprs[I].Valid && Exprs[I].Dst == Reg) { return &Exprs[I]; }
    }
    return nullptr;
  }
  void Invalidate(Register Clobbered) noexcept {
    for (uint32_t I = 0; I < ExprCount; ++I) {
      if (Exprs[I].Valid && (Exprs[I].Dst == Clobbered || Exprs[I].Base == Clobbered || Exprs[I].Index == Clobbered)) {
        Exprs[I].Valid = false;
      }
    }
  }
  bool Set(Register Dst, Register Base, Register Idx, uint64_t Off) noexcept {
    Invalidate(Dst);
    for (uint32_t I = 0; I < ExprCount; ++I) {
      if (!Exprs[I].Valid) { Exprs[I] = {true, Dst, Base, Idx, Off}; return true; }
    }
    if (ExprCount < Cap) { Exprs[ExprCount++] = {true, Dst, Base, Idx, Off}; return true; }
    return false;
  }
  bool Resolve(Register Reg, Register ExtraIdx, uint64_t ExtraOff,
               Register& OutBase, Register& OutIdx, uint64_t& OutOff) const noexcept {
    if (const AddrExpr* E = Lookup(Reg)) {
      if (ExtraIdx.AsRegClass() != IR::RegClass::Invalid && E->Index.AsRegClass() != IR::RegClass::Invalid) {
        return false;
      }
      OutBase = E->Base;
      OutIdx = (E->Index.AsRegClass() != IR::RegClass::Invalid) ? E->Index : ExtraIdx;
      OutOff = E->Off + ExtraOff;
      return true;
    }
    OutBase = Reg;
    OutIdx = ExtraIdx;
    OutOff = ExtraOff;
    return true;
  }
};
template <typename WasmBuilder>
inline void EmitBurstDivStride(WasmBuilder& Fn, uint32_t StrideBytes, uint32_t StrideShift) {
  if (StrideShift != 0U) { Fn.I64Const(static_cast<int64_t>(StrideShift)); Fn.I64ShrU(); }
  else { Fn.I64Const(static_cast<int64_t>(StrideBytes)); Fn.I64DivU(); }
}
template <typename WasmBuilder>
inline void EmitBurstMulStride(WasmBuilder& Fn, uint32_t StrideBytes, uint32_t StrideShift) {
  if (StrideShift != 0U) { Fn.I64Const(static_cast<int64_t>(StrideShift)); Fn.I64Shl(); }
  else { Fn.I64Const(static_cast<int64_t>(StrideBytes)); Fn.I64Mul(); }
}
template <typename WasmBuilder>
inline void EmitBurstMinInto(WasmBuilder& Fn, uint32_t DstL, uint32_t OtherL) {
  Fn.LocalGet(DstL); Fn.LocalGet(OtherL);
  Fn.LocalGet(DstL); Fn.LocalGet(OtherL);
  Fn.I64LtU(); Fn.Select(); Fn.LocalSet(DstL);
}
} // namespace

void EmitDualStreamVectorCopyLoopPrefix(LoweringContext& Context, IR::Ref Block) {
  if (!Context.SystemImports || !Context.FastMem || !Context.HasHoistedPageCache ||
      !Context.HasLocalBudget || Context.GuestAddressSize != IR::OpSize::i64Bit) {
    return;
  }
  const uint32_t InsnsPerIter = Context.CurrentBlockGuestInsns;
  if (InsnsPerIter == 0U) {
    return;
  }

  auto& IR = Context.IR;
  auto IsGPR = IsBurstGPR;
  auto IsFPR = IsBurstFPR;
  auto TryConst64 = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept { return TryBurstConst64(IR, W, Out); };
  BurstAddrTracker<24> Tracker;
  auto LookupExpr = [&](Register Reg) noexcept { return Tracker.Lookup(Reg); };
  auto InvalidateExpr = [&](Register Clobbered) noexcept { Tracker.Invalidate(Clobbered); };
  auto SetExpr = [&](Register Dst, Register Base, Register Idx, uint64_t Off) noexcept { return Tracker.Set(Dst, Base, Idx, Off); };
  auto ResolveAddr = [&](Register Reg, Register ExtraIdx, uint64_t ExtraOff,
                         Register& OutBase, Register& OutIdx, uint64_t& OutOff) noexcept { return Tracker.Resolve(Reg, ExtraIdx, ExtraOff, OutBase, OutIdx, OutOff); };

  struct MemItem {
    Register Base {Register::Invalid()};
    Register Index {Register::Invalid()};
    Register Xmm {Register::Invalid()};
    int64_t Off {0};
  };
  std::array<MemItem, kDualStreamMaxOps> Loads {};
  std::array<MemItem, kDualStreamMaxOps> Stores {};
  uint32_t NumLoads = 0;
  uint32_t NumStores = 0;

  struct RegisterCopy {
    Register Dst {Register::Invalid()};
    Register Src {Register::Invalid()};
  };
  std::array<RegisterCopy, 16> Copies {};
  uint32_t CopyCount = 0;

  struct AlignEntry {
    Register Base {Register::Invalid()};
    Register Index {Register::Invalid()};
    int64_t Off {0};
    uint32_t Mask {0};
  };
  std::array<AlignEntry, 8> AlignEntries {};
  uint32_t AlignCount = 0;

  struct AddUpdate {
    Register Out {Register::Invalid()};
    Register Src {Register::Invalid()};
    Register StrideReg {Register::Invalid()};
    int64_t SignedStep {0};   // +Stride or -Stride when !HasStrideReg; sign (+1/-1) when HasStrideReg
    bool HasStrideReg {false};
    IR::OpSize Size {IR::OpSize::i64Bit};
    uint32_t LoadCountAt {0};
    uint32_t StoreCountAt {0};
  };
  std::array<AddUpdate, 4> AddUpdates {};
  uint32_t AddUpdateCount = 0;

  struct PendingSubUpdate {
    bool Active {false};
    Register Base {Register::Invalid()};
    Register Out {Register::Invalid()};
    int64_t SignedStep {0};
    uint32_t LoadCountAt {0};
    uint32_t StoreCountAt {0};
  };
  PendingSubUpdate PendingPtrSub {};

  Register SubOut {Register::Invalid()};
  Register SubSrc1 {Register::Invalid()};
  Register SubSrc2Reg {Register::Invalid()};
  Register SubAssignedReg {Register::Invalid()};
  uint64_t SubImm {0};
  bool SubHasImm {false};
  bool SubIsCmpOnly {false};
  IR::OpSize SubSize {IR::OpSize::i64Bit};
  bool SawSub = false;
  IR::CondClass JumpCond {};
  bool SawCondJump = false;
  Register AfXorDst {Register::Invalid()};
  Register AfXorSrc1 {Register::Invalid()};
  Register AfXorSrc2 {Register::Invalid()};
  uint64_t AfXorImm {0};
  bool AfXorHasImm {false};
  bool AfXorSeen {false};
  bool AfXorConsumedByStoreAF {false};
  IR::OpSize AfXorSize {IR::OpSize::i64Bit};
  uint32_t CarryInvertCount = 0;

  for (auto [Node, Op] : IR.GetCode(Block)) {
    // Z2 W341: OP_ENDBLOCK (and trailing metadata) ALWAYS follows OP_CONDJUMP.
    // Check `SawCondJump` only on non-metadata ops below so a matched block
    // never aborts on its own OP_ENDBLOCK!
    switch (Op->Op) {
    case IR::OP_BEGINBLOCK:
    case IR::OP_ENDBLOCK:
    case IR::OP_GUESTOPCODE:
    case IR::OP_INVALIDATEFLAGS:
    case IR::OP_INLINECONSTANT:
    case IR::OP_CONSTANT:
    case IR::OP_LOADREGISTER:
    case IR::OP_STOREPF:
    case IR::OP_PREFETCH:
      continue;
    case IR::OP_STOREAF: {
      if (SawCondJump) {
        return;
      }
      if (AfXorSeen && !AfXorConsumedByStoreAF) {
        const auto* SAF = IR.GetOp<IR::IROp_StoreAF>(Node);
        if (SAF && Operand(SAF->Value) == AfXorDst) {
          AfXorConsumedByStoreAF = true;
        }
      }
      continue;
    }
    case IR::OP_CARRYINVERT: {
      if (SawCondJump) {
        return;
      }
      if (SawSub) {
        ++CarryInvertCount;
      }
      continue;
    }
    case IR::OP_STOREREGISTER: {
      // Z2 W341: Capture `OP_SUBWITHFLAGS -> GuestPFRegister` followed by
      // `OP_STOREREGISTER(rcx, GuestPFRegister)` (exact countdown lowering,
      // cf. IRCompiler.cpp:5966 & W340 countdown 00037d).
      const auto* SR = IR.GetOp<IR::IROp_StoreRegister>(Node);
      const Register Dst(Node);
      const Register Src = SR ? Operand(SR->Value) : Register::Invalid();
      if (PendingPtrSub.Active && !SawCondJump) {
        const bool SrcIsSubOut =
          (Src == PendingPtrSub.Out) ||
          (Src.AsRegClass() == IR::RegClass::GPRFixed && Src.Reg == GuestPFRegister &&
           PendingPtrSub.Out.AsRegClass() == IR::RegClass::GPRFixed && PendingPtrSub.Out.Reg == GuestPFRegister);
        if (Dst == PendingPtrSub.Base && SrcIsSubOut && AddUpdateCount < AddUpdates.size()) {
          InvalidateExpr(Dst);
          AddUpdates[AddUpdateCount++] = {Dst, Dst, Register::Invalid(), PendingPtrSub.SignedStep,
                                          false, IR::OpSize::i64Bit, PendingPtrSub.LoadCountAt,
                                          PendingPtrSub.StoreCountAt};
          PendingPtrSub.Active = false;
        }
        continue;
      }
      if (SawSub && !SawCondJump && !SubIsCmpOnly && SubHasImm) {
        const bool SrcIsSubOut =
          (Src == SubOut) ||
          (Src.AsRegClass() == IR::RegClass::GPRFixed && Src.Reg == GuestPFRegister &&
           SubOut.AsRegClass() == IR::RegClass::GPRFixed && SubOut.Reg == GuestPFRegister);
        if (Dst == SubSrc1 && SrcIsSubOut) {
          SubAssignedReg = Dst;
        }
      }
      continue;
    }
    case IR::OP_WASMCHECKALIGNMENT: {
      if (SawCondJump) {
        return;
      }
      const auto* Al = IR.GetOp<IR::IROp_WasmCheckAlignment>(Node);
      if (!Al || Al->Alignment == 0 || Al->Alignment > 16 || (Al->Alignment & (Al->Alignment - 1U)) != 0) {
        return;
      }
      const Register AR = Operand(Al->Addr);
      if (!IsGPR(AR)) {
        return;
      }
      Register Base = Register::Invalid();
      Register Idx = Register::Invalid();
      uint64_t Off = 0;
      if (!ResolveAddr(AR, Register::Invalid(), 0, Base, Idx, Off)) {
        return;
      }
      bool Seen = false;
      const uint32_t Mask = Al->Alignment - 1U;
      const int64_t SOff = static_cast<int64_t>(Off);
      for (uint32_t I = 0; I < AlignCount; ++I) {
        if (AlignEntries[I].Base == Base && AlignEntries[I].Index == Idx &&
            ((static_cast<uint64_t>(AlignEntries[I].Off - SOff)) & Mask) == 0ULL) {
          AlignEntries[I].Mask = std::max(AlignEntries[I].Mask, Mask);
          Seen = true;
          break;
        }
      }
      if (!Seen) {
        if (AlignCount == AlignEntries.size()) {
          return;
        }
        AlignEntries[AlignCount++] = {Base, Idx, SOff, Mask};
      }
      continue;
    }
    case IR::OP_COPY: {
      if (SawCondJump) {
        return;
      }
      const Register Dst(Node);
      const auto* Cp = IR.GetOp<IR::IROp_Copy>(Node);
      if (!Cp) {
        return;
      }
      const Register Src = Operand(Cp->Source);
      // Z2 W351: Flush `OP_SUBWITHFLAGS -> PF` pointer update (`sub rsi, -0x40` / `sub rdi, 0x30`)
      // and allow the adjacent `OP_COPY(GuestAFRegister, Base)` AF operand snapshot.
      if (PendingPtrSub.Active) {
        if (Dst.AsRegClass() == IR::RegClass::GPRFixed && Dst.Reg == GuestAFRegister &&
            Src == PendingPtrSub.Base) {
          continue;
        }
        const bool SrcIsSubOut =
          (Src == PendingPtrSub.Out) ||
          (Src.AsRegClass() == IR::RegClass::GPRFixed && Src.Reg == GuestPFRegister &&
           PendingPtrSub.Out.AsRegClass() == IR::RegClass::GPRFixed && PendingPtrSub.Out.Reg == GuestPFRegister);
        if (Dst == PendingPtrSub.Base && SrcIsSubOut && AddUpdateCount < AddUpdates.size()) {
          InvalidateExpr(Dst);
          AddUpdates[AddUpdateCount++] = {Dst, Dst, Register::Invalid(), PendingPtrSub.SignedStep,
                                          false, IR::OpSize::i64Bit, PendingPtrSub.LoadCountAt,
                                          PendingPtrSub.StoreCountAt};
          PendingPtrSub.Active = false;
          continue;
        }
      }
      // Z2 W341: Allow GPR `OP_COPY(rcx, SubOut/PF)` after `OP_SUBWITHFLAGS`.
      if (SawSub && !SubIsCmpOnly && SubHasImm && IsGPR(Dst) && Dst == SubSrc1 &&
          ((Src == SubOut) ||
           (Src.AsRegClass() == IR::RegClass::GPRFixed && Src.Reg == GuestPFRegister &&
            SubOut.AsRegClass() == IR::RegClass::GPRFixed && SubOut.Reg == GuestPFRegister))) {
        SubAssignedReg = Dst;
        continue;
      }
      if (!IsFPR(Dst) || CopyCount == Copies.size()) {
        return;
      }
      Copies[CopyCount++] = {Dst, Src};
      continue;
    }
    case IR::OP_BFE: {
      if (SawCondJump) {
        return;
      }
      const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(Node);
      const Register Out(Node);
      if (Bfe && IsGPR(Out) && Operand(Bfe->Src) == Out && Bfe->lsb == 0 && Bfe->Width == 32) {
        continue;
      }
      return;
    }
    case IR::OP_LOADMEM:
    case IR::OP_WASMLOADMEM: {
      if (SawCondJump || Op->Size != IR::OpSize::i128Bit || NumLoads >= kDualStreamMaxOps || NumStores > 0) {
        return;
      }
      const auto* Ld = (Op->Op == IR::OP_LOADMEM) ? IR.GetOp<IR::IROp_LoadMem>(Node) : nullptr;
      const auto* WLd = (Op->Op == IR::OP_WASMLOADMEM) ? IR.GetOp<IR::IROp_WasmLoadMem>(Node) : nullptr;
      const IR::RegClass Cls = Ld ? Ld->Class : WLd->Class;
      const uint8_t Scale = Ld ? Ld->OffsetScale : WLd->OffsetScale;
      const IR::OrderedNodeWrapper AddrW = Ld ? Ld->Addr : WLd->Addr;
      const IR::OrderedNodeWrapper OffW = Ld ? Ld->Offset : WLd->Offset;
      if (Cls != IR::RegClass::FPR || (!OffW.IsInvalid() && Scale != 1)) {
        return;
      }
      uint64_t Off = 0;
      Register ExtraIdx = Register::Invalid();
      if (!TryConst64(OffW, Off)) {
        ExtraIdx = Operand(OffW);
        if (!IsGPR(ExtraIdx)) {
          return;
        }
      }
      const Register AddrR = Operand(AddrW);
      const Register DstXmm(Node);
      if (!IsGPR(AddrR) || !IsFPR(DstXmm)) {
        return;
      }
      Register Base = Register::Invalid();
      Register Idx = Register::Invalid();
      uint64_t ResolvedOff = 0;
      if (!ResolveAddr(AddrR, ExtraIdx, Off, Base, Idx, ResolvedOff)) {
        return;
      }
      Loads[NumLoads++] = {Base, Idx, DstXmm, static_cast<int64_t>(ResolvedOff)};
      continue;
    }
    case IR::OP_VSTORENONTEMPORAL: {
      // Z2 W351: Real glibc SSSE3/SSE2 large memcpy uses `movntps`/`movntdq`
      // (`OP_VSTORENONTEMPORAL`, always i128Bit, signed int8_t Offset, ALWAYS
      // requires strict 16B alignment #GP-before-#PF per VectorNonTemporalOps.cpp:71).
      if (SawCondJump || Op->Size != IR::OpSize::i128Bit || NumLoads < 2 || NumStores >= NumLoads || SawSub) {
        return;
      }
      const auto* NT = IR.GetOp<IR::IROp_VStoreNonTemporal>(Node);
      if (!NT) {
        return;
      }
      const Register AddrR = Operand(NT->Addr);
      const Register ValXmm = Operand(NT->Value);
      if (!IsGPR(AddrR) || !IsFPR(ValXmm)) {
        return;
      }
      Register Base = Register::Invalid();
      Register Idx = Register::Invalid();
      uint64_t ResolvedOff = 0;
      if (!ResolveAddr(AddrR, Register::Invalid(), static_cast<uint64_t>(static_cast<int64_t>(NT->Offset)),
                       Base, Idx, ResolvedOff)) {
        return;
      }
      const int64_t SOff = static_cast<int64_t>(ResolvedOff);
      // Record implicit strict 16B alignment check (#GP before #PF).
      bool Seen = false;
      for (uint32_t I = 0; I < AlignCount; ++I) {
        if (AlignEntries[I].Base == Base && AlignEntries[I].Index == Idx &&
            ((static_cast<uint64_t>(AlignEntries[I].Off - SOff)) & 15ULL) == 0ULL) {
          AlignEntries[I].Mask = 15U;
          Seen = true;
          break;
        }
      }
      if (!Seen) {
        if (AlignCount == AlignEntries.size()) {
          return;
        }
        AlignEntries[AlignCount++] = {Base, Idx, SOff, 15U};
      }
      Stores[NumStores++] = {Base, Idx, ValXmm, SOff};
      continue;
    }
    case IR::OP_STOREMEM: {
      if (SawCondJump || Op->Size != IR::OpSize::i128Bit || NumLoads < 2 || NumStores >= NumLoads || SawSub) {
        return;
      }
      const auto* St = IR.GetOp<IR::IROp_StoreMem>(Node);
      if (!St || St->Class != IR::RegClass::FPR || (!St->Offset.IsInvalid() && St->OffsetScale != 1)) {
        return;
      }
      uint64_t Off = 0;
      Register ExtraIdx = Register::Invalid();
      if (!TryConst64(St->Offset, Off)) {
        ExtraIdx = Operand(St->Offset);
        if (!IsGPR(ExtraIdx)) {
          return;
        }
      }
      const Register AddrR = Operand(St->Addr);
      const Register ValXmm = Operand(St->Value);
      if (!IsGPR(AddrR) || !IsFPR(ValXmm)) {
        return;
      }
      Register Base = Register::Invalid();
      Register Idx = Register::Invalid();
      uint64_t ResolvedOff = 0;
      if (!ResolveAddr(AddrR, ExtraIdx, Off, Base, Idx, ResolvedOff)) {
        return;
      }
      Stores[NumStores++] = {Base, Idx, ValXmm, static_cast<int64_t>(ResolvedOff)};
      continue;
    }
    case IR::OP_ADD: {
      if (SawCondJump || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit)) {
        return;
      }
      const auto* Add = IR.GetOp<IR::IROp_Add>(Node);
      const Register Out(Node);
      if (!IsGPR(Out)) {
        return;
      }
      uint64_t Imm = 0;
      Register R1 = Operand(Add->Src1);
      Register R2 = Operand(Add->Src2);
      auto HandleRegPlusImm = [&](Register BaseR, uint64_t C) noexcept -> bool {
        if (Out == BaseR && LookupExpr(Out) == nullptr) {
          if (NumLoads < 2 || AddUpdateCount == AddUpdates.size()) {
            return false;
          }
          InvalidateExpr(Out);
          AddUpdates[AddUpdateCount++] = {Out, BaseR, Register::Invalid(), static_cast<int64_t>(C),
                                          false, Op->Size, NumLoads, NumStores};
          return true;
        }
        if (Op->Size != IR::OpSize::i64Bit) {
          return false;
        }
        Register Base = Register::Invalid();
        Register Idx = Register::Invalid();
        uint64_t ResolvedOff = 0;
        if (!ResolveAddr(BaseR, Register::Invalid(), C, Base, Idx, ResolvedOff)) {
          return false;
        }
        return SetExpr(Out, Base, Idx, ResolvedOff);
      };
      if (TryConst64(Add->Src2, Imm) && IsGPR(R1)) {
        if (!HandleRegPlusImm(R1, Imm)) {
          return;
        }
      } else if (TryConst64(Add->Src1, Imm) && IsGPR(R2)) {
        if (!HandleRegPlusImm(R2, Imm)) {
          return;
        }
      } else if (Op->Size == IR::OpSize::i64Bit && IsGPR(R1) && IsGPR(R2)) {
        // Z2 W351: Loop-invariant GPR stride pointer update (`add rdi, rdx; add rsi, rdx`).
        // Guarded at burst entry by `if (StrideReg != StrideBytes) br $done`.
        const bool IsSelfUpdateR1 = (Out == R1 && LookupExpr(Out) == nullptr && NumLoads >= 2 && NumStores == NumLoads);
        const bool IsSelfUpdateR2 = (Out == R2 && LookupExpr(Out) == nullptr && NumLoads >= 2 && NumStores == NumLoads);
        if ((IsSelfUpdateR1 || IsSelfUpdateR2) && R1 != R2 && AddUpdateCount < AddUpdates.size()) {
          const Register StrideR = IsSelfUpdateR1 ? R2 : R1;
          InvalidateExpr(Out);
          AddUpdates[AddUpdateCount++] = {Out, Out, StrideR, 1, true, Op->Size, NumLoads, NumStores};
          continue;
        }
        // Indexed address temp: supports both `rsi + rcx` AND `(rsi + 16) + rcx`.
        const auto* E1 = LookupExpr(R1);
        const auto* E2 = LookupExpr(R2);
        if (E1 && !E2 && E1->Index.AsRegClass() == IR::RegClass::Invalid) {
          if (!SetExpr(Out, E1->Base, R2, E1->Off)) {
            return;
          }
        } else if (E2 && !E1 && E2->Index.AsRegClass() == IR::RegClass::Invalid) {
          if (!SetExpr(Out, E2->Base, R1, E2->Off)) {
            return;
          }
        } else if (!E1 && !E2) {
          if (!SetExpr(Out, R1, R2, 0)) {
            return;
          }
        } else {
          return;
        }
      } else {
        return;
      }
      continue;
    }
    case IR::OP_XOR: {
      // Z2 W345: Allow x86_64 AF helper `OP_XOR(src, end)` emitted by
      // `cmp rsi, rdx` in glibc SSE2 Shape C loops (cf. EmitPtrSumLoopPrefix
      // & IRCompiler.cpp:6355). Strictly bound to one AF helper immediately
      // before OP_SUBNZCV/OP_SUBWITHFLAGS/OP_SUB, writing GuestAFRegister or
      // a temp GPR consumed by OP_STOREAF, with matching operands verified below.
      if (SawCondJump || SawSub || AfXorSeen || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit) ||
          NumLoads < 2 || NumStores != NumLoads) {
        return;
      }
      const auto* XorOp = IR.GetOp<IR::IROp_Xor>(Node);
      const Register Out(Node);
      const bool DstIsAF = (Out.AsRegClass() == IR::RegClass::GPRFixed && Out.Reg == GuestAFRegister);
      if (!XorOp || (!DstIsAF && !IsGPR(Out))) {
        return;
      }
      const Register S1 = Operand(XorOp->Src1);
      if (!IsGPR(S1)) {
        return;
      }
      uint64_t Imm = 0;
      if (TryConst64(XorOp->Src2, Imm)) {
        AfXorImm = Imm;
        AfXorHasImm = true;
      } else {
        const Register S2 = Operand(XorOp->Src2);
        if (!IsGPR(S2)) {
          return;
        }
        AfXorSrc2 = S2;
        AfXorHasImm = false;
      }
      InvalidateExpr(Out);
      AfXorDst = Out;
      AfXorSrc1 = S1;
      AfXorSize = Op->Size;
      AfXorSeen = true;
      AfXorConsumedByStoreAF = DstIsAF;
      continue;
    }
    case IR::OP_SUBNZCV:
    case IR::OP_SUBWITHFLAGS:
    case IR::OP_SUB: {
      if (SawCondJump || SawSub || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit) ||
          NumLoads < 2) {
        return;
      }
      const Register Out(Node);
      const IR::OrderedNodeWrapper S1W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src1
        : ((Op->Op == IR::OP_SUBWITHFLAGS)
             ? IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src1
             : IR.GetOp<IR::IROp_Sub>(Node)->Src1);
      const IR::OrderedNodeWrapper S2W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src2
        : ((Op->Op == IR::OP_SUBWITHFLAGS)
             ? IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src2
             : IR.GetOp<IR::IROp_Sub>(Node)->Src2);
      const Register S1 = Operand(S1W);
      if (!IsGPR(S1)) {
        return;
      }
      uint64_t Imm = 0;
      const bool HasImm = TryConst64(S2W, Imm);
      const Register S2Reg = HasImm ? Register::Invalid() : Operand(S2W);
      if (!HasImm && !IsGPR(S2Reg)) {
        return;
      }
      // Z2 W351: Handle real glibc pointer updates encoded as `sub reg, -Stride`
      // (forward +Stride, e.g. SSE2 memcpy 0xba850) or `sub reg, +Stride`
      // (backward -Stride, e.g. SSSE3 memmove 0x1a4f40), including both direct
      // `Out == S1` AND `OP_SUBWITHFLAGS -> PF` followed by `StoreRegister/Copy`
      // AND interleaved SrcReg updates emitted between loads and stores!
      if (PendingPtrSub.Active) {
        return;
      }
      const bool IsKnownMemBase =
        (S1 == Loads[0].Base) || (NumStores > 0 && S1 == Stores[0].Base);
      if (Op->Op != IR::OP_SUBNZCV && Op->Size == IR::OpSize::i64Bit &&
          IsKnownMemBase && LookupExpr(S1) == nullptr && AddUpdateCount < AddUpdates.size()) {
        if (Out == S1) {
          if (HasImm) {
            InvalidateExpr(Out);
            AddUpdates[AddUpdateCount++] = {Out, S1, Register::Invalid(), -static_cast<int64_t>(Imm),
                                            false, Op->Size, NumLoads, NumStores};
            CarryInvertCount = 0;
            continue;
          }
          if (S2Reg != S1 && NumStores == NumLoads) {
            InvalidateExpr(Out);
            AddUpdates[AddUpdateCount++] = {Out, S1, S2Reg, -1, true, Op->Size, NumLoads, NumStores};
            CarryInvertCount = 0;
            continue;
          }
        } else if (Op->Op == IR::OP_SUBWITHFLAGS && HasImm) {
          PendingPtrSub = {true, S1, Out, -static_cast<int64_t>(Imm), NumLoads, NumStores};
          CarryInvertCount = 0;
          continue;
        }
      }
      if (NumStores != NumLoads) {
        return;
      }
      if (HasImm) {
        SubImm = Imm;
        SubHasImm = true;
      } else {
        SubSrc2Reg = S2Reg;
        SubHasImm = false;
      }
      SubOut = Out;
      SubSrc1 = S1;
      SubSize = Op->Size;
      SubIsCmpOnly = (Op->Op == IR::OP_SUBNZCV);
      if (!SubIsCmpOnly && Out == S1) {
        SubAssignedReg = S1;
      }
      SawSub = true;
      CarryInvertCount = 0;
      continue;
    }
    case IR::OP_CONDJUMP: {
      if (SawCondJump || !SawSub || NumLoads < 2 || NumStores != NumLoads) {
        return;
      }
      const auto* Branch = IR.GetOp<IR::IROp_CondJump>(Node);
      if (!Branch || !Branch->FromNZCV) {
        return;
      }
      IR::CondClass EffCond = Branch->Cond;
      if ((CarryInvertCount & 1U) != 0U) {
        if (EffCond == IR::CondClass::ULT) {
          EffCond = IR::CondClass::UGE;
        } else if (EffCond == IR::CondClass::UGE) {
          EffCond = IR::CondClass::ULT;
        }
      }
      const auto SelfID = IR.WrapNode(Block).ID().Value;
      if (Branch->TrueBlock.ID().Value == SelfID &&
          (EffCond == IR::CondClass::NEQ || EffCond == IR::CondClass::ULT || EffCond == IR::CondClass::UGT)) {
        JumpCond = EffCond;
        SawCondJump = true;
        continue;
      }
      if (Branch->FalseBlock.ID().Value == SelfID &&
          (EffCond == IR::CondClass::EQ || EffCond == IR::CondClass::UGE || EffCond == IR::CondClass::ULE)) {
        JumpCond = (EffCond == IR::CondClass::EQ)
          ? IR::CondClass::NEQ
          : ((EffCond == IR::CondClass::UGE) ? IR::CondClass::ULT : IR::CondClass::UGT);
        SawCondJump = true;
        continue;
      }
      return;
    }
    default:
      return;
    }
  }

  if (!SawCondJump || PendingPtrSub.Active || NumLoads < 2 || NumLoads > kDualStreamMaxOps || NumStores != NumLoads) {
    return;
  }
  const uint32_t StrideBytes = NumLoads * kDualStreamVecWidth;
  const Register SrcReg = Loads[0].Base;
  const Register DstReg = Stores[0].Base;
  const Register SrcIdx = Loads[0].Index;
  const Register DstIdx = Stores[0].Index;
  if (!IsGPR(SrcReg) || !IsGPR(DstReg) || SrcReg == DstReg) {
    return;
  }
  if (AfXorSeen) {
    const bool DstIsAF = (AfXorDst.AsRegClass() == IR::RegClass::GPRFixed && AfXorDst.Reg == GuestAFRegister);
    if (!AfXorConsumedByStoreAF || AfXorSize != SubSize || AfXorHasImm != SubHasImm) {
      return;
    }
    if (!DstIsAF &&
        (AfXorDst == SrcReg || AfXorDst == DstReg || AfXorDst == SrcIdx || AfXorDst == DstIdx ||
         AfXorDst == SubSrc1 || (!SubHasImm && AfXorDst == SubSrc2Reg))) {
      return;
    }
    if (AfXorHasImm) {
      if (AfXorSrc1 != SubSrc1 || AfXorImm != SubImm) {
        return;
      }
    } else {
      const bool SameOrder = (AfXorSrc1 == SubSrc1 && AfXorSrc2 == SubSrc2Reg);
      const bool SwapOrder = (AfXorSrc1 == SubSrc2Reg && AfXorSrc2 == SubSrc1);
      if (!SameOrder && !SwapOrder) {
        return;
      }
    }
  }

  enum class LoopShape : uint8_t { None = 0, Countdown, IndexedCmpImm, PtrCmpReg };
  LoopShape Shape = LoopShape::None;
  Register CntOrIdxOrCmpReg = Register::Invalid();
  Register EndReg = Register::Invalid();
  Register StrideReg = Register::Invalid();
  bool HasStrideReg = false;
  int64_t StepSign = 1;
  uint64_t CmpLimit = 0;
  bool NeedModCheck = true;

  const bool IsIndexed =
    SrcIdx.AsRegClass() != IR::RegClass::Invalid || DstIdx.AsRegClass() != IR::RegClass::Invalid;
  if (IsIndexed) {
    // Shape B (oversight/20261227-isa/fixed.S::ssecopy):
    //   movdqa xmm0..N-1, [src+idx+{base..}]; movdqa [dst+idx+{base..}], xmm0..N-1;
    //   add idx32/idx64, Stride; cmp idx32/idx64, Limit; jne/jb self
    if (SrcIdx.AsRegClass() == IR::RegClass::Invalid || DstIdx != SrcIdx ||
        SrcIdx == SrcReg || SrcIdx == DstReg) {
      return;
    }
    if (AddUpdateCount != 1U || AddUpdates[0].HasStrideReg || AddUpdates[0].Out != SrcIdx ||
        AddUpdates[0].Src != SrcIdx || AddUpdates[0].SignedStep != static_cast<int64_t>(StrideBytes) ||
        AddUpdates[0].StoreCountAt != NumLoads) {
      return;
    }
    if (!SubHasImm || SubSrc1 != SrcIdx || SubOut == SrcIdx) {
      return;
    }
    if (SubImm == 0ULL || SubImm > 0x10000000ULL || (JumpCond != IR::CondClass::NEQ && JumpCond != IR::CondClass::ULT)) {
      return;
    }
    Shape = LoopShape::IndexedCmpImm;
    CntOrIdxOrCmpReg = SrcIdx;
    CmpLimit = SubImm;
    StepSign = 1;
    NeedModCheck = (JumpCond == IR::CondClass::NEQ);
  } else {
    // Non-indexed Shape A or Shape C (forward +Stride or backward -Stride,
    // immediate OR loop-invariant GPR stride, incl. interleaved Src update
    // emitted between loads and stores when SrcReg != DstReg).
    if (AddUpdateCount != 2U) {
      return;
    }
    bool SawSrcAdd = false;
    bool SawDstAdd = false;
    const bool FirstHasReg = AddUpdates[0].HasStrideReg;
    const Register FirstReg = AddUpdates[0].StrideReg;
    const int64_t FirstStep = AddUpdates[0].SignedStep;
    const int64_t FirstSign = (FirstStep > 0) ? 1 : ((FirstStep < 0) ? -1 : 0);
    if (FirstSign == 0) {
      return;
    }
    if (FirstHasReg) {
      if (FirstStep != 1 && FirstStep != -1) {
        return;
      }
      if (!IsGPR(FirstReg) || FirstReg == SrcReg || FirstReg == DstReg ||
          FirstReg == SubAssignedReg || (AfXorSeen && FirstReg == AfXorDst)) {
        return;
      }
      StrideReg = FirstReg;
      HasStrideReg = true;
    } else if (FirstStep != static_cast<int64_t>(StrideBytes) &&
               FirstStep != -static_cast<int64_t>(StrideBytes)) {
      return;
    }
    StepSign = FirstSign;

    for (uint32_t I = 0; I < AddUpdateCount; ++I) {
      const auto& U = AddUpdates[I];
      if (U.Size != IR::OpSize::i64Bit || U.HasStrideReg != FirstHasReg ||
          U.SignedStep != FirstStep || (FirstHasReg && U.StrideReg != FirstReg)) {
        return;
      }
      if (U.LoadCountAt != NumLoads) {
        return;
      }
      if (!SawSrcAdd && U.Out == SrcReg && U.Src == SrcReg) {
        if (U.StoreCountAt != 0U && U.StoreCountAt != NumLoads) {
          return;
        }
        SawSrcAdd = true;
      } else if (!SawDstAdd && U.Out == DstReg && U.Src == DstReg) {
        if (U.StoreCountAt != NumLoads) {
          return;
        }
        SawDstAdd = true;
      } else {
        return;
      }
    }
    if (!SawSrcAdd || !SawDstAdd) {
      return;
    }
    if (SubHasImm && SubAssignedReg == SubSrc1 && SubImm == StrideBytes && SubSize == IR::OpSize::i64Bit &&
        JumpCond == IR::CondClass::NEQ && StepSign == 1 && !HasStrideReg &&
        SubSrc1 != SrcReg && SubSrc1 != DstReg && IsGPR(SubSrc1)) {
      // Shape A: sub cnt, Stride; jnz self
      Shape = LoopShape::Countdown;
      CntOrIdxOrCmpReg = SubSrc1;
      NeedModCheck = true;
    } else if (!SubHasImm && SubAssignedReg != SubSrc1 && SubSize == IR::OpSize::i64Bit) {
      // Shape C (canonical glibc SSE2/SSSE3 forward & backward):
      //   Forward:  cmp ptr, end; jne/jb  OR  cmp end, ptr; jne/ja
      //   Backward: cmp ptr, end; jne/ja  OR  cmp end, ptr; jne/jb
      const bool S1IsPtr = (SubSrc1 == SrcReg || SubSrc1 == DstReg);
      const bool S2IsPtr = (SubSrc2Reg == SrcReg || SubSrc2Reg == DstReg);
      if (S1IsPtr && !S2IsPtr && IsGPR(SubSrc2Reg) &&
          ((StepSign == 1 && (JumpCond == IR::CondClass::NEQ || JumpCond == IR::CondClass::ULT)) ||
           (StepSign == -1 && (JumpCond == IR::CondClass::NEQ || JumpCond == IR::CondClass::UGT)))) {
        Shape = LoopShape::PtrCmpReg;
        CntOrIdxOrCmpReg = SubSrc1;
        EndReg = SubSrc2Reg;
        NeedModCheck = (JumpCond == IR::CondClass::NEQ);
      } else if (!S1IsPtr && S2IsPtr && IsGPR(SubSrc1) &&
                 ((StepSign == 1 && (JumpCond == IR::CondClass::NEQ || JumpCond == IR::CondClass::UGT)) ||
                  (StepSign == -1 && (JumpCond == IR::CondClass::NEQ || JumpCond == IR::CondClass::ULT)))) {
        Shape = LoopShape::PtrCmpReg;
        CntOrIdxOrCmpReg = SubSrc2Reg;
        EndReg = SubSrc1;
        NeedModCheck = (JumpCond == IR::CondClass::NEQ);
      } else {
        return;
      }
      if (HasStrideReg && StrideReg == EndReg) {
        return;
      }
    } else {
      return;
    }
  }

  // Compute BaseOffsets & canonical ascending pairing for arbitrary constant
  // base displacements (e.g. +16) and load/store orders (e.g. backward +0x20,+0x10,+0).
  int64_t SrcBaseOff = Loads[0].Off;
  int64_t DstBaseOff = Stores[0].Off;
  for (uint32_t I = 1; I < NumLoads; ++I) {
    SrcBaseOff = std::min(SrcBaseOff, Loads[I].Off);
    DstBaseOff = std::min(DstBaseOff, Stores[I].Off);
  }
  std::array<uint32_t, kDualStreamMaxOps> LoadOrder {};
  std::array<uint32_t, kDualStreamMaxOps> StoreOrder {};
  uint32_t SeenLoadMask = 0U;
  uint32_t SeenStoreMask = 0U;
  for (uint32_t I = 0; I < NumLoads; ++I) {
    const int64_t LRel = Loads[I].Off - SrcBaseOff;
    const int64_t SRel = Stores[I].Off - DstBaseOff;
    if (LRel < 0 || (LRel % kDualStreamVecWidth) != 0 ||
        SRel < 0 || (SRel % kDualStreamVecWidth) != 0) {
      return;
    }
    const uint32_t LSlot = static_cast<uint32_t>(LRel / kDualStreamVecWidth);
    const uint32_t SSlot = static_cast<uint32_t>(SRel / kDualStreamVecWidth);
    if (LSlot >= NumLoads || SSlot >= NumLoads) {
      return;
    }
    if (((SeenLoadMask >> LSlot) & 1U) != 0U || ((SeenStoreMask >> SSlot) & 1U) != 0U) {
      return;
    }
    SeenLoadMask |= (1U << LSlot);
    SeenStoreMask |= (1U << SSlot);
    LoadOrder[LSlot] = I;
    StoreOrder[SSlot] = I;
  }
  const uint32_t ExpectedMask = (1U << NumLoads) - 1U;
  if (SeenLoadMask != ExpectedMask || SeenStoreMask != ExpectedMask) {
    return;
  }

  auto ResolvesCopyTo = [&](Register From, Register To) noexcept -> bool {
    if (From == To) {
      return true;
    }
    for (uint32_t C = 0; C < CopyCount; ++C) {
      if (Copies[C].Dst == To && Copies[C].Src == From) {
        return true;
      }
    }
    return false;
  };

  bool SrcAlignChecked = false;
  bool DstAlignChecked = false;
  uint32_t SrcAlignMask = 0;
  uint32_t DstAlignMask = 0;
  for (uint32_t I = 0; I < AlignCount; ++I) {
    if (AlignEntries[I].Base == SrcReg && AlignEntries[I].Index == SrcIdx) {
      if ((static_cast<uint64_t>(AlignEntries[I].Off - SrcBaseOff) & AlignEntries[I].Mask) != 0ULL) {
        return;
      }
      SrcAlignChecked = true;
      SrcAlignMask = std::max(SrcAlignMask, AlignEntries[I].Mask);
    } else if (AlignEntries[I].Base == DstReg && AlignEntries[I].Index == DstIdx) {
      if ((static_cast<uint64_t>(AlignEntries[I].Off - DstBaseOff) & AlignEntries[I].Mask) != 0ULL) {
        return;
      }
      DstAlignChecked = true;
      DstAlignMask = std::max(DstAlignMask, AlignEntries[I].Mask);
    } else {
      return;
    }
  }

  DualStreamVectorCopyPlan Plan {};
  Plan.NumOps = NumLoads;
  Plan.StrideBytes = StrideBytes;
  Plan.InsnsPerIter = InsnsPerIter;
  Plan.SrcBaseLocal = LocalForRegister(SrcReg);
  Plan.DstBaseLocal = LocalForRegister(DstReg);
  Plan.CountLocal = LocalForRegister(CntOrIdxOrCmpReg);
  Plan.SrcBaseOffset = SrcBaseOff;
  Plan.DstBaseOffset = DstBaseOff;
  Plan.StepSign = StepSign;
  Plan.RequireSrcAlign16 = SrcAlignChecked;
  Plan.RequireDstAlign16 = DstAlignChecked;
  std::array<uint32_t, kDualStreamMaxOps> VecLocals {};
  for (uint32_t K = 0; K < NumLoads; ++K) {
    const auto& Ld = Loads[LoadOrder[K]];
    const auto& St = Stores[StoreOrder[K]];
    if (Ld.Base != SrcReg || St.Base != DstReg || Ld.Index != SrcIdx || St.Index != DstIdx) {
      return;
    }
    if (!ResolvesCopyTo(Ld.Xmm, St.Xmm)) {
      return;
    }
    VecLocals[K] = LocalForRegister(Ld.Xmm);
    for (uint32_t J = 0; J < K; ++J) {
      if (VecLocals[K] == VecLocals[J]) {
        return;
      }
    }
    Plan.Loads[K] = {K * kDualStreamVecWidth, K, SrcAlignChecked};
    Plan.Stores[K] = {K * kDualStreamVecWidth, K, DstAlignChecked};
  }
  // Note: for Shape C, CntOrIdxOrCmpReg == SrcReg or DstReg, so validate with a synthetic distinct slot.
  DualStreamVectorCopyPlan ValPlan = Plan;
  if (Shape == LoopShape::PtrCmpReg) {
    ValPlan.CountLocal = LocalForRegister(EndReg);
  }
  if (!ValidateDualStreamVectorCopyPlan(ValPlan)) {
    return;
  }

  auto& Function = Context.Function;
  const uint32_t SrcLocal = Plan.SrcBaseLocal;
  const uint32_t DstLocal = Plan.DstBaseLocal;
  const uint32_t CtrlLocal = Plan.CountLocal;
  const uint32_t EndLocal = (Shape == LoopShape::PtrCmpReg) ? LocalForRegister(EndReg) : UINT32_MAX;
  const uint32_t StrideRegLocal = HasStrideReg ? LocalForRegister(StrideReg) : UINT32_MAX;
  const uint32_t StrideShift =
    (StrideBytes == 128U) ? 7U : ((StrideBytes == 64U) ? 6U : ((StrideBytes == 32U) ? 5U : 0U));

  auto EmitPushEffSrc = [&]() {
    Function.LocalGet(SrcLocal);
    if (Shape == LoopShape::IndexedCmpImm) {
      Function.LocalGet(CtrlLocal);
      Function.I64Add();
    }
    if (SrcBaseOff != 0) {
      Function.I64Const(SrcBaseOff);
      Function.I64Add();
    }
  };
  auto EmitPushEffDst = [&]() {
    Function.LocalGet(DstLocal);
    if (Shape == LoopShape::IndexedCmpImm) {
      Function.LocalGet(CtrlLocal);
      Function.I64Add();
    }
    if (DstBaseOff != 0) {
      Function.I64Const(DstBaseOff);
      Function.I64Add();
    }
  };
  auto EmitPushRemBytes = [&]() {
    if (Shape == LoopShape::Countdown) {
      Function.LocalGet(CtrlLocal);
    } else if (Shape == LoopShape::IndexedCmpImm) {
      Function.I64Const(static_cast<int64_t>(CmpLimit));
      Function.LocalGet(CtrlLocal);
      Function.I64Sub();
    } else if (StepSign == -1) {
      Function.LocalGet(CtrlLocal);
      Function.LocalGet(EndLocal);
      Function.I64Sub();
    } else {
      Function.LocalGet(EndLocal);
      Function.LocalGet(CtrlLocal);
      Function.I64Sub();
    }
  };
  auto EmitDivStride = [&]() { EmitBurstDivStride(Function, StrideBytes, StrideShift); };
  auto EmitMulStride = [&]() { EmitBurstMulStride(Function, StrideBytes, StrideShift); };
  auto EmitMinInto = [&](uint32_t DstL, uint32_t OtherL) { EmitBurstMinInto(Function, DstL, OtherL); };

  // Enclosing exit block ($done): any guard miss, RO/SMC page, cross-page tail,
  // or budget cap branches cleanly to the exact normal self-loop body.
  (void)Function.Block();

  // Guard 0: If stride comes from a loop-invariant GPR, prove StrideReg == StrideBytes.
  if (HasStrideReg) {
    Function.LocalGet(StrideRegLocal);
    Function.I64Const(static_cast<int64_t>(StrideBytes));
    Function.I64Ne();
    Require(Function.BrIf(0), "Wasm64 dual-stream vec copy GPR stride guard");
  }

  // Guard 1: Monotonic progress so subtraction never wraps.
  if (Shape == LoopShape::IndexedCmpImm) {
    Function.LocalGet(CtrlLocal);
    Function.I64Const(static_cast<int64_t>(CmpLimit));
    Function.I64GeU();
    Require(Function.BrIf(0), "Wasm64 dual-stream vec copy idx >= Limit guard");
  } else if (Shape == LoopShape::PtrCmpReg) {
    if (StepSign == -1) {
      Function.LocalGet(CtrlLocal);
      Function.LocalGet(EndLocal);
      Function.I64LeU();
      Require(Function.BrIf(0), "Wasm64 dual-stream vec copy bwd ptr <= EndReg guard");
    } else {
      Function.LocalGet(CtrlLocal);
      Function.LocalGet(EndLocal);
      Function.I64GeU();
      Require(Function.BrIf(0), "Wasm64 dual-stream vec copy ptr >= EndReg guard");
    }
  }

  // Guard 2: RemBytes >= 2*Stride && RemBytes < 256 MiB (handles wraparound).
  EmitPushRemBytes();
  Function.I64Const(static_cast<int64_t>(StrideBytes) * 2LL);
  Function.I64LtU();
  EmitPushRemBytes();
  Function.I64Const(0x10000000ULL);
  Function.I64GeU();
  Function.I32Or();
  Require(Function.BrIf(0), "Wasm64 dual-stream vec copy RemBytes guard");

  // Guard 3: For NEQ loops, RemBytes must be an exact multiple of Stride.
  if (NeedModCheck) {
    EmitPushRemBytes();
    if (StrideShift != 0U) {
      Function.I64Const(static_cast<int64_t>(StrideBytes - 1U));
      Function.I64And();
    } else {
      Function.I64Const(static_cast<int64_t>(StrideBytes));
      Function.I64RemU();
    }
    Function.I64Eqz();
    Function.I32Eqz();
    Require(Function.BrIf(0), "Wasm64 dual-stream vec copy modulo guard");
  }

  // Guard 4 (Invariant 2): exact per-direction alignment check BEFORE any probe/access
  // (#GP before #PF for MOVDQA/MOVAPS/MOVAPD; zero spurious #GP for MOVDQU/MOVUPS!).
  if (Plan.RequireSrcAlign16 && SrcAlignMask != 0U) {
    EmitPushEffSrc();
    Function.I64Const(static_cast<int64_t>(SrcAlignMask));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Require(Function.BrIf(0), "Wasm64 dual-stream vec copy src align guard");
  }
  if (Plan.RequireDstAlign16 && DstAlignMask != 0U) {
    EmitPushEffDst();
    Function.I64Const(static_cast<int64_t>(DstAlignMask));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Require(Function.BrIf(0), "Wasm64 dual-stream vec copy dst align guard");
  }

  // Guard 5 (Invariant 4): Budget must hold >= 2 iterations so >= 1 exact tail remains.
  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(InsnsPerIter) * 2LL);
  Function.I64LtU();
  Require(Function.BrIf(0), "Wasm64 dual-stream vec copy budget guard");

  // Outer page-chunk loop ($page_loop, depth 0; $done is depth 1).
  Function.Loop();

  if (StepSign == -1) {
    // Backward: first iteration [Eff, Eff+Stride) must stay inside Eff's 4 KiB page.
    EmitPushEffSrc();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 1U));
    Function.I64And();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - StrideBytes));
    Function.I64GtU();
    EmitPushEffDst();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 1U));
    Function.I64And();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - StrideBytes));
    Function.I64GtU();
    Function.I32Or();
    Require(Function.BrIf(1), "Wasm64 dual-stream vec copy bwd initial span crosses page");

    // SrcItersInPage = ((EffSrc & 4095) / Stride) + 1
    EmitPushEffSrc();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 1U));
    Function.I64And();
    EmitDivStride();
    Function.I64Const(1);
    Function.I64Add();
    Function.LocalSet(WasmMemFastAddrLocal);

    // DstItersInPage = ((EffDst & 4095) / Stride) + 1
    EmitPushEffDst();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 1U));
    Function.I64And();
    EmitDivStride();
    Function.I64Const(1);
    Function.I64Add();
    Function.LocalSet(WasmScratchLocal2);
    EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);
  } else {
    // Forward: SrcItersInPage = (4096 - (EffSrc & 4095)) / Stride
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
    EmitPushEffSrc();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 1U));
    Function.I64And();
    Function.I64Sub();
    EmitDivStride();
    Function.LocalSet(WasmMemFastAddrLocal);

    // Forward: DstItersInPage = (4096 - (EffDst & 4095)) / Stride
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
    EmitPushEffDst();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 1U));
    Function.I64And();
    Function.I64Sub();
    EmitDivStride();
    Function.LocalSet(WasmScratchLocal2);
    EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);
  }

  // CountIters = RemBytes / Stride
  EmitPushRemBytes();
  EmitDivStride();
  Function.LocalSet(WasmScratchLocal2);
  EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);

  // BudgetIters = WasmBudgetLocal / InsnsPerIter
  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(InsnsPerIter));
  Function.I64DivU();
  Function.LocalSet(WasmScratchLocal2);
  EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);

  // Require MaxIters >= 2 so BurstIters = MaxIters - 1 >= 1 and leaves >= 1 exact tail iter.
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(2);
  Function.I64LtU();
  Require(Function.BrIf(1), "Wasm64 dual-stream vec copy page chunk < 2 iters");

  // BurstIters = MaxIters - 1 -> WasmMemFastAddrLocal (preserved) and WasmScratchLocal0 (counter).
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(1);
  Function.I64Sub();
  Function.LocalTee(WasmMemFastAddrLocal);
  Function.LocalSet(WasmScratchLocal0);

  // BurstBytes = BurstIters * Stride -> WasmScratchLocal1.
  Function.LocalGet(WasmMemFastAddrLocal);
  EmitMulStride();
  Function.LocalSet(WasmScratchLocal1);

  // Invariant 1 (independent read perm): ProbeReadSpan(LowSrc, PageSize - BurstBytes, Cache, SeqTag)
  EmitPushEffSrc();
  if (StepSign == -1) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(static_cast<int64_t>(StrideBytes));
    Function.I64Sub();
    Function.I64Sub();
  }
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Sub();
  Function.LocalGet(WasmPageCacheLocal);
  Function.LocalGet(WasmMemorySeqReadTagLocal);
  Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
  Function.LocalTee(WasmMemFastPtrLocal);
  Function.I64Eqz();
  Require(Function.BrIf(1), "Wasm64 dual-stream vec copy src ProbeReadSpan miss");
  if (StepSign == -1) {
    // Advance returned low host pointer back up to iteration 0's EffSrc0.
    Function.LocalGet(WasmMemFastPtrLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(static_cast<int64_t>(StrideBytes));
    Function.I64Sub();
    Function.I64Add();
    Function.LocalSet(WasmMemFastPtrLocal);
  }

  // Z2 W346 ROOT-CAUSE FIX (real Linux oversight/20261227-isa/z2/burst.log):
  // ExternalGuestMemory.cpp:66 caches pure stores (`WafexWrite`) with Perms = 2
  // (Write only, Read bit 0 clear). Calling ProbeWriteSpan (which requires
  // Read|Write == 3 for atomic RMW) failed 100.00% of the time on real Linux
  // (`stat401200_burstIters=0`, `stat401202_burstIters=0`), paying all prefix
  // guards + ProbeReadSpan + ProbeWriteSpan and falling back 100% to C54
  // (+2.21 ms w32 / +2.24 ms w64).
  //
  // Inline a write-only span probe matching WafexMemoryStoreVector's exact
  // permission/epoch check (IRCompiler.cpp:3315-3328): `(Perms & 2) == 2` and
  // `EntryEpoch == CurrentEpoch`. Accepts Perms=2 (W-only) and Perms=3 (RW);
  // rejects Perms=0 (evicted/SMC), Perms=1 (RO/RX/SMC), dirty-tracked pages
  // (`Perms &= ~2`), stale epochs, EffDst < 4096, and cross-page spans.
  // Zero ABI/import/IRCompiler/kwfex changes; ProbeWriteSpan stays strict RW.
  {
    constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
    constexpr uint32_t Scale = 5;
    constexpr uint32_t Unit = 1u << Scale;
    constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
    // Matches IRCompiler.cpp:3310 static_assert(WasmGuestAddressSpace::Read == 1 && Write == 2).
    constexpr uint32_t PermRead = 1u;
    constexpr uint32_t PermWrite = 2u;
    static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
    static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                  offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));

    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Eqz();
    Require(Function.BrIf(1), "Wasm64 dual-stream vec copy dst null cache");

    EmitPushEffDst();
    if (StepSign == -1) {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(static_cast<int64_t>(StrideBytes));
      Function.I64Sub();
      Function.I64Sub();
    }
    Function.LocalTee(WasmScratchLocal2);
    Function.I64Const(WasmMemoryPageShift - Scale);
    Function.I64ShrU();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
    Function.I64ShrU();
    Function.I64Xor();
    Function.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
    Function.I64And();
    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Add();
    Function.LocalTee(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)),
            "Wasm64 dual-stream vec copy dst cache load perms");
    Function.I64Const(std::bit_cast<int64_t>(EpochMask | PermWrite));
    Function.I64And();
    Function.LocalGet(WasmMemorySeqReadTagLocal);
    Function.I64Const(static_cast<int64_t>(PermRead ^ PermWrite));
    Function.I64Xor();
    Function.I64Ne();
    Require(Function.BrIf(1), "Wasm64 dual-stream vec copy dst write-perm/epoch miss");

    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage)),
            "Wasm64 dual-stream vec copy dst cache load GuestPage");
    Function.I64Sub();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Sub();
    Function.I64GtU();
    Require(Function.BrIf(1), "Wasm64 dual-stream vec copy dst page/span miss");

    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta)),
            "Wasm64 dual-stream vec copy dst cache load HostDelta");
    Function.I64Add();
    if (StepSign == -1) {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(static_cast<int64_t>(StrideBytes));
      Function.I64Sub();
      Function.I64Add();
    }
    Function.LocalSet(WasmMemFastValLocal);
  }

  // Zero-check inner burst loop (all N loads strictly before all N stores each iter;
  // preserves exact overlap/aliasing semantics incl. dst = src + 16 and exact XMM state).
  EmitDualStreamBurstLoop(Function, Plan, WasmMemFastPtrLocal, WasmMemFastValLocal, WasmScratchLocal0, VecLocals);

  // Advance induction variable(s) by (+/-)BurstBytes; deduct BurstIters * InsnsPerIter from WasmBudgetLocal.
  if (Shape == LoopShape::IndexedCmpImm) {
    Function.LocalGet(CtrlLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Add();
    Function.LocalSet(CtrlLocal);
  } else {
    Function.LocalGet(SrcLocal);
    Function.LocalGet(WasmScratchLocal1);
    if (StepSign == -1) {
      Function.I64Sub();
    } else {
      Function.I64Add();
    }
    Function.LocalSet(SrcLocal);

    Function.LocalGet(DstLocal);
    Function.LocalGet(WasmScratchLocal1);
    if (StepSign == -1) {
      Function.I64Sub();
    } else {
      Function.I64Add();
    }
    Function.LocalSet(DstLocal);

    if (Shape == LoopShape::Countdown) {
      Function.LocalGet(CtrlLocal);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Sub();
      Function.LocalSet(CtrlLocal);
    }
  }

  Function.LocalGet(WasmBudgetLocal);
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(static_cast<int64_t>(InsnsPerIter));
  Function.I64Mul();
  Function.I64Sub();
  Function.LocalSet(WasmBudgetLocal);

  // Continue to next page chunk while RemBytes >= 2*Stride && WasmBudgetLocal >= 2*InsnsPerIter.
  EmitPushRemBytes();
  Function.I64Const(static_cast<int64_t>(StrideBytes) * 2LL);
  Function.I64GeU();
  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(InsnsPerIter) * 2LL);
  Function.I64GeU();
  Function.I32And();
  Require(Function.BrIfLikely(0), "Wasm64 dual-stream vec copy outer page loop");

  Function.End(); // End Loop($page_loop)
  Function.End(); // End Block($done)
}

// Z2 W349: Single-stream contiguous 16B SIMD vector-fill burst loop prefix.
// Matches 2..4 contiguous 16B FPR stores (aligned MOVDQA/MOVAPS/MOVAPD or
// unaligned MOVDQU/MOVUPS/MOVUPD) from loop-invariant XMM source(s), with
// Shape A (countdown), Shape B (indexed cmp imm), or Shape C (ptr cmp end_reg),
// including x86_64 OP_XOR AF helper + OP_STOREAF + CarryInvert parity.
// Uses an inline pure-store `(Perms & 2) == 2 && EntryEpoch == CurrentEpoch`
// page probe (never touches strict RW ProbeWriteSpan) and preserves exact
// alignment (#GP-before-#PF only when OP_WASMCHECKALIGNMENT is present),
// budget/IRQ accounting, >= 1 exact tail iteration, and exact final RFLAGS.
void EmitVectorFillBurstLoopPrefix(LoweringContext& Context, IR::Ref Block) {
  if (!Context.FastMem || !Context.HasHoistedPageCache ||
      !Context.HasLocalBudget || Context.GuestAddressSize != IR::OpSize::i64Bit) {
    return;
  }
  const uint32_t InsnsPerIter = Context.CurrentBlockGuestInsns;
  if (InsnsPerIter == 0U) {
    return;
  }
  auto& IR = Context.IR;
  auto IsGPR = IsBurstGPR;
  auto IsFPR = IsBurstFPR;
  auto TryConst64 = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept { return TryBurstConst64(IR, W, Out); };
  BurstAddrTracker<16> Tracker;
  auto LookupExpr = [&](Register Reg) noexcept { return Tracker.Lookup(Reg); };
  auto InvalidateExpr = [&](Register Clobbered) noexcept { Tracker.Invalidate(Clobbered); };
  auto SetExpr = [&](Register Dst, Register Base, Register Idx, uint64_t Off) noexcept { return Tracker.Set(Dst, Base, Idx, Off); };
  auto ResolveAddr = [&](Register Reg, Register ExtraIdx, uint64_t ExtraOff,
                         Register& OutBase, Register& OutIdx, uint64_t& OutOff) noexcept { return Tracker.Resolve(Reg, ExtraIdx, ExtraOff, OutBase, OutIdx, OutOff); };

  struct StoreItem {
    Register Base {Register::Invalid()};
    Register Index {Register::Invalid()};
    Register Xmm {Register::Invalid()};
    uint64_t Off {0};
  };
  std::array<StoreItem, kVecFillMaxOps> Stores {};
  uint32_t NumStores = 0;
  bool DstAlignChecked = false;
  Register AlignBase {Register::Invalid()};
  Register AlignIdx {Register::Invalid()};
  uint32_t AlignMask = 0;

  Register AddOut {Register::Invalid()};
  Register AddSrc {Register::Invalid()};
  uint64_t AddImm = 0;
  IR::OpSize AddSize {IR::OpSize::i64Bit};
  bool SawAddUpdate = false;

  Register SubOut {Register::Invalid()};
  Register SubSrc1 {Register::Invalid()};
  Register SubSrc2Reg {Register::Invalid()};
  Register SubAssignedReg {Register::Invalid()};
  uint64_t SubImm = 0;
  bool SubHasImm = false;
  bool SubIsCmpOnly = false;
  IR::OpSize SubSize {IR::OpSize::i64Bit};
  bool SawSub = false;
  IR::CondClass JumpCond {};
  bool SawCondJump = false;

  Register AfXorDst {Register::Invalid()};
  Register AfXorSrc1 {Register::Invalid()};
  Register AfXorSrc2 {Register::Invalid()};
  uint64_t AfXorImm = 0;
  bool AfXorHasImm = false;
  bool AfXorSeen = false;
  bool AfXorConsumedByStoreAF = false;
  IR::OpSize AfXorSize {IR::OpSize::i64Bit};
  uint32_t CarryInvertCount = 0;

  for (auto [Node, Op] : IR.GetCode(Block)) {
    switch (Op->Op) {
    case IR::OP_BEGINBLOCK:
    case IR::OP_ENDBLOCK:
    case IR::OP_GUESTOPCODE:
    case IR::OP_INVALIDATEFLAGS:
    case IR::OP_INLINECONSTANT:
    case IR::OP_CONSTANT:
    case IR::OP_LOADREGISTER:
    case IR::OP_STOREPF:
    case IR::OP_PREFETCH:
      continue;
    case IR::OP_STOREAF: {
      if (SawCondJump) return;
      if (AfXorSeen && !AfXorConsumedByStoreAF) {
        const auto* SAF = IR.GetOp<IR::IROp_StoreAF>(Node);
        if (SAF && Operand(SAF->Value) == AfXorDst) AfXorConsumedByStoreAF = true;
      }
      continue;
    }
    case IR::OP_CARRYINVERT: {
      if (SawCondJump) return;
      if (SawSub) ++CarryInvertCount;
      continue;
    }
    case IR::OP_STOREREGISTER: {
      if (SawSub && !SawCondJump && !SubIsCmpOnly && SubHasImm) {
        const auto* SR = IR.GetOp<IR::IROp_StoreRegister>(Node);
        const Register Dst(Node);
        const Register Src = SR ? Operand(SR->Value) : Register::Invalid();
        const bool SrcIsSubOut =
          (Src == SubOut) ||
          (Src.AsRegClass() == IR::RegClass::GPRFixed && Src.Reg == GuestPFRegister &&
           SubOut.AsRegClass() == IR::RegClass::GPRFixed && SubOut.Reg == GuestPFRegister);
        if (Dst == SubSrc1 && SrcIsSubOut) SubAssignedReg = Dst;
      }
      continue;
    }
    case IR::OP_COPY: {
      if (SawCondJump) return;
      const Register Dst(Node);
      const auto* Cp = IR.GetOp<IR::IROp_Copy>(Node);
      if (!Cp) return;
      const Register Src = Operand(Cp->Source);
      if (SawSub && !SubIsCmpOnly && SubHasImm && IsGPR(Dst) && Dst == SubSrc1 &&
          ((Src == SubOut) ||
           (Src.AsRegClass() == IR::RegClass::GPRFixed && Src.Reg == GuestPFRegister &&
            SubOut.AsRegClass() == IR::RegClass::GPRFixed && SubOut.Reg == GuestPFRegister))) {
        SubAssignedReg = Dst;
        continue;
      }
      return; // Reject FPR/GPR mutations that could alter fill source XMM
    }
    case IR::OP_BFE: {
      if (SawCondJump) return;
      const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(Node);
      const Register Out(Node);
      if (Bfe && IsGPR(Out) && Operand(Bfe->Src) == Out && Bfe->lsb == 0 && Bfe->Width == 32) {
        continue;
      }
      return;
    }
    case IR::OP_WASMCHECKALIGNMENT: {
      if (SawCondJump) return;
      const auto* Al = IR.GetOp<IR::IROp_WasmCheckAlignment>(Node);
      if (!Al || Al->Alignment == 0 || Al->Alignment > 16 || (Al->Alignment & (Al->Alignment - 1U)) != 0) {
        return;
      }
      const Register AR = Operand(Al->Addr);
      if (!IsGPR(AR)) return;
      Register Base = Register::Invalid(), Idx = Register::Invalid();
      uint64_t Off = 0;
      if (!ResolveAddr(AR, Register::Invalid(), 0, Base, Idx, Off)) return;
      if ((Off & (static_cast<uint64_t>(Al->Alignment) - 1ULL)) != 0ULL) return;
      if (!DstAlignChecked) {
        DstAlignChecked = true;
        AlignBase = Base;
        AlignIdx = Idx;
        AlignMask = Al->Alignment - 1U;
      } else if (AlignBase != Base || AlignIdx != Idx) {
        return;
      } else {
        AlignMask = std::max(AlignMask, Al->Alignment - 1U);
      }
      continue;
    }
    case IR::OP_STOREMEM: {
      if (SawCondJump || SawSub || Op->Size != IR::OpSize::i128Bit || NumStores >= kVecFillMaxOps) {
        return;
      }
      const auto* St = IR.GetOp<IR::IROp_StoreMem>(Node);
      if (!St || St->Class != IR::RegClass::FPR || (!St->Offset.IsInvalid() && St->OffsetScale != 1)) {
        return;
      }
      uint64_t Off = 0;
      Register ExtraIdx = Register::Invalid();
      if (!TryConst64(St->Offset, Off)) {
        ExtraIdx = Operand(St->Offset);
        if (!IsGPR(ExtraIdx)) return;
      }
      const Register AddrR = Operand(St->Addr);
      const Register ValXmm = Operand(St->Value);
      if (!IsGPR(AddrR) || !IsFPR(ValXmm)) return;
      Register Base = Register::Invalid(), Idx = Register::Invalid();
      uint64_t ResolvedOff = 0;
      if (!ResolveAddr(AddrR, ExtraIdx, Off, Base, Idx, ResolvedOff)) return;
      Stores[NumStores++] = {Base, Idx, ValXmm, ResolvedOff};
      continue;
    }
    case IR::OP_ADD: {
      if (SawCondJump || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit)) {
        return;
      }
      const auto* Add = IR.GetOp<IR::IROp_Add>(Node);
      const Register Out(Node);
      if (!IsGPR(Out)) return;
      uint64_t Imm = 0;
      Register R1 = Operand(Add->Src1);
      Register R2 = Operand(Add->Src2);
      auto HandleRegPlusImm = [&](Register BaseR, uint64_t C) noexcept -> bool {
        if (Out == BaseR && LookupExpr(Out) == nullptr) {
          if (NumStores < 2U || SawAddUpdate) return false;
          InvalidateExpr(Out);
          AddOut = Out; AddSrc = BaseR; AddImm = C; AddSize = Op->Size;
          SawAddUpdate = true;
          return true;
        }
        if (Op->Size != IR::OpSize::i64Bit) return false;
        Register Base = Register::Invalid(), Idx = Register::Invalid();
        uint64_t ResolvedOff = 0;
        if (!ResolveAddr(BaseR, Register::Invalid(), C, Base, Idx, ResolvedOff)) return false;
        return SetExpr(Out, Base, Idx, ResolvedOff);
      };
      if (TryConst64(Add->Src2, Imm) && IsGPR(R1)) {
        if (!HandleRegPlusImm(R1, Imm)) return;
      } else if (TryConst64(Add->Src1, Imm) && IsGPR(R2)) {
        if (!HandleRegPlusImm(R2, Imm)) return;
      } else if (Op->Size == IR::OpSize::i64Bit && IsGPR(R1) && IsGPR(R2)) {
        const auto* E1 = LookupExpr(R1);
        const auto* E2 = LookupExpr(R2);
        if (E1 && !E2 && E1->Index.AsRegClass() == IR::RegClass::Invalid) {
          if (!SetExpr(Out, E1->Base, R2, E1->Off)) return;
        } else if (E2 && !E1 && E2->Index.AsRegClass() == IR::RegClass::Invalid) {
          if (!SetExpr(Out, E2->Base, R1, E2->Off)) return;
        } else if (!E1 && !E2) {
          if (!SetExpr(Out, R1, R2, 0)) return;
        } else {
          return;
        }
      } else {
        return;
      }
      continue;
    }
    case IR::OP_XOR: {
      if (SawCondJump || SawSub || AfXorSeen || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit) ||
          NumStores < 2U) {
        return;
      }
      const auto* XorOp = IR.GetOp<IR::IROp_Xor>(Node);
      const Register Out(Node);
      const bool DstIsAF = (Out.AsRegClass() == IR::RegClass::GPRFixed && Out.Reg == GuestAFRegister);
      if (!XorOp || (!DstIsAF && !IsGPR(Out))) return;
      const Register S1 = Operand(XorOp->Src1);
      if (!IsGPR(S1)) return;
      uint64_t Imm = 0;
      if (TryConst64(XorOp->Src2, Imm)) {
        AfXorImm = Imm; AfXorHasImm = true;
      } else {
        const Register S2 = Operand(XorOp->Src2);
        if (!IsGPR(S2)) return;
        AfXorSrc2 = S2; AfXorHasImm = false;
      }
      InvalidateExpr(Out);
      AfXorDst = Out; AfXorSrc1 = S1; AfXorSize = Op->Size;
      AfXorSeen = true; AfXorConsumedByStoreAF = DstIsAF;
      continue;
    }
    case IR::OP_SUBNZCV:
    case IR::OP_SUBWITHFLAGS:
    case IR::OP_SUB: {
      if (SawCondJump || SawSub || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit) ||
          NumStores < 2U) {
        return;
      }
      const Register Out(Node);
      const IR::OrderedNodeWrapper S1W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src1
        : ((Op->Op == IR::OP_SUBWITHFLAGS) ? IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src1
                                           : IR.GetOp<IR::IROp_Sub>(Node)->Src1);
      const IR::OrderedNodeWrapper S2W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src2
        : ((Op->Op == IR::OP_SUBWITHFLAGS) ? IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src2
                                           : IR.GetOp<IR::IROp_Sub>(Node)->Src2);
      const Register S1 = Operand(S1W);
      if (!IsGPR(S1)) return;
      uint64_t Imm = 0;
      const bool HasImm = TryConst64(S2W, Imm);
      // Z2 W351: Real glibc SSE2 memset (0xbb040) encodes `add rdx, 0x40` as `sub rdx, -0x40`.
      if (Op->Op != IR::OP_SUBNZCV && HasImm && Out == S1 && S1 == Stores[0].Base &&
          !SawAddUpdate && LookupExpr(Out) == nullptr && Op->Size == IR::OpSize::i64Bit) {
        InvalidateExpr(Out);
        AddOut = Out; AddSrc = S1; AddImm = static_cast<uint64_t>(-static_cast<int64_t>(Imm));
        AddSize = Op->Size; SawAddUpdate = true; CarryInvertCount = 0;
        continue;
      }
      if (HasImm) {
        SubImm = Imm; SubHasImm = true;
      } else {
        const Register S2 = Operand(S2W);
        if (!IsGPR(S2)) return;
        SubSrc2Reg = S2; SubHasImm = false;
      }
      SubOut = Out; SubSrc1 = S1; SubSize = Op->Size;
      SubIsCmpOnly = (Op->Op == IR::OP_SUBNZCV);
      if (!SubIsCmpOnly && Out == S1) SubAssignedReg = S1;
      SawSub = true;
      CarryInvertCount = 0;
      continue;
    }
    case IR::OP_CONDJUMP: {
      if (SawCondJump || !SawSub || NumStores < 2U) return;
      const auto* Branch = IR.GetOp<IR::IROp_CondJump>(Node);
      if (!Branch || !Branch->FromNZCV) return;
      IR::CondClass EffCond = Branch->Cond;
      if ((CarryInvertCount & 1U) != 0U) {
        if (EffCond == IR::CondClass::ULT) EffCond = IR::CondClass::UGE;
        else if (EffCond == IR::CondClass::UGE) EffCond = IR::CondClass::ULT;
      }
      const auto SelfID = IR.WrapNode(Block).ID().Value;
      if (Branch->TrueBlock.ID().Value == SelfID &&
          (EffCond == IR::CondClass::NEQ || EffCond == IR::CondClass::ULT || EffCond == IR::CondClass::UGT)) {
        JumpCond = EffCond; SawCondJump = true; continue;
      }
      if (Branch->FalseBlock.ID().Value == SelfID &&
          (EffCond == IR::CondClass::EQ || EffCond == IR::CondClass::UGE || EffCond == IR::CondClass::ULE)) {
        JumpCond = (EffCond == IR::CondClass::EQ)
          ? IR::CondClass::NEQ
          : ((EffCond == IR::CondClass::UGE) ? IR::CondClass::ULT : IR::CondClass::UGT);
        SawCondJump = true; continue;
      }
      return;
    }
    default:
      return;
    }
  }

  if (!SawCondJump || !SawAddUpdate || NumStores < 2U || NumStores > kVecFillMaxOps) return;
  const uint32_t StrideBytes = NumStores * kVecFillWidth;
  if (AddImm != StrideBytes) return;
  const Register DstReg = Stores[0].Base;
  const Register DstIdx = Stores[0].Index;
  if (!IsGPR(DstReg)) return;
  if (DstAlignChecked && (AlignBase != DstReg || AlignIdx != DstIdx)) return;

  for (uint32_t I = 0; I < NumStores; ++I) {
    if (Stores[I].Base != DstReg || Stores[I].Index != DstIdx || Stores[I].Off != I * kVecFillWidth) {
      return;
    }
  }
  if (AfXorSeen) {
    const bool DstIsAF = (AfXorDst.AsRegClass() == IR::RegClass::GPRFixed && AfXorDst.Reg == GuestAFRegister);
    if (!AfXorConsumedByStoreAF || AfXorSize != SubSize || AfXorHasImm != SubHasImm) return;
    if (!DstIsAF && (AfXorDst == DstReg || AfXorDst == DstIdx || AfXorDst == SubSrc1 ||
                     (!SubHasImm && AfXorDst == SubSrc2Reg))) {
      return;
    }
    if (AfXorHasImm) {
      if (AfXorSrc1 != SubSrc1 || AfXorImm != SubImm) return;
    } else if (!((AfXorSrc1 == SubSrc1 && AfXorSrc2 == SubSrc2Reg) ||
                 (AfXorSrc1 == SubSrc2Reg && AfXorSrc2 == SubSrc1))) {
      return;
    }
  }

  enum class FillShape : uint8_t { Countdown, IndexedCmpImm, PtrCmpReg };
  FillShape Shape = FillShape::Countdown;
  Register CtrlReg = Register::Invalid();
  Register EndReg = Register::Invalid();
  uint64_t CmpLimit = 0;
  bool NeedModCheck = true;

  if (DstIdx.AsRegClass() != IR::RegClass::Invalid) {
    if (DstIdx == DstReg || AddOut != DstIdx || AddSrc != DstIdx ||
        !SubHasImm || SubSrc1 != DstIdx || SubOut == DstIdx ||
        SubImm == 0ULL || SubImm > 0x10000000ULL ||
        (JumpCond != IR::CondClass::NEQ && JumpCond != IR::CondClass::ULT)) {
      return;
    }
    Shape = FillShape::IndexedCmpImm;
    CtrlReg = DstIdx;
    CmpLimit = SubImm;
    NeedModCheck = (JumpCond == IR::CondClass::NEQ);
  } else {
    if (AddSize != IR::OpSize::i64Bit || AddOut != DstReg || AddSrc != DstReg) return;
    if (SubHasImm && SubAssignedReg == SubSrc1 && SubImm == StrideBytes && SubSize == IR::OpSize::i64Bit &&
        JumpCond == IR::CondClass::NEQ && SubSrc1 != DstReg && IsGPR(SubSrc1)) {
      Shape = FillShape::Countdown;
      CtrlReg = SubSrc1;
      NeedModCheck = true;
    } else if (!SubHasImm && SubAssignedReg != SubSrc1 && SubSize == IR::OpSize::i64Bit &&
               SubSrc1 == DstReg && SubSrc2Reg != DstReg && IsGPR(SubSrc2Reg) &&
               (JumpCond == IR::CondClass::NEQ || JumpCond == IR::CondClass::ULT)) {
      Shape = FillShape::PtrCmpReg;
      CtrlReg = DstReg;
      EndReg = SubSrc2Reg;
      NeedModCheck = (JumpCond == IR::CondClass::NEQ);
    } else if (!SubHasImm && SubAssignedReg != SubSrc1 && SubSize == IR::OpSize::i64Bit &&
               SubSrc2Reg == DstReg && SubSrc1 != DstReg && IsGPR(SubSrc1) &&
               (JumpCond == IR::CondClass::NEQ || JumpCond == IR::CondClass::UGT)) {
      // Reversed `cmp end, dst; jne/ja` idiom.
      Shape = FillShape::PtrCmpReg;
      CtrlReg = DstReg;
      EndReg = SubSrc1;
      NeedModCheck = (JumpCond == IR::CondClass::NEQ);
    } else {
      return;
    }
  }

  VectorFillBurstPlan Plan {};
  Plan.NumOps = NumStores;
  Plan.StrideBytes = StrideBytes;
  Plan.InsnsPerIter = InsnsPerIter;
  Plan.DstBaseLocal = LocalForRegister(DstReg);
  Plan.CtrlLocal = (Shape == FillShape::PtrCmpReg) ? LocalForRegister(EndReg) : LocalForRegister(CtrlReg);
  Plan.RequireDstAlign16 = DstAlignChecked && (AlignMask != 0U);
  for (uint32_t I = 0; I < NumStores; ++I) {
    Plan.Stores[I] = {static_cast<uint32_t>(Stores[I].Off), LocalForRegister(Stores[I].Xmm)};
  }
  if (!ValidateVectorFillBurstPlan(Plan) || Plan.DstBaseLocal == Plan.CtrlLocal) return;

  auto& Function = Context.Function;
  const uint32_t DstLocal = Plan.DstBaseLocal;
  const uint32_t CtrlLocal = LocalForRegister(CtrlReg);
  const uint32_t EndLocal = (Shape == FillShape::PtrCmpReg) ? LocalForRegister(EndReg) : UINT32_MAX;
  const uint32_t StrideShift = (StrideBytes == 64U) ? 6U : ((StrideBytes == 32U) ? 5U : 0U);

  auto EmitPushEffDst = [&]() {
    Function.LocalGet(DstLocal);
    if (Shape == FillShape::IndexedCmpImm) {
      Function.LocalGet(CtrlLocal);
      Function.I64Add();
    }
  };
  auto EmitPushRemBytes = [&]() {
    if (Shape == FillShape::Countdown) {
      Function.LocalGet(CtrlLocal);
    } else if (Shape == FillShape::IndexedCmpImm) {
      Function.I64Const(static_cast<int64_t>(CmpLimit));
      Function.LocalGet(CtrlLocal);
      Function.I64Sub();
    } else {
      Function.LocalGet(EndLocal);
      Function.LocalGet(CtrlLocal);
      Function.I64Sub();
    }
  };
  auto EmitDivStride = [&]() { EmitBurstDivStride(Function, StrideBytes, StrideShift); };
  auto EmitMulStride = [&]() { EmitBurstMulStride(Function, StrideBytes, StrideShift); };
  auto EmitMinInto = [&](uint32_t DstL, uint32_t OtherL) { EmitBurstMinInto(Function, DstL, OtherL); };

  (void)Function.Block(); // $done

  if (Shape == FillShape::IndexedCmpImm) {
    Function.LocalGet(CtrlLocal);
    Function.I64Const(static_cast<int64_t>(CmpLimit));
    Function.I64GeU();
    Require(Function.BrIf(0), "Wasm64 vec fill idx >= Limit guard");
  } else if (Shape == FillShape::PtrCmpReg) {
    Function.LocalGet(CtrlLocal);
    Function.LocalGet(EndLocal);
    Function.I64GeU();
    Require(Function.BrIf(0), "Wasm64 vec fill ptr >= EndReg guard");
  }

  EmitPushRemBytes();
  Function.I64Const(static_cast<int64_t>(StrideBytes) * 2LL);
  Function.I64LtU();
  EmitPushRemBytes();
  Function.I64Const(0x10000000ULL);
  Function.I64GeU();
  Function.I32Or();
  Require(Function.BrIf(0), "Wasm64 vec fill RemBytes guard");

  if (NeedModCheck) {
    EmitPushRemBytes();
    if (StrideShift != 0U) {
      Function.I64Const(static_cast<int64_t>(StrideBytes - 1U));
      Function.I64And();
    } else {
      Function.I64Const(static_cast<int64_t>(StrideBytes));
      Function.I64RemU();
    }
    Function.I64Eqz();
    Function.I32Eqz();
    Require(Function.BrIf(0), "Wasm64 vec fill modulo guard");
  }

  if (Plan.RequireDstAlign16) {
    EmitPushEffDst();
    Function.I64Const(static_cast<int64_t>(AlignMask));
    Function.I64And();
    Function.I64Eqz();
    Function.I32Eqz();
    Require(Function.BrIf(0), "Wasm64 vec fill dst align guard");
  }

  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(InsnsPerIter) * 2LL);
  Function.I64LtU();
  Require(Function.BrIf(0), "Wasm64 vec fill budget guard");

  Function.Loop(); // $page_loop (depth 0; $done is depth 1)

  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
  EmitPushEffDst();
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 1U));
  Function.I64And();
  Function.I64Sub();
  EmitDivStride();
  Function.LocalSet(WasmMemFastAddrLocal);

  EmitPushRemBytes();
  EmitDivStride();
  Function.LocalSet(WasmScratchLocal2);
  EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);

  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(InsnsPerIter));
  Function.I64DivU();
  Function.LocalSet(WasmScratchLocal2);
  EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);

  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(2);
  Function.I64LtU();
  Require(Function.BrIf(1), "Wasm64 vec fill page chunk < 2 iters");

  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(1);
  Function.I64Sub();
  Function.LocalTee(WasmMemFastAddrLocal);
  Function.LocalSet(WasmScratchLocal0);

  Function.LocalGet(WasmMemFastAddrLocal);
  EmitMulStride();
  Function.LocalSet(WasmScratchLocal1);

  // Inline pure-store `(Perms & 2) == 2 && EntryEpoch == CurrentEpoch` probe.
  {
    constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
    constexpr uint32_t Scale = 5;
    constexpr uint32_t Unit = 1u << Scale;
    constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
    constexpr uint32_t PermRead = 1u;
    constexpr uint32_t PermWrite = 2u;
    static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
    static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                  offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));

    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Eqz();
    Require(Function.BrIf(1), "Wasm64 vec fill null cache");

    EmitPushEffDst();
    Function.LocalTee(WasmScratchLocal2);
    Function.I64Const(WasmMemoryPageShift - Scale);
    Function.I64ShrU();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
    Function.I64ShrU();
    Function.I64Xor();
    Function.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
    Function.I64And();
    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Add();
    Function.LocalTee(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)),
            "Wasm64 vec fill dst load perms");
    Function.I64Const(static_cast<int64_t>(EpochMask | PermWrite));
    Function.I64And();
    Function.LocalGet(WasmMemorySeqReadTagLocal);
    Function.I64Const(static_cast<int64_t>(PermRead ^ PermWrite));
    Function.I64Xor();
    Function.I64Ne();
    Require(Function.BrIf(1), "Wasm64 vec fill dst write-perm/epoch miss");

    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage)),
            "Wasm64 vec fill dst load GuestPage");
    Function.I64Sub();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Sub();
    Function.I64GtU();
    Require(Function.BrIf(1), "Wasm64 vec fill dst page/span miss");

    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta)),
            "Wasm64 vec fill dst load HostDelta");
    Function.I64Add();
    Function.LocalSet(WasmMemFastValLocal);
  }

  EmitVectorFillBurstLoop(Function, Plan, WasmMemFastValLocal, WasmScratchLocal0);

  if (Shape == FillShape::IndexedCmpImm) {
    Function.LocalGet(CtrlLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Add();
    Function.LocalSet(CtrlLocal);
  } else {
    Function.LocalGet(DstLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Add();
    Function.LocalSet(DstLocal);
    if (Shape == FillShape::Countdown) {
      Function.LocalGet(CtrlLocal);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Sub();
      Function.LocalSet(CtrlLocal);
    }
  }

  Function.LocalGet(WasmBudgetLocal);
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(static_cast<int64_t>(InsnsPerIter));
  Function.I64Mul();
  Function.I64Sub();
  Function.LocalSet(WasmBudgetLocal);

  EmitPushRemBytes();
  Function.I64Const(static_cast<int64_t>(StrideBytes) * 2LL);
  Function.I64GeU();
  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(InsnsPerIter) * 2LL);
  Function.I64GeU();
  Function.I32And();
  Require(Function.BrIfLikely(0), "Wasm64 vec fill outer page loop");

  Function.End(); // End Loop($page_loop)
  Function.End(); // End Block($done)
}

// Z2 W350: 2-stream RMW contiguous 16B integer/bitwise SIMD vector arithmetic
// burst prefix (`dst[i] = dst[i] op src[i]`, N in [2, 4], Shape A/B/C).
//
// CRITICAL PERM RULE: Because `dst` is BOTH read and written (true RMW),
// `dst` MUST call strict `WasmFastMemKind::ProbeWriteSpan` (`(Perms & 3) == 3`,
// rejecting W-only Perms=2, RO Perms=1, evicted/SMC Perms=0, stale epoch!).
// `src` calls `WasmFastMemKind::ProbeReadSpan` (`(Perms & 1) == 1`).
// Uses exact Phase 1 (loads) -> Phase 2 (ALU) -> Phase 3 (stores) per iteration,
// exact per-stream alignment (#GP-before-#PF only when OP_WASMCHECKALIGNMENT
// is present), >= 1 exact tail iteration, exact budget/IRQ, and zero-mutation
// fallback. (FP ops intentionally excluded for MXCSR/NaN safety.)
void EmitVectorArithBurstLoopPrefix(LoweringContext& Context, IR::Ref Block) {
#ifdef WAFEX_ENABLE_VEC_ARITH_BURST
  if (!Context.FastMem || !Context.HasHoistedPageCache ||
      !Context.HasLocalBudget || Context.GuestAddressSize != IR::OpSize::i64Bit) {
    return;
  }
  const uint32_t InsnsPerIter = Context.CurrentBlockGuestInsns;
  if (InsnsPerIter == 0U) {
    return;
  }
  auto& IR = Context.IR;
  auto IsGPR = IsBurstGPR;
  auto IsFPR = IsBurstFPR;
  auto TryConst64 = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept { return TryBurstConst64(IR, W, Out); };
  BurstAddrTracker<16> Tracker;
  auto LookupExpr = [&](Register Reg) noexcept { return Tracker.Lookup(Reg); };
  auto InvalidateExpr = [&](Register Clobbered) noexcept { Tracker.Invalidate(Clobbered); };
  auto SetExpr = [&](Register Dst, Register Base, Register Idx, uint64_t Off) noexcept { return Tracker.Set(Dst, Base, Idx, Off); };
  auto ResolveAddr = [&](Register Reg, Register ExtraIdx, uint64_t ExtraOff,
                         Register& OutBase, Register& OutIdx, uint64_t& OutOff) noexcept { return Tracker.Resolve(Reg, ExtraIdx, ExtraOff, OutBase, OutIdx, OutOff); };

  struct MemItem {
    Register Base {Register::Invalid()};
    Register Index {Register::Invalid()};
    Register Xmm {Register::Invalid()};
    uint64_t Off {0};
  };
  struct AluItem {
    Register Out {Register::Invalid()};
    Register V1 {Register::Invalid()};
    Register V2 {Register::Invalid()};
    VectorArithOpKind Kind {VectorArithOpKind::VAdd};
    uint8_t ElemBytes {4};
  };
  struct AlignEntry {
    Register Base {Register::Invalid()};
    Register Index {Register::Invalid()};
    uint32_t Mask {0};
  };
  struct AddUpdate {
    Register Out {Register::Invalid()};
    Register Src {Register::Invalid()};
    uint64_t Imm {0};
    IR::OpSize Size {IR::OpSize::i64Bit};
  };

  std::array<MemItem, kVecArithMaxOps * 2> Loads {};
  std::array<AluItem, kVecArithMaxOps> Alus {};
  std::array<MemItem, kVecArithMaxOps> Stores {};
  std::array<AlignEntry, 4> Aligns {};
  std::array<AddUpdate, 4> AddUpdates {};
  uint32_t NumLoads = 0, NumAlus = 0, NumStores = 0, AlignCount = 0, AddCount = 0;

  Register SubOut {Register::Invalid()}, SubSrc1 {Register::Invalid()}, SubSrc2Reg {Register::Invalid()}, SubAssignedReg {Register::Invalid()};
  uint64_t SubImm = 0;
  bool SubHasImm = false, SubIsCmpOnly = false, SawSub = false, SawCondJump = false;
  IR::OpSize SubSize {IR::OpSize::i64Bit};
  IR::CondClass JumpCond {};

  Register AfXorDst {Register::Invalid()}, AfXorSrc1 {Register::Invalid()}, AfXorSrc2 {Register::Invalid()};
  uint64_t AfXorImm = 0;
  bool AfXorHasImm = false, AfXorSeen = false, AfXorConsumed = false;
  IR::OpSize AfXorSize {IR::OpSize::i64Bit};
  uint32_t CarryInvertCount = 0;

  for (auto [Node, Op] : IR.GetCode(Block)) {
    switch (Op->Op) {
    case IR::OP_BEGINBLOCK:
    case IR::OP_ENDBLOCK:
    case IR::OP_GUESTOPCODE:
    case IR::OP_INVALIDATEFLAGS:
    case IR::OP_INLINECONSTANT:
    case IR::OP_CONSTANT:
    case IR::OP_LOADREGISTER:
    case IR::OP_STOREPF:
    case IR::OP_PREFETCH:
      continue;
    case IR::OP_STOREAF: {
      if (SawCondJump) return;
      if (AfXorSeen && !AfXorConsumed) {
        const auto* SAF = IR.GetOp<IR::IROp_StoreAF>(Node);
        if (SAF && Operand(SAF->Value) == AfXorDst) AfXorConsumed = true;
      }
      continue;
    }
    case IR::OP_CARRYINVERT: {
      if (SawCondJump) return;
      if (SawSub) ++CarryInvertCount;
      continue;
    }
    case IR::OP_STOREREGISTER: {
      if (SawSub && !SawCondJump && !SubIsCmpOnly && SubHasImm) {
        const auto* SR = IR.GetOp<IR::IROp_StoreRegister>(Node);
        const Register Dst(Node);
        const Register Src = SR ? Operand(SR->Value) : Register::Invalid();
        if (Dst == SubSrc1 &&
            ((Src == SubOut) ||
             (Src.AsRegClass() == IR::RegClass::GPRFixed && Src.Reg == GuestPFRegister &&
              SubOut.AsRegClass() == IR::RegClass::GPRFixed && SubOut.Reg == GuestPFRegister))) {
          SubAssignedReg = Dst;
        }
      }
      continue;
    }
    case IR::OP_BFE: {
      if (SawCondJump) return;
      const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(Node);
      const Register Out(Node);
      if (Bfe && IsGPR(Out) && Operand(Bfe->Src) == Out && Bfe->lsb == 0 && Bfe->Width == 32) continue;
      return;
    }
    case IR::OP_WASMCHECKALIGNMENT: {
      if (SawCondJump) return;
      const auto* Al = IR.GetOp<IR::IROp_WasmCheckAlignment>(Node);
      if (!Al || Al->Alignment == 0 || Al->Alignment > 16 || (Al->Alignment & (Al->Alignment - 1U)) != 0) return;
      const Register AR = Operand(Al->Addr);
      if (!IsGPR(AR)) return;
      Register Base = Register::Invalid(), Idx = Register::Invalid();
      uint64_t Off = 0;
      if (!ResolveAddr(AR, Register::Invalid(), 0, Base, Idx, Off)) return;
      if ((Off & (static_cast<uint64_t>(Al->Alignment) - 1ULL)) != 0ULL) return;
      bool Seen = false;
      for (uint32_t I = 0; I < AlignCount; ++I) {
        if (Aligns[I].Base == Base && Aligns[I].Index == Idx) {
          Aligns[I].Mask = std::max(Aligns[I].Mask, Al->Alignment - 1U);
          Seen = true; break;
        }
      }
      if (!Seen) {
        if (AlignCount == Aligns.size()) return;
        Aligns[AlignCount++] = {Base, Idx, Al->Alignment - 1U};
      }
      continue;
    }
    case IR::OP_LOADMEM:
    case IR::OP_WASMLOADMEM: {
      if (SawCondJump || Op->Size != IR::OpSize::i128Bit || NumLoads >= Loads.size() || NumStores > 0) return;
      const auto* Ld = (Op->Op == IR::OP_LOADMEM) ? IR.GetOp<IR::IROp_LoadMem>(Node) : nullptr;
      const auto* WLd = (Op->Op == IR::OP_WASMLOADMEM) ? IR.GetOp<IR::IROp_WasmLoadMem>(Node) : nullptr;
      const IR::RegClass Cls = Ld ? Ld->Class : WLd->Class;
      const uint8_t Scale = Ld ? Ld->OffsetScale : WLd->OffsetScale;
      const IR::OrderedNodeWrapper AddrW = Ld ? Ld->Addr : WLd->Addr;
      const IR::OrderedNodeWrapper OffW = Ld ? Ld->Offset : WLd->Offset;
      if (Cls != IR::RegClass::FPR || (!OffW.IsInvalid() && Scale != 1)) return;
      uint64_t Off = 0;
      Register ExtraIdx = Register::Invalid();
      if (!TryConst64(OffW, Off)) { ExtraIdx = Operand(OffW); if (!IsGPR(ExtraIdx)) return; }
      const Register AddrR = Operand(AddrW), DstXmm(Node);
      if (!IsGPR(AddrR) || !IsFPR(DstXmm)) return;
      Register Base = Register::Invalid(), Idx = Register::Invalid();
      uint64_t ResolvedOff = 0;
      if (!ResolveAddr(AddrR, ExtraIdx, Off, Base, Idx, ResolvedOff)) return;
      Loads[NumLoads++] = {Base, Idx, DstXmm, ResolvedOff};
      continue;
    }
    case IR::OP_VADD:
    case IR::OP_VSUB:
    case IR::OP_VAND:
    case IR::OP_VOR:
    case IR::OP_VXOR:
    case IR::OP_VANDN:
    case IR::OP_VORN: {
      if (SawCondJump || SawSub || Op->Size != IR::OpSize::i128Bit || NumAlus >= kVecArithMaxOps || NumStores > 0) return;
      const Register Out(Node);
      if (!IsFPR(Out)) return;
      VectorArithOpKind Kind = VectorArithOpKind::VAdd;
      Register V1 = Register::Invalid(), V2 = Register::Invalid();
      uint8_t ElemB = 4;
      switch (Op->Op) {
      case IR::OP_VADD: {
        const auto* A = IR.GetOp<IR::IROp_VAdd>(Node);
        V1 = Operand(A->Vector1); V2 = Operand(A->Vector2);
        Kind = VectorArithOpKind::VAdd;
        ElemB = static_cast<uint8_t>(IR::OpSizeToSize(Op->ElementSize));
        break;
      }
      case IR::OP_VSUB: {
        const auto* A = IR.GetOp<IR::IROp_VSub>(Node);
        V1 = Operand(A->Vector1); V2 = Operand(A->Vector2);
        Kind = VectorArithOpKind::VSub;
        ElemB = static_cast<uint8_t>(IR::OpSizeToSize(Op->ElementSize));
        break;
      }
      case IR::OP_VAND: {
        const auto* A = IR.GetOp<IR::IROp_VAnd>(Node);
        V1 = Operand(A->Vector1); V2 = Operand(A->Vector2);
        Kind = VectorArithOpKind::VAnd;
        break;
      }
      case IR::OP_VOR: {
        const auto* A = IR.GetOp<IR::IROp_VOr>(Node);
        V1 = Operand(A->Vector1); V2 = Operand(A->Vector2);
        Kind = VectorArithOpKind::VOr;
        break;
      }
      case IR::OP_VXOR: {
        const auto* A = IR.GetOp<IR::IROp_VXor>(Node);
        V1 = Operand(A->Vector1); V2 = Operand(A->Vector2);
        Kind = VectorArithOpKind::VXor;
        break;
      }
      case IR::OP_VANDN: {
        const auto* A = IR.GetOp<IR::IROp_VAndn>(Node);
        V1 = Operand(A->Vector1); V2 = Operand(A->Vector2);
        Kind = VectorArithOpKind::VAndN;
        break;
      }
      case IR::OP_VORN: {
        const auto* A = IR.GetOp<IR::IROp_VOrn>(Node);
        V1 = Operand(A->Vector1); V2 = Operand(A->Vector2);
        Kind = VectorArithOpKind::VOrN;
        break;
      }
      default: return;
      }
      if (!IsFPR(V1) || !IsFPR(V2) || !IsValidVectorArithElemBytes(Kind, ElemB)) return;
      Alus[NumAlus++] = {Out, V1, V2, Kind, ElemB};
      continue;
    }
    case IR::OP_STOREMEM: {
      if (SawCondJump || SawSub || Op->Size != IR::OpSize::i128Bit || NumAlus < 2U || NumStores >= NumAlus) return;
      const auto* St = IR.GetOp<IR::IROp_StoreMem>(Node);
      if (!St || St->Class != IR::RegClass::FPR || (!St->Offset.IsInvalid() && St->OffsetScale != 1)) return;
      uint64_t Off = 0;
      Register ExtraIdx = Register::Invalid();
      if (!TryConst64(St->Offset, Off)) { ExtraIdx = Operand(St->Offset); if (!IsGPR(ExtraIdx)) return; }
      const Register AddrR = Operand(St->Addr), ValXmm = Operand(St->Value);
      if (!IsGPR(AddrR) || !IsFPR(ValXmm)) return;
      Register Base = Register::Invalid(), Idx = Register::Invalid();
      uint64_t ResolvedOff = 0;
      if (!ResolveAddr(AddrR, ExtraIdx, Off, Base, Idx, ResolvedOff)) return;
      Stores[NumStores++] = {Base, Idx, ValXmm, ResolvedOff};
      continue;
    }
    case IR::OP_ADD: {
      if (SawCondJump || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit)) return;
      const auto* Add = IR.GetOp<IR::IROp_Add>(Node);
      const Register Out(Node);
      if (!IsGPR(Out)) return;
      uint64_t Imm = 0;
      Register R1 = Operand(Add->Src1), R2 = Operand(Add->Src2);
      auto HandleRegPlusImm = [&](Register BaseR, uint64_t C) noexcept -> bool {
        if (Out == BaseR && LookupExpr(Out) == nullptr) {
          if (NumStores != NumAlus || NumAlus < 2U || AddCount == AddUpdates.size()) return false;
          InvalidateExpr(Out);
          AddUpdates[AddCount++] = {Out, BaseR, C, Op->Size};
          return true;
        }
        if (Op->Size != IR::OpSize::i64Bit) return false;
        Register Base = Register::Invalid(), Idx = Register::Invalid();
        uint64_t ResolvedOff = 0;
        if (!ResolveAddr(BaseR, Register::Invalid(), C, Base, Idx, ResolvedOff)) return false;
        return SetExpr(Out, Base, Idx, ResolvedOff);
      };
      if (TryConst64(Add->Src2, Imm) && IsGPR(R1)) { if (!HandleRegPlusImm(R1, Imm)) return; }
      else if (TryConst64(Add->Src1, Imm) && IsGPR(R2)) { if (!HandleRegPlusImm(R2, Imm)) return; }
      else if (Op->Size == IR::OpSize::i64Bit && IsGPR(R1) && IsGPR(R2)) {
        const auto* E1 = LookupExpr(R1);
        const auto* E2 = LookupExpr(R2);
        if (E1 && !E2 && E1->Index.AsRegClass() == IR::RegClass::Invalid) { if (!SetExpr(Out, E1->Base, R2, E1->Off)) return; }
        else if (E2 && !E1 && E2->Index.AsRegClass() == IR::RegClass::Invalid) { if (!SetExpr(Out, E2->Base, R1, E2->Off)) return; }
        else if (!E1 && !E2) { if (!SetExpr(Out, R1, R2, 0)) return; }
        else return;
      } else return;
      continue;
    }
    case IR::OP_XOR: {
      if (SawCondJump || SawSub || AfXorSeen || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit) ||
          NumAlus < 2U || NumStores != NumAlus) return;
      const auto* XorOp = IR.GetOp<IR::IROp_Xor>(Node);
      const Register Out(Node);
      const bool DstIsAF = (Out.AsRegClass() == IR::RegClass::GPRFixed && Out.Reg == GuestAFRegister);
      if (!XorOp || (!DstIsAF && !IsGPR(Out))) return;
      const Register S1 = Operand(XorOp->Src1);
      if (!IsGPR(S1)) return;
      uint64_t Imm = 0;
      if (TryConst64(XorOp->Src2, Imm)) { AfXorImm = Imm; AfXorHasImm = true; }
      else { const Register S2 = Operand(XorOp->Src2); if (!IsGPR(S2)) return; AfXorSrc2 = S2; AfXorHasImm = false; }
      InvalidateExpr(Out);
      AfXorDst = Out; AfXorSrc1 = S1; AfXorSize = Op->Size; AfXorSeen = true; AfXorConsumed = DstIsAF;
      continue;
    }
    case IR::OP_SUBNZCV:
    case IR::OP_SUBWITHFLAGS:
    case IR::OP_SUB: {
      if (SawCondJump || SawSub || (Op->Size != IR::OpSize::i64Bit && Op->Size != IR::OpSize::i32Bit) ||
          NumAlus < 2U || NumStores != NumAlus) return;
      const Register Out(Node);
      const IR::OrderedNodeWrapper S1W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src1
        : ((Op->Op == IR::OP_SUBWITHFLAGS) ? IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src1 : IR.GetOp<IR::IROp_Sub>(Node)->Src1);
      const IR::OrderedNodeWrapper S2W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src2
        : ((Op->Op == IR::OP_SUBWITHFLAGS) ? IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src2 : IR.GetOp<IR::IROp_Sub>(Node)->Src2);
      const Register S1 = Operand(S1W);
      if (!IsGPR(S1)) return;
      uint64_t Imm = 0;
      if (TryConst64(S2W, Imm)) { SubImm = Imm; SubHasImm = true; }
      else { const Register S2 = Operand(S2W); if (!IsGPR(S2)) return; SubSrc2Reg = S2; SubHasImm = false; }
      SubOut = Out; SubSrc1 = S1; SubSize = Op->Size; SubIsCmpOnly = (Op->Op == IR::OP_SUBNZCV);
      if (!SubIsCmpOnly && Out == S1) SubAssignedReg = S1;
      SawSub = true; CarryInvertCount = 0;
      continue;
    }
    case IR::OP_CONDJUMP: {
      if (SawCondJump || !SawSub || NumAlus < 2U || NumStores != NumAlus) return;
      const auto* Branch = IR.GetOp<IR::IROp_CondJump>(Node);
      if (!Branch || !Branch->FromNZCV) return;
      IR::CondClass EffCond = Branch->Cond;
      if ((CarryInvertCount & 1U) != 0U) {
        if (EffCond == IR::CondClass::ULT) EffCond = IR::CondClass::UGE;
        else if (EffCond == IR::CondClass::UGE) EffCond = IR::CondClass::ULT;
      }
      const auto SelfID = IR.WrapNode(Block).ID().Value;
      if (Branch->TrueBlock.ID().Value == SelfID &&
          (EffCond == IR::CondClass::NEQ || EffCond == IR::CondClass::ULT)) {
        JumpCond = EffCond; SawCondJump = true; continue;
      }
      if (Branch->FalseBlock.ID().Value == SelfID &&
          (EffCond == IR::CondClass::EQ || EffCond == IR::CondClass::UGE)) {
        JumpCond = (EffCond == IR::CondClass::EQ) ? IR::CondClass::NEQ : IR::CondClass::ULT;
        SawCondJump = true; continue;
      }
      return;
    }
    default:
      return;
    }
  }

  // Strictly match 2-stream RMW: NumAlus in [2,4], NumStores == NumAlus, NumLoads == 2 * NumAlus.
  if (!SawCondJump || NumAlus < 2U || NumAlus > kVecArithMaxOps ||
      NumStores != NumAlus || NumLoads != NumAlus * 2U) {
    return;
  }
  const uint32_t StrideBytes = NumAlus * kVecArithWidth;
  const Register DstReg = Stores[0].Base, DstIdx = Stores[0].Index;
  Register SrcReg = Register::Invalid(), SrcIdx = Register::Invalid();
  for (uint32_t I = 0; I < NumLoads; ++I) {
    if (Loads[I].Base != DstReg || Loads[I].Index != DstIdx) {
      if (SrcReg.AsRegClass() == IR::RegClass::Invalid) {
        SrcReg = Loads[I].Base; SrcIdx = Loads[I].Index;
      } else if (Loads[I].Base != SrcReg || Loads[I].Index != SrcIdx) {
        return;
      }
    }
  }
  if (!IsGPR(DstReg) || !IsGPR(SrcReg) || SrcReg == DstReg) return;
  if (AfXorSeen) {
    const bool DstIsAF = (AfXorDst.AsRegClass() == IR::RegClass::GPRFixed && AfXorDst.Reg == GuestAFRegister);
    if (!AfXorConsumed || AfXorSize != SubSize || AfXorHasImm != SubHasImm) return;
    if (!DstIsAF && (AfXorDst == SrcReg || AfXorDst == DstReg || AfXorDst == SrcIdx || AfXorDst == DstIdx ||
                     AfXorDst == SubSrc1 || (!SubHasImm && AfXorDst == SubSrc2Reg))) return;
    if (AfXorHasImm) { if (AfXorSrc1 != SubSrc1 || AfXorImm != SubImm) return; }
    else if (!((AfXorSrc1 == SubSrc1 && AfXorSrc2 == SubSrc2Reg) ||
               (AfXorSrc1 == SubSrc2Reg && AfXorSrc2 == SubSrc1))) return;
  }

  // Match each lane I: Store[I] at Dst+I*16 writes Alu[I].Out combining DstLoad[I] & SrcLoad[I].
  auto FindLoad = [&](Register Base, Register Idx, uint64_t Off) -> const MemItem* {
    for (uint32_t K = 0; K < NumLoads; ++K) {
      if (Loads[K].Base == Base && Loads[K].Index == Idx && Loads[K].Off == Off) return &Loads[K];
    }
    return nullptr;
  };
  VectorArithBurstPlan Plan {};
  Plan.Mode = VectorArithMode::Rmw2Stream;
  Plan.NumOps = NumAlus;
  Plan.StrideBytes = StrideBytes;
  Plan.InsnsPerIter = InsnsPerIter;
  for (uint32_t I = 0; I < NumAlus; ++I) {
    const uint64_t Off = static_cast<uint64_t>(I) * kVecArithWidth;
    if (Stores[I].Base != DstReg || Stores[I].Index != DstIdx || Stores[I].Off != Off ||
        Stores[I].Xmm != Alus[I].Out) return;
    const MemItem* DstLd = FindLoad(DstReg, DstIdx, Off);
    const MemItem* SrcLd = FindLoad(SrcReg, SrcIdx, Off);
    if (!DstLd || !SrcLd) return;
    const bool MatchOrder = (Alus[I].V1 == DstLd->Xmm && Alus[I].V2 == SrcLd->Xmm);
    if (!MatchOrder) return; // exact operand order (preserves non-commutative sub/andn/orn!)
    Plan.Lanes[I] = {
      static_cast<uint32_t>(Off),
      LocalForRegister(DstLd->Xmm),
      LocalForRegister(SrcLd->Xmm),
      LocalForRegister(Alus[I].Out),
      Alus[I].Kind,
      Alus[I].ElemBytes,
    };
  }
  for (uint32_t I = 0; I < AlignCount; ++I) {
    if (Aligns[I].Base == SrcReg && Aligns[I].Index == SrcIdx) Plan.SrcAAlignMask = std::max(Plan.SrcAAlignMask, Aligns[I].Mask);
    else if (Aligns[I].Base == DstReg && Aligns[I].Index == DstIdx) Plan.DstAlignMask = std::max(Plan.DstAlignMask, Aligns[I].Mask);
    else return;
  }
  if (!ValidateVectorArithBurstPlan(Plan)) return;

  enum class ArithShape : uint8_t { Countdown, IndexedCmpImm, PtrCmpReg };
  ArithShape Shape = ArithShape::Countdown;
  Register CtrlReg = Register::Invalid(), EndReg = Register::Invalid();
  uint64_t CmpLimit = 0;
  bool NeedModCheck = true;

  const bool IsIndexed = SrcIdx.AsRegClass() != IR::RegClass::Invalid || DstIdx.AsRegClass() != IR::RegClass::Invalid;
  if (IsIndexed) {
    if (SrcIdx.AsRegClass() == IR::RegClass::Invalid || DstIdx != SrcIdx || SrcIdx == SrcReg || SrcIdx == DstReg) return;
    if (AddCount != 1U || AddUpdates[0].Out != SrcIdx || AddUpdates[0].Src != SrcIdx || AddUpdates[0].Imm != StrideBytes) return;
    if (!SubHasImm || SubSrc1 != SrcIdx || SubOut == SrcIdx || SubImm == 0ULL || SubImm > 0x10000000ULL ||
        (JumpCond != IR::CondClass::NEQ && JumpCond != IR::CondClass::ULT)) return;
    Shape = ArithShape::IndexedCmpImm; CtrlReg = SrcIdx; CmpLimit = SubImm; NeedModCheck = (JumpCond == IR::CondClass::NEQ);
  } else {
    if (AddCount != 2U) return;
    bool SawSrcAdd = false, SawDstAdd = false;
    for (uint32_t I = 0; I < AddCount; ++I) {
      if (AddUpdates[I].Imm != StrideBytes || AddUpdates[I].Size != IR::OpSize::i64Bit) return;
      if (!SawSrcAdd && AddUpdates[I].Out == SrcReg && AddUpdates[I].Src == SrcReg) SawSrcAdd = true;
      else if (!SawDstAdd && AddUpdates[I].Out == DstReg && AddUpdates[I].Src == DstReg) SawDstAdd = true;
      else return;
    }
    if (!SawSrcAdd || !SawDstAdd) return;
    if (SubHasImm && SubAssignedReg == SubSrc1 && SubImm == StrideBytes && SubSize == IR::OpSize::i64Bit &&
        JumpCond == IR::CondClass::NEQ && SubSrc1 != SrcReg && SubSrc1 != DstReg && IsGPR(SubSrc1)) {
      Shape = ArithShape::Countdown; CtrlReg = SubSrc1; NeedModCheck = true;
    } else if (!SubHasImm && SubAssignedReg != SubSrc1 && SubSize == IR::OpSize::i64Bit &&
               (SubSrc1 == SrcReg || SubSrc1 == DstReg) && SubSrc2Reg != SrcReg && SubSrc2Reg != DstReg && IsGPR(SubSrc2Reg) &&
               (JumpCond == IR::CondClass::NEQ || JumpCond == IR::CondClass::ULT)) {
      Shape = ArithShape::PtrCmpReg; CtrlReg = SubSrc1; EndReg = SubSrc2Reg; NeedModCheck = (JumpCond == IR::CondClass::NEQ);
    } else return;
  }

  auto& Function = Context.Function;
  const uint32_t SrcLocal = LocalForRegister(SrcReg), DstLocal = LocalForRegister(DstReg);
  const uint32_t CtrlLocal = LocalForRegister(CtrlReg);
  const uint32_t EndLocal = (Shape == ArithShape::PtrCmpReg) ? LocalForRegister(EndReg) : UINT32_MAX;
  const uint32_t StrideShift = (StrideBytes == 64U) ? 6U : ((StrideBytes == 32U) ? 5U : 0U);
  auto EmitPushEffSrc = [&]() { Function.LocalGet(SrcLocal); if (Shape == ArithShape::IndexedCmpImm) { Function.LocalGet(CtrlLocal); Function.I64Add(); } };
  auto EmitPushEffDst = [&]() { Function.LocalGet(DstLocal); if (Shape == ArithShape::IndexedCmpImm) { Function.LocalGet(CtrlLocal); Function.I64Add(); } };
  auto EmitPushRemBytes = [&]() {
    if (Shape == ArithShape::Countdown) Function.LocalGet(CtrlLocal);
    else if (Shape == ArithShape::IndexedCmpImm) { Function.I64Const(static_cast<int64_t>(CmpLimit)); Function.LocalGet(CtrlLocal); Function.I64Sub(); }
    else { Function.LocalGet(EndLocal); Function.LocalGet(CtrlLocal); Function.I64Sub(); }
  };
  auto EmitDivStride = [&]() { EmitBurstDivStride(Function, StrideBytes, StrideShift); };
  auto EmitMulStride = [&]() { EmitBurstMulStride(Function, StrideBytes, StrideShift); };
  auto EmitMinInto = [&](uint32_t DstL, uint32_t OtherL) { EmitBurstMinInto(Function, DstL, OtherL); };

  (void)Function.Block(); // $done
  if (Shape == ArithShape::IndexedCmpImm) {
    Function.LocalGet(CtrlLocal); Function.I64Const(static_cast<int64_t>(CmpLimit)); Function.I64GeU();
    Require(Function.BrIf(0), "Wasm64 vec arith idx >= Limit guard");
  } else if (Shape == ArithShape::PtrCmpReg) {
    Function.LocalGet(CtrlLocal); Function.LocalGet(EndLocal); Function.I64GeU();
    Require(Function.BrIf(0), "Wasm64 vec arith ptr >= EndReg guard");
  }
  EmitPushRemBytes(); Function.I64Const(static_cast<int64_t>(StrideBytes) * 2LL); Function.I64LtU();
  EmitPushRemBytes(); Function.I64Const(0x10000000ULL); Function.I64GeU();
  Function.I32Or(); Require(Function.BrIf(0), "Wasm64 vec arith RemBytes guard");
  if (NeedModCheck) {
    EmitPushRemBytes();
    if (StrideShift != 0U) { Function.I64Const(static_cast<int64_t>(StrideBytes - 1U)); Function.I64And(); }
    else { Function.I64Const(static_cast<int64_t>(StrideBytes)); Function.I64RemU(); }
    Function.I64Eqz(); Function.I32Eqz(); Require(Function.BrIf(0), "Wasm64 vec arith modulo guard");
  }
  if (Plan.SrcAAlignMask != 0U) {
    EmitPushEffSrc(); Function.I64Const(static_cast<int64_t>(Plan.SrcAAlignMask)); Function.I64And();
    Function.I64Eqz(); Function.I32Eqz(); Require(Function.BrIf(0), "Wasm64 vec arith src align guard");
  }
  if (Plan.DstAlignMask != 0U) {
    EmitPushEffDst(); Function.I64Const(static_cast<int64_t>(Plan.DstAlignMask)); Function.I64And();
    Function.I64Eqz(); Function.I32Eqz(); Require(Function.BrIf(0), "Wasm64 vec arith dst align guard");
  }
  Function.LocalGet(WasmBudgetLocal); Function.I64Const(static_cast<int64_t>(InsnsPerIter) * 2LL); Function.I64LtU();
  Require(Function.BrIf(0), "Wasm64 vec arith budget guard");

  Function.Loop(); // $page_loop
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize)); EmitPushEffSrc(); Function.I64Const(4095); Function.I64And(); Function.I64Sub(); EmitDivStride(); Function.LocalSet(WasmMemFastAddrLocal);
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize)); EmitPushEffDst(); Function.I64Const(4095); Function.I64And(); Function.I64Sub(); EmitDivStride(); Function.LocalSet(WasmScratchLocal2); EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);
  EmitPushRemBytes(); EmitDivStride(); Function.LocalSet(WasmScratchLocal2); EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);
  Function.LocalGet(WasmBudgetLocal); Function.I64Const(static_cast<int64_t>(InsnsPerIter)); Function.I64DivU(); Function.LocalSet(WasmScratchLocal2); EmitMinInto(WasmMemFastAddrLocal, WasmScratchLocal2);
  Function.LocalGet(WasmMemFastAddrLocal); Function.I64Const(2); Function.I64LtU(); Require(Function.BrIf(1), "Wasm64 vec arith chunk < 2");
  Function.LocalGet(WasmMemFastAddrLocal); Function.I64Const(1); Function.I64Sub(); Function.LocalTee(WasmMemFastAddrLocal); Function.LocalSet(WasmScratchLocal0);
  Function.LocalGet(WasmMemFastAddrLocal); EmitMulStride(); Function.LocalSet(WasmScratchLocal1);

  // Independent Read probe on src
  EmitPushEffSrc(); Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize)); Function.LocalGet(WasmScratchLocal1); Function.I64Sub();
  Function.LocalGet(WasmPageCacheLocal); Function.LocalGet(WasmMemorySeqReadTagLocal);
  Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeReadSpan, 0);
  Function.LocalTee(WasmMemFastPtrLocal); Function.I64Eqz(); Require(Function.BrIf(1), "Wasm64 vec arith src read miss");

  // CRITICAL: STRICT RW (Perms & 3 == 3) ProbeWriteSpan on RMW dst (rejects W-only perm=2!)
  EmitPushEffDst(); Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize)); Function.LocalGet(WasmScratchLocal1); Function.I64Sub();
  Function.LocalGet(WasmPageCacheLocal); Function.LocalGet(WasmMemorySeqReadTagLocal);
  Context.FastMem->EmitCall(Function, WasmFastMemKind::ProbeWriteSpan, 0);
  Function.LocalTee(WasmMemFastValLocal); Function.I64Eqz(); Require(Function.BrIf(1), "Wasm64 vec arith dst strict RW miss");

  EmitVectorArithBurstLoop(Function, Plan, WasmMemFastPtrLocal, UINT32_MAX, WasmMemFastValLocal, WasmScratchLocal0);

  if (Shape == ArithShape::IndexedCmpImm) {
    Function.LocalGet(CtrlLocal); Function.LocalGet(WasmScratchLocal1); Function.I64Add(); Function.LocalSet(CtrlLocal);
  } else {
    Function.LocalGet(SrcLocal); Function.LocalGet(WasmScratchLocal1); Function.I64Add(); Function.LocalSet(SrcLocal);
    Function.LocalGet(DstLocal); Function.LocalGet(WasmScratchLocal1); Function.I64Add(); Function.LocalSet(DstLocal);
    if (Shape == ArithShape::Countdown) { Function.LocalGet(CtrlLocal); Function.LocalGet(WasmScratchLocal1); Function.I64Sub(); Function.LocalSet(CtrlLocal); }
  }
  Function.LocalGet(WasmBudgetLocal); Function.LocalGet(WasmMemFastAddrLocal); Function.I64Const(static_cast<int64_t>(InsnsPerIter)); Function.I64Mul(); Function.I64Sub(); Function.LocalSet(WasmBudgetLocal);
  EmitPushRemBytes(); Function.I64Const(static_cast<int64_t>(StrideBytes) * 2LL); Function.I64GeU();
  Function.LocalGet(WasmBudgetLocal); Function.I64Const(static_cast<int64_t>(InsnsPerIter) * 2LL); Function.I64GeU();
  Function.I32And(); Require(Function.BrIfLikely(0), "Wasm64 vec arith outer page loop");
  Function.End(); // End Loop($page_loop)
  Function.End(); // End Block($done)
}
#else
  (void)Context;
  (void)Block;
#endif
}

// Z3 W398: 2-block [H, H+1] SSE2 memchr burst prefix (matches search.asm:283-294 & 1177-1188,
// plus Countdown and PtrLimit latch variants).
// Eliminates 2-slot MRU ping-pong, hoists loop-invariant 16B needle vector once per call,
// probes each 4 KiB page once (inline read-only TLB check), and runs a 4x-unrolled 64B/iter
// SIMD inner loop with exact chunk refinement and tail reservation for [H, H+1].
void EmitVectorSearchBurstLoopPrefix(LoweringContext& Context, IR::Ref HeaderBlock, IR::Ref LatchBlock,
                                     uint32_t InsnsPerIter, uint32_t BudgetReserve) {
  if (!Context.FastMem || !Context.HasHoistedPageCache ||
      !Context.HasLocalBudget || Context.GuestAddressSize != IR::OpSize::i64Bit ||
      (Context.SystemImports && Context.SystemImports->DirectFlatGuestMemory) ||
      InsnsPerIter == 0U || BudgetReserve < InsnsPerIter) {
    return;
  }

  auto& IR = Context.IR;
  auto IsGPR = IsBurstGPR;
  auto IsFPR = IsBurstFPR;
  auto VecOperand = [&](IR::OrderedNodeWrapper W) noexcept -> Register {
    if (W.IsInvalid()) { return Register::Invalid(); }
    return W.IsImmediate() ? Register(W) : Register(IR.GetNode(W));
  };
  auto TryConst64 = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept -> bool {
    if (TryBurstConst64(IR, W, Out)) {
      return true;
    }
    if (W.IsInvalid() || W.IsImmediate()) {
      return false;
    }
    const auto* H = IR.GetOp<IR::IROp_Header>(W);
    if (H->Op == IR::OP_INLINEENTRYPOINTOFFSET) {
      const auto* EO = IR.GetOp<IR::IROp_InlineEntrypointOffset>(W);
      if (!EO) { return false; }
      uint64_t Target = Context.GuestEntry + static_cast<uint64_t>(EO->Offset);
      if (H->Size == IR::OpSize::i32Bit) { Target &= 0xffff'ffffULL; }
      else if (H->Size != IR::OpSize::i64Bit) { return false; }
      Out = Target;
      return true;
    }
    if (H->Op == IR::OP_ENTRYPOINTOFFSET) {
      const auto* EO = IR.GetOp<IR::IROp_EntrypointOffset>(W);
      if (!EO) { return false; }
      uint64_t Target = Context.GuestEntry + static_cast<uint64_t>(EO->Offset);
      if (H->Size == IR::OpSize::i32Bit) { Target &= 0xffff'ffffULL; }
      else if (H->Size != IR::OpSize::i64Bit) { return false; }
      Out = Target;
      return true;
    }
    return false;
  };

  struct SearchLoad {
    Register DstXmm {Register::Invalid()};
    Register Base {Register::Invalid()};
    bool BaseIsConst {false};
    uint64_t ConstAddr {0};
    uint64_t Off {0};
  };

  struct ConstBinding {
    bool Valid {false};
    Register Reg {Register::Invalid()};
    uint64_t Val {0};
  };
  std::array<ConstBinding, 8> Consts {};
  uint32_t ConstCount = 0;
  auto SetConst = [&](Register R, uint64_t V) noexcept {
    for (uint32_t I = 0; I < ConstCount; ++I) {
      if (Consts[I].Valid && Consts[I].Reg == R) { Consts[I].Val = V; return; }
    }
    if (ConstCount < Consts.size()) { Consts[ConstCount++] = {true, R, V}; }
  };
  auto ClearConst = [&](Register R) noexcept {
    for (uint32_t I = 0; I < ConstCount; ++I) {
      if (Consts[I].Valid && Consts[I].Reg == R) { Consts[I].Valid = false; }
    }
  };
  auto LookupConst = [&](Register R, uint64_t& Out) noexcept -> bool {
    for (uint32_t I = 0; I < ConstCount; ++I) {
      if (Consts[I].Valid && Consts[I].Reg == R) { Out = Consts[I].Val; return true; }
    }
    return false;
  };

  BurstAddrTracker<16> HeaderTracker;
  std::array<SearchLoad, 2> Loads {};
  uint32_t NumLoads = 0;
  bool SawVCmpEq = false;
  Register VCmpDst {Register::Invalid()};
  bool SawVCmpLtZ = false;
  Register VCmpLtZDst {Register::Invalid()};
  bool SawMask = false;
  Register MaskReg {Register::Invalid()};
  bool SawMaskTest = false;
  bool SawHeaderCondJump = false;
  std::array<std::optional<Register>, 16> HeaderWrittenGPRs {};
  uint32_t HeaderWrittenCount = 0;
  auto RecordHeaderWrite = [&](Register R) noexcept -> bool {
    if (!IsGPR(R)) { return true; }
    for (uint32_t I = 0; I < HeaderWrittenCount; ++I) {
      if (HeaderWrittenGPRs[I] == R) { return true; }
    }
    if (HeaderWrittenCount >= HeaderWrittenGPRs.size()) { return false; }
    HeaderWrittenGPRs[HeaderWrittenCount++] = R;
    return true;
  };

  const uint32_t HeaderID = IR.WrapNode(HeaderBlock).ID().Value;
  const uint32_t LatchID = IR.WrapNode(LatchBlock).ID().Value;

  // --- Phase 1: Parse HeaderBlock [H] ---
  for (auto [Node, Op] : IR.GetCode(HeaderBlock)) {
    switch (Op->Op) {
    case IR::OP_BEGINBLOCK:
    case IR::OP_ENDBLOCK:
    case IR::OP_GUESTOPCODE:
    case IR::OP_INVALIDATEFLAGS:
    case IR::OP_INLINECONSTANT:
    case IR::OP_INLINEENTRYPOINTOFFSET:
    case IR::OP_STOREPF:
    case IR::OP_STOREAF:
      continue;
    case IR::OP_ENTRYPOINTOFFSET: {
      if (SawHeaderCondJump) { return; }
      const auto* EO = IR.GetOp<IR::IROp_EntrypointOffset>(Node);
      if (!EO) { return; }
      uint64_t Target = Context.GuestEntry + static_cast<uint64_t>(EO->Offset);
      if (Op->Size == IR::OpSize::i32Bit) { Target &= 0xffff'ffffULL; }
      else if (Op->Size != IR::OpSize::i64Bit) { return; }
      const Register Out(Node);
      if (IsGPR(Out)) {
        HeaderTracker.Invalidate(Out);
        SetConst(Out, Target);
        if (!RecordHeaderWrite(Out)) { return; }
      }
      continue;
    }
    case IR::OP_LOADREGISTER: {
      if (SawHeaderCondJump) { return; }
      const Register Out(Node);
      if (IsGPR(Out)) {
        HeaderTracker.Invalidate(Out);
        ClearConst(Out);
        if (!RecordHeaderWrite(Out)) { return; }
      }
      continue;
    }
    case IR::OP_XOR: {
      if (SawHeaderCondJump) { return; }
      const Register Out(Node);
      if (Out.AsRegClass() == IR::RegClass::GPRFixed && Out.Reg == GuestAFRegister) {
        continue;
      }
      return;
    }
    case IR::OP_CONSTANT: {
      if (SawHeaderCondJump) { return; }
      const auto* C = IR.GetOp<IR::IROp_Constant>(Node);
      if (!C) { return; }
      const Register Out(Node);
      if (IsGPR(Out)) {
        HeaderTracker.Invalidate(Out);
        SetConst(Out, C->Constant);
        if (!RecordHeaderWrite(Out)) { return; }
      }
      continue;
    }
    case IR::OP_COPY: {
      if (SawHeaderCondJump) { return; }
      const auto* Cp = IR.GetOp<IR::IROp_Copy>(Node);
      const Register Out(Node);
      if (!Cp || !IsGPR(Out)) { return; }
      const Register Src = Operand(Cp->Source);
      if (!IsGPR(Src)) { return; }
      HeaderTracker.Invalidate(Out);
      ClearConst(Out);
      uint64_t CV = 0;
      if (LookupConst(Src, CV)) { SetConst(Out, CV); }
      if (!RecordHeaderWrite(Out)) { return; }
      continue;
    }
    case IR::OP_BFE: {
      if (SawHeaderCondJump) { return; }
      const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(Node);
      const Register Out(Node);
      if (!Bfe || !IsGPR(Out) || Operand(Bfe->Src) != Out || Bfe->lsb != 0 || Bfe->Width != 32) {
        return;
      }
      HeaderTracker.Invalidate(Out);
      ClearConst(Out);
      if (!RecordHeaderWrite(Out)) { return; }
      continue;
    }
    case IR::OP_ADD: {
      if (SawHeaderCondJump || Op->Size != IR::OpSize::i64Bit || SawVCmpEq) { return; }
      const auto* Add = IR.GetOp<IR::IROp_Add>(Node);
      const Register Out(Node);
      if (!Add || !IsGPR(Out)) { return; }
      const Register R1 = Operand(Add->Src1);
      const Register R2 = Operand(Add->Src2);
      uint64_t Imm = 0;
      if (TryConst64(Add->Src2, Imm) && IsGPR(R1)) {
        Register Base = Register::Invalid(), Idx = Register::Invalid();
        uint64_t Off = 0;
        if (!HeaderTracker.Resolve(R1, Register::Invalid(), Imm, Base, Idx, Off) ||
            Idx.AsRegClass() != IR::RegClass::Invalid) {
          return;
        }
        uint64_t BaseConst = 0;
        if (LookupConst(Base, BaseConst)) {
          HeaderTracker.Invalidate(Out);
          SetConst(Out, BaseConst + Off);
        } else {
          ClearConst(Out);
          if (!HeaderTracker.Set(Out, Base, Register::Invalid(), Off)) { return; }
        }
        if (!RecordHeaderWrite(Out)) { return; }
        continue;
      }
      if (TryConst64(Add->Src1, Imm) && IsGPR(R2)) {
        Register Base = Register::Invalid(), Idx = Register::Invalid();
        uint64_t Off = 0;
        if (!HeaderTracker.Resolve(R2, Register::Invalid(), Imm, Base, Idx, Off) ||
            Idx.AsRegClass() != IR::RegClass::Invalid) {
          return;
        }
        uint64_t BaseConst = 0;
        if (LookupConst(Base, BaseConst)) {
          HeaderTracker.Invalidate(Out);
          SetConst(Out, BaseConst + Off);
        } else {
          ClearConst(Out);
          if (!HeaderTracker.Set(Out, Base, Register::Invalid(), Off)) { return; }
        }
        if (!RecordHeaderWrite(Out)) { return; }
        continue;
      }
      return;
    }
    case IR::OP_LOADMEM:
    case IR::OP_WASMLOADMEM:
    case IR::OP_LOADMEMTSO:
    case IR::OP_WASMLOADMEMTSO: {
      if (SawHeaderCondJump || Op->Size != IR::OpSize::i128Bit || NumLoads >= 2U || SawVCmpEq) {
        return;
      }
      IR::RegClass Cls = IR::RegClass::Invalid;
      IR::OrderedNodeWrapper AddrW {};
      IR::OrderedNodeWrapper OffW {};
      uint8_t Scale = 1;
      if (Op->Op == IR::OP_LOADMEM) {
        const auto* Ld = IR.GetOp<IR::IROp_LoadMem>(Node);
        Cls = Ld->Class; AddrW = Ld->Addr; OffW = Ld->Offset; Scale = Ld->OffsetScale;
      } else if (Op->Op == IR::OP_WASMLOADMEM) {
        const auto* Ld = IR.GetOp<IR::IROp_WasmLoadMem>(Node);
        Cls = Ld->Class; AddrW = Ld->Addr; OffW = Ld->Offset; Scale = Ld->OffsetScale;
      } else if (Op->Op == IR::OP_LOADMEMTSO) {
        const auto* Ld = IR.GetOp<IR::IROp_LoadMemTSO>(Node);
        Cls = Ld->Class; AddrW = Ld->Addr; OffW = Ld->Offset; Scale = Ld->OffsetScale;
      } else {
        const auto* Ld = IR.GetOp<IR::IROp_WasmLoadMemTSO>(Node);
        Cls = Ld->Class; AddrW = Ld->Addr; OffW = Ld->Offset; Scale = Ld->OffsetScale;
      }
      if (Cls != IR::RegClass::FPR || (!OffW.IsInvalid() && Scale != 1)) { return; }
      const Register DstXmm(Node);
      if (!IsFPR(DstXmm)) { return; }
      uint64_t Off = 0;
      if (!TryConst64(OffW, Off)) { return; }
      uint64_t DirectConst = 0;
      if (TryConst64(AddrW, DirectConst)) {
        Loads[NumLoads++] = {DstXmm, Register::Invalid(), true, DirectConst + Off, 0};
        continue;
      }
      const Register AddrR = VecOperand(AddrW);
      if (!IsGPR(AddrR)) { return; }
      uint64_t BaseConst = 0;
      if (LookupConst(AddrR, BaseConst)) {
        Loads[NumLoads++] = {DstXmm, Register::Invalid(), true, BaseConst + Off, 0};
        continue;
      }
      Register Base = Register::Invalid(), Idx = Register::Invalid();
      uint64_t ResolvedOff = 0;
      if (!HeaderTracker.Resolve(AddrR, Register::Invalid(), Off, Base, Idx, ResolvedOff) ||
          Idx.AsRegClass() != IR::RegClass::Invalid) {
        return;
      }
      if (LookupConst(Base, BaseConst)) {
        Loads[NumLoads++] = {DstXmm, Register::Invalid(), true, BaseConst + ResolvedOff, 0};
      } else {
        Loads[NumLoads++] = {DstXmm, Base, false, 0, ResolvedOff};
      }
      continue;
    }
    case IR::OP_VCMPEQ: {
      if (SawHeaderCondJump || SawVCmpEq || NumLoads != 2U ||
          Op->Size != IR::OpSize::i128Bit || Op->ElementSize != IR::OpSize::i8Bit) {
        return;
      }
      const auto* Cmp = IR.GetOp<IR::IROp_VCMPEQ>(Node);
      const Register Dst(Node);
      if (!Cmp || !IsFPR(Dst)) { return; }
      const Register V1 = VecOperand(Cmp->Vector1);
      const Register V2 = VecOperand(Cmp->Vector2);
      const bool MatchFwd = (V1 == Loads[0].DstXmm && V2 == Loads[1].DstXmm);
      const bool MatchRev = (V1 == Loads[1].DstXmm && V2 == Loads[0].DstXmm);
      if (!MatchFwd && !MatchRev) { return; }
      VCmpDst = Dst;
      SawVCmpEq = true;
      continue;
    }
    case IR::OP_VCMPLTZ: {
      // x86 pmovmskb lowers to VCMPLTZ(v, i8) -> VSignBitMask(s, i8);
      // bitmask(vcmpltz(v, i8), i8) == bitmask(v, i8).
      if (SawHeaderCondJump || !SawVCmpEq || SawVCmpLtZ || SawMask ||
          Op->Size != IR::OpSize::i128Bit || Op->ElementSize != IR::OpSize::i8Bit) {
        return;
      }
      const auto* LtZ = IR.GetOp<IR::IROp_VCMPLTZ>(Node);
      const Register Dst(Node);
      if (!LtZ || !IsFPR(Dst) || VecOperand(LtZ->Vector) != VCmpDst) {
        return;
      }
      VCmpLtZDst = Dst;
      SawVCmpLtZ = true;
      continue;
    }
    case IR::OP_VSIGNBITMASK: {
      if (SawHeaderCondJump || !SawVCmpEq || SawMask || Op->Size != IR::OpSize::i32Bit) {
        return;
      }
      const auto* M = IR.GetOp<IR::IROp_VSignBitMask>(Node);
      const Register Dst(Node);
      if (!M || M->VectorSize != IR::OpSize::i128Bit || M->LaneSize != IR::OpSize::i8Bit || !IsGPR(Dst)) {
        return;
      }
      const Register SrcV = VecOperand(M->Vector);
      const bool MatchSrc = (SrcV == VCmpDst) || (SawVCmpLtZ && SrcV == VCmpLtZDst);
      if (!MatchSrc) {
        return;
      }
      HeaderTracker.Invalidate(Dst);
      ClearConst(Dst);
      if (!RecordHeaderWrite(Dst)) { return; }
      MaskReg = Dst;
      SawMask = true;
      continue;
    }
    case IR::OP_TESTNZ:
    case IR::OP_TESTZ:
    case IR::OP_ANDWITHFLAGS: {
      if (SawHeaderCondJump || !SawMask || SawMaskTest) { return; }
      IR::OrderedNodeWrapper S1W {}, S2W {};
      if (Op->Op == IR::OP_TESTNZ) {
        const auto* T = IR.GetOp<IR::IROp_TestNZ>(Node);
        S1W = T->Src1; S2W = T->Src2;
      } else if (Op->Op == IR::OP_TESTZ) {
        const auto* T = IR.GetOp<IR::IROp_TestZ>(Node);
        S1W = T->Src1; S2W = T->Src2;
      } else {
        const auto* T = IR.GetOp<IR::IROp_AndWithFlags>(Node);
        S1W = T->Src1; S2W = T->Src2;
        const Register Out(Node);
        if (IsGPR(Out)) {
          HeaderTracker.Invalidate(Out);
          ClearConst(Out);
          if (!RecordHeaderWrite(Out)) { return; }
        }
      }
      if (VecOperand(S1W) != MaskReg || VecOperand(S2W) != MaskReg) { return; }
      SawMaskTest = true;
      continue;
    }
    case IR::OP_SUBNZCV:
    case IR::OP_SUBWITHFLAGS: {
      if (SawHeaderCondJump || !SawMask || SawMaskTest) { return; }
      const IR::OrderedNodeWrapper S1W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src1
        : IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src1;
      const IR::OrderedNodeWrapper S2W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src2
        : IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src2;
      uint64_t Imm = 0;
      if (VecOperand(S1W) != MaskReg || !TryConst64(S2W, Imm) || Imm != 0ULL) {
        return;
      }
      if (Op->Op == IR::OP_SUBWITHFLAGS) {
        const Register Out(Node);
        if (IsGPR(Out)) {
          HeaderTracker.Invalidate(Out);
          ClearConst(Out);
          if (!RecordHeaderWrite(Out)) { return; }
        }
      }
      SawMaskTest = true;
      continue;
    }
    case IR::OP_CONDJUMP: {
      if (SawHeaderCondJump || !SawMask) { return; }
      const auto* Br = IR.GetOp<IR::IROp_CondJump>(Node);
      if (!Br) { return; }
      if (Br->FromNZCV) {
        if (!SawMaskTest) { return; }
      } else {
        // BranchFoldingPass folds OP_TESTNZ(mask, mask) + CondJump(FromNZCV=true) into
        // CondJump(FromNZCV=false, CompareSize=i32|i64, Cmp1=mask, Cmp2=0).
        if (SawMaskTest ||
            (Br->CompareSize != IR::OpSize::i32Bit && Br->CompareSize != IR::OpSize::i64Bit)) {
          return;
        }
        uint64_t ZeroImm = 0;
        const bool Cmp1Zero = TryConst64(Br->Cmp1, ZeroImm) && ZeroImm == 0ULL && VecOperand(Br->Cmp2) == MaskReg;
        const bool Cmp2Zero = TryConst64(Br->Cmp2, ZeroImm) && ZeroImm == 0ULL && VecOperand(Br->Cmp1) == MaskReg;
        if (!Cmp1Zero && !Cmp2Zero) { return; }
      }
      const bool FallthroughEq = (Br->TrueBlock.ID().Value == LatchID && Br->Cond == IR::CondClass::EQ);
      const bool ExitNeq = (Br->FalseBlock.ID().Value == LatchID && Br->Cond == IR::CondClass::NEQ);
      if (!FallthroughEq && !ExitNeq) { return; }
      SawHeaderCondJump = true;
      continue;
    }
    default:
      return;
    }
  }
  if (!SawHeaderCondJump || NumLoads != 2U) {
    return;
  }

  // --- Phase 2: Parse LatchBlock [H+1] ---
  Register PtrReg {Register::Invalid()};
  bool SawPtrUpdate = false;
  Register LenReg {Register::Invalid()};
  Register IdxReg {Register::Invalid()};
  Register TmpReg {Register::Invalid()};
  bool SawLenIdxAdd = false;
  bool SawTmpSub16 = false;
  bool SawIdxSub16 = false;
  Register CntReg {Register::Invalid()};
  bool SawCntSub16 = false;
  Register SubSrc1 {Register::Invalid()};
  Register SubSrc2Reg {Register::Invalid()};
  uint64_t SubImm = 0;
  bool SubHasImm = false;
  bool SawSub = false;
  uint32_t CarryInvertCount = 0;
  IR::CondClass BackEdgeCond {};
  bool SawBackEdge = false;
  Register AfXorDst {Register::Invalid()};
  bool AfXorPending {false};
  std::array<std::optional<Register>, 16> LatchWrittenGPRs {};
  uint32_t LatchWrittenCount = 0;
  auto RecordLatchWrite = [&](Register R) noexcept -> bool {
    if (!IsGPR(R)) { return true; }
    for (uint32_t I = 0; I < LatchWrittenCount; ++I) {
      if (LatchWrittenGPRs[I] == R) { return true; }
    }
    if (LatchWrittenCount >= LatchWrittenGPRs.size()) { return false; }
    LatchWrittenGPRs[LatchWrittenCount++] = R;
    return true;
  };

  for (auto [Node, Op] : IR.GetCode(LatchBlock)) {
    switch (Op->Op) {
    case IR::OP_BEGINBLOCK:
    case IR::OP_ENDBLOCK:
    case IR::OP_GUESTOPCODE:
    case IR::OP_INVALIDATEFLAGS:
    case IR::OP_INLINECONSTANT:
    case IR::OP_INLINEENTRYPOINTOFFSET:
    case IR::OP_CONSTANT:
    case IR::OP_ENTRYPOINTOFFSET:
    case IR::OP_STOREPF:
      continue;
    case IR::OP_STOREAF: {
      if (SawBackEdge) { return; }
      if (AfXorPending) {
        const auto* SAF = IR.GetOp<IR::IROp_StoreAF>(Node);
        if (SAF && VecOperand(SAF->Value) == AfXorDst) {
          AfXorPending = false;
        }
      }
      continue;
    }
    case IR::OP_LOADREGISTER: {
      if (SawBackEdge) { return; }
      const Register Out(Node);
      if (IsGPR(Out) && !RecordLatchWrite(Out)) { return; }
      continue;
    }
    case IR::OP_BFE: {
      if (SawBackEdge) { return; }
      const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(Node);
      const Register Out(Node);
      if (!Bfe || !IsGPR(Out) || Operand(Bfe->Src) != Out || Bfe->lsb != 0 || Bfe->Width != 32) {
        return;
      }
      if (!RecordLatchWrite(Out)) { return; }
      continue;
    }
    case IR::OP_XOR: {
      if (SawBackEdge || AfXorPending) { return; }
      const Register Out(Node);
      if (Out.AsRegClass() == IR::RegClass::GPRFixed && Out.Reg == GuestAFRegister) {
        continue;
      }
      // Allow a single x86_64 AF helper XOR into a scratch GPR consumed by OP_STOREAF.
      if (IsGPR(Out) && RecordLatchWrite(Out)) {
        AfXorDst = Out;
        AfXorPending = true;
        continue;
      }
      return;
    }
    case IR::OP_CARRYINVERT: {
      if (SawBackEdge) { return; }
      if (SawSub) { ++CarryInvertCount; }
      continue;
    }
    case IR::OP_ADD:
    case IR::OP_ADDWITHFLAGS: {
      if (SawBackEdge || Op->Size != IR::OpSize::i64Bit) { return; }
      const bool IsFlagAdd = (Op->Op == IR::OP_ADDWITHFLAGS);
      if (IsFlagAdd && SawSub) { return; } // clobbers NZCV before OP_CONDJUMP
      const IR::OrderedNodeWrapper S1W = IsFlagAdd
        ? IR.GetOp<IR::IROp_AddWithFlags>(Node)->Src1
        : IR.GetOp<IR::IROp_Add>(Node)->Src1;
      const IR::OrderedNodeWrapper S2W = IsFlagAdd
        ? IR.GetOp<IR::IROp_AddWithFlags>(Node)->Src2
        : IR.GetOp<IR::IROp_Add>(Node)->Src2;
      const Register Out(Node);
      if (!IsGPR(Out) || !RecordLatchWrite(Out)) { return; }
      const Register S1 = Operand(S1W);
      const Register S2 = Operand(S2W);
      uint64_t Imm = 0;
      if (TryConst64(S2W, Imm) && IsGPR(S1)) {
        if (Out == S1 && Imm == static_cast<uint64_t>(kVecSearchStrideBytes) && !SawPtrUpdate) {
          PtrReg = Out; SawPtrUpdate = true; if (!SawSub) { CarryInvertCount = 0; } continue;
        }
        if (Out == S1 && Imm == static_cast<uint64_t>(-static_cast<int64_t>(kVecSearchStrideBytes))) {
          if (SawLenIdxAdd && Out == TmpReg && !SawTmpSub16) {
            SawTmpSub16 = true; if (!SawSub) { CarryInvertCount = 0; } continue;
          }
          if (SawLenIdxAdd && (Out == IdxReg || Out == LenReg) && !SawIdxSub16) {
            if (Out == LenReg) { std::swap(LenReg, IdxReg); }
            SawIdxSub16 = true; if (!SawSub) { CarryInvertCount = 0; } continue;
          }
          if (!SawLenIdxAdd && !SawCntSub16) {
            CntReg = Out; SawCntSub16 = true; if (!SawSub) { CarryInvertCount = 0; } continue;
          }
        }
        return;
      }
      if (TryConst64(S1W, Imm) && IsGPR(S2)) {
        if (Out == S2 && Imm == static_cast<uint64_t>(kVecSearchStrideBytes) && !SawPtrUpdate) {
          PtrReg = Out; SawPtrUpdate = true; if (!SawSub) { CarryInvertCount = 0; } continue;
        }
        if (Out == S2 && Imm == static_cast<uint64_t>(-static_cast<int64_t>(kVecSearchStrideBytes))) {
          if (SawLenIdxAdd && Out == TmpReg && !SawTmpSub16) {
            SawTmpSub16 = true; if (!SawSub) { CarryInvertCount = 0; } continue;
          }
          if (SawLenIdxAdd && (Out == IdxReg || Out == LenReg) && !SawIdxSub16) {
            if (Out == LenReg) { std::swap(LenReg, IdxReg); }
            SawIdxSub16 = true; if (!SawSub) { CarryInvertCount = 0; } continue;
          }
          if (!SawLenIdxAdd && !SawCntSub16) {
            CntReg = Out; SawCntSub16 = true; if (!SawSub) { CarryInvertCount = 0; } continue;
          }
        }
        return;
      }
      // lea (%rbx, %rcx, 1), %rsi -> Out = S1 + S2 (must precede Idx -= 16)
      if (!IsFlagAdd && !SawLenIdxAdd && IsGPR(S1) && IsGPR(S2) && S1 != S2 && Out != S1 && Out != S2) {
        TmpReg = Out;
        LenReg = S1;
        IdxReg = S2;
        SawLenIdxAdd = true;
        if (!SawSub) { CarryInvertCount = 0; }
        continue;
      }
      return;
    }
    case IR::OP_SUB:
    case IR::OP_SUBWITHFLAGS:
    case IR::OP_SUBNZCV: {
      if (SawBackEdge || Op->Size != IR::OpSize::i64Bit) { return; }
      const Register Out(Node);
      const IR::OrderedNodeWrapper S1W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src1
        : ((Op->Op == IR::OP_SUBWITHFLAGS) ? IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src1
                                           : IR.GetOp<IR::IROp_Sub>(Node)->Src1);
      const IR::OrderedNodeWrapper S2W = (Op->Op == IR::OP_SUBNZCV)
        ? IR.GetOp<IR::IROp_SubNZCV>(Node)->Src2
        : ((Op->Op == IR::OP_SUBWITHFLAGS) ? IR.GetOp<IR::IROp_SubWithFlags>(Node)->Src2
                                           : IR.GetOp<IR::IROp_Sub>(Node)->Src2);
      const Register S1 = Operand(S1W);
      if (!IsGPR(S1)) { return; }
      uint64_t Imm = 0;
      const bool HasImm = TryConst64(S2W, Imm);
      if (Op->Op != IR::OP_SUBNZCV && HasImm && Out == S1) {
        if (!RecordLatchWrite(Out)) { return; }
        if (Imm == static_cast<uint64_t>(-static_cast<int64_t>(kVecSearchStrideBytes)) && !SawPtrUpdate) {
          PtrReg = Out; SawPtrUpdate = true; CarryInvertCount = 0; continue;
        }
        if (Imm == static_cast<uint64_t>(kVecSearchStrideBytes)) {
          if (SawLenIdxAdd && Out == TmpReg && !SawTmpSub16) {
            SawTmpSub16 = true; CarryInvertCount = 0; continue;
          }
          if (SawLenIdxAdd && (Out == IdxReg || Out == LenReg) && !SawIdxSub16) {
            if (Out == LenReg) { std::swap(LenReg, IdxReg); }
            SawIdxSub16 = true; CarryInvertCount = 0; continue;
          }
          if (!SawLenIdxAdd && !SawCntSub16) {
            CntReg = Out; SawCntSub16 = true; CarryInvertCount = 0; continue;
          }
        }
      }
      if (Op->Op == IR::OP_SUB) {
        return; // Non-flag OP_SUB never sets NZCV for OP_CONDJUMP
      }
      if (SawSub) { return; }
      if (Op->Op != IR::OP_SUBNZCV && IsGPR(Out) && !RecordLatchWrite(Out)) { return; }
      if (HasImm) {
        SubImm = Imm; SubHasImm = true;
      } else {
        const Register S2 = Operand(S2W);
        if (!IsGPR(S2)) { return; }
        SubSrc2Reg = S2; SubHasImm = false;
      }
      SubSrc1 = S1; SawSub = true; CarryInvertCount = 0;
      continue;
    }
    case IR::OP_CONDJUMP: {
      if (SawBackEdge) { return; }
      const auto* Br = IR.GetOp<IR::IROp_CondJump>(Node);
      if (!Br) { return; }
      // Match IRCompiler.cpp NormalizeDeferredSelfLoopCond carry-invert parity exactly:
      // odd OP_CARRYINVERT flips UGE<->ULT and maps UGT->ULT, ULE->UGE.
      auto ToSearchCond = [](IR::CondClass C, VectorSearchCond& Out) noexcept -> bool {
        switch (C) {
        case IR::CondClass::EQ:  Out = VectorSearchCond::EQ;  return true;
        case IR::CondClass::NEQ: Out = VectorSearchCond::NEQ; return true;
        case IR::CondClass::UGE: Out = VectorSearchCond::UGE; return true;
        case IR::CondClass::ULT: Out = VectorSearchCond::ULT; return true;
        case IR::CondClass::UGT: Out = VectorSearchCond::UGT; return true;
        case IR::CondClass::ULE: Out = VectorSearchCond::ULE; return true;
        default: return false;
        }
      };
      auto FromSearchCond = [](VectorSearchCond C) noexcept -> IR::CondClass {
        switch (C) {
        case VectorSearchCond::EQ:  return IR::CondClass::EQ;
        case VectorSearchCond::NEQ: return IR::CondClass::NEQ;
        case VectorSearchCond::UGE: return IR::CondClass::UGE;
        case VectorSearchCond::ULT: return IR::CondClass::ULT;
        case VectorSearchCond::UGT: return IR::CondClass::UGT;
        case VectorSearchCond::ULE: return IR::CondClass::ULE;
        }
        return IR::CondClass::EQ;
      };
      IR::CondClass EffCond {};
      if (Br->FromNZCV) {
        if (!SawSub) { return; }
        VectorSearchCond RawCond {};
        if (!ToSearchCond(Br->Cond, RawCond)) { return; }
        EffCond = FromSearchCond(NormalizeVectorSearchCarryInvert(RawCond, CarryInvertCount));
      } else {
        // BranchFoldingPass folds OP_SUBNZCV(lhs, rhs) + CondJump(FromNZCV=true) into
        // CondJump(FromNZCV=false, CompareSize=i64, Cmp1=lhs, Cmp2=rhs).
        if (SawSub || Br->CompareSize != IR::OpSize::i64Bit) { return; }
        const Register S1 = VecOperand(Br->Cmp1);
        if (!IsGPR(S1)) { return; }
        uint64_t Imm = 0;
        if (TryConst64(Br->Cmp2, Imm)) {
          SubImm = Imm; SubHasImm = true;
        } else {
          const Register S2 = VecOperand(Br->Cmp2);
          if (!IsGPR(S2)) { return; }
          SubSrc2Reg = S2; SubHasImm = false;
        }
        SubSrc1 = S1;
        VectorSearchCond RawCond {};
        if (!ToSearchCond(Br->Cond, RawCond)) { return; }
        EffCond = FromSearchCond(RawCond);
      }
      if (Br->TrueBlock.ID().Value == HeaderID &&
          (EffCond == IR::CondClass::UGT || EffCond == IR::CondClass::UGE ||
           EffCond == IR::CondClass::ULT || EffCond == IR::CondClass::NEQ)) {
        BackEdgeCond = EffCond; SawBackEdge = true; continue;
      }
      if (Br->FalseBlock.ID().Value == HeaderID &&
          (EffCond == IR::CondClass::ULE || EffCond == IR::CondClass::ULT ||
           EffCond == IR::CondClass::UGE || EffCond == IR::CondClass::EQ)) {
        if (EffCond == IR::CondClass::ULE) { BackEdgeCond = IR::CondClass::UGT; }
        else if (EffCond == IR::CondClass::ULT) { BackEdgeCond = IR::CondClass::UGE; }
        else if (EffCond == IR::CondClass::UGE) { BackEdgeCond = IR::CondClass::ULT; }
        else { BackEdgeCond = IR::CondClass::NEQ; }
        SawBackEdge = true; continue;
      }
      return;
    }
    default:
      return;
    }
  }
  if (!SawBackEdge || !SawPtrUpdate || AfXorPending) {
    return;
  }

  // --- Phase 3: Classify scan vs needle load & validate latch shape ---
  auto IsWrittenInEither = [&](Register R) noexcept -> bool {
    for (uint32_t I = 0; I < HeaderWrittenCount; ++I) {
      if (HeaderWrittenGPRs[I] == R) { return true; }
    }
    for (uint32_t I = 0; I < LatchWrittenCount; ++I) {
      if (LatchWrittenGPRs[I] == R) { return true; }
    }
    return false;
  };

  int ScanIdx = -1;
  if (!Loads[0].BaseIsConst && Loads[0].Base == PtrReg) {
    ScanIdx = 0;
  } else if (!Loads[1].BaseIsConst && Loads[1].Base == PtrReg) {
    ScanIdx = 1;
  } else {
    return;
  }
  const SearchLoad& ScanLoad = Loads[ScanIdx];
  const SearchLoad& NeedleLoad = Loads[1 - ScanIdx];
  if (!NeedleLoad.BaseIsConst && IsWrittenInEither(NeedleLoad.Base)) {
    return; // Needle base must be loop-invariant
  }

  VectorSearchBurstPlan Plan {};
  Plan.PtrOffsetBytes = ScanLoad.Off;
  Plan.NeedleIsConstant = NeedleLoad.BaseIsConst;
  Plan.NeedleConstAddr = NeedleLoad.BaseIsConst ? NeedleLoad.ConstAddr : 0ULL;
  Plan.HasPtrBaseUpdate = true;
  Plan.ExitCondOnNonZeroMask = true;
  Plan.InsnsPerIter = InsnsPerIter;
  Plan.BudgetReserve = BudgetReserve;

  Register LimitReg {Register::Invalid()};
  const bool CmpAbove15 = (SubHasImm && ((SubImm == 15ULL && BackEdgeCond == IR::CondClass::UGT) ||
                                         (SubImm == 16ULL && BackEdgeCond == IR::CondClass::UGE)));
  if (SawLenIdxAdd && SawTmpSub16 && SawIdxSub16 && SubSrc1 == TmpReg && CmpAbove15) {
    // Disambiguate LenReg vs IdxReg (IdxReg was the one updated by -16).
    if (TmpReg == PtrReg || LenReg == PtrReg || IdxReg == PtrReg || LenReg == IdxReg) { return; }
    if (!NeedleLoad.BaseIsConst &&
        (NeedleLoad.Base == PtrReg || NeedleLoad.Base == LenReg ||
         NeedleLoad.Base == IdxReg || NeedleLoad.Base == TmpReg)) {
      return;
    }
    // LenReg/IdxReg disambiguated above when the -16 update hit either operand.
    Plan.Shape = VectorSearchLatchShape::LenIdxSub16;
    Plan.HasIdxUpdate = true;
    Plan.LoopBackCondIsStrictAbove15 = true;
  } else if (SawCntSub16 && !SawLenIdxAdd && SubSrc1 == CntReg && CmpAbove15) {
    if (CntReg == PtrReg) { return; }
    if (!NeedleLoad.BaseIsConst && (NeedleLoad.Base == PtrReg || NeedleLoad.Base == CntReg)) {
      return;
    }
    Plan.Shape = VectorSearchLatchShape::Countdown;
    Plan.HasCountdownUpdate = true;
    Plan.LoopBackCondIsStrictAbove15 = true;
  } else if (!SawLenIdxAdd && !SawCntSub16 && !SubHasImm && SubSrc1 == PtrReg &&
             Plan.PtrOffsetBytes == 0ULL &&
             (BackEdgeCond == IR::CondClass::ULT || BackEdgeCond == IR::CondClass::NEQ)) {
    LimitReg = SubSrc2Reg;
    if (LimitReg == PtrReg) { return; }
    if (!NeedleLoad.BaseIsConst && (NeedleLoad.Base == PtrReg || NeedleLoad.Base == LimitReg)) {
      return;
    }
    Plan.Shape = VectorSearchLatchShape::PtrLimit;
    Plan.PtrLimitIsNeq = (BackEdgeCond == IR::CondClass::NEQ);
    Plan.LoopBackCondIsStrictAbove15 = true;
  } else {
    return;
  }

  if (!ValidateVectorSearchBurstPlan(Plan)) {
    return;
  }

  // --- Phase 4: Emit hoisted needle check + outer page-stepping 64B/iter SIMD burst ---
  auto& Function = Context.Function;
  const uint32_t PtrLocal = LocalForRegister(PtrReg);
  const uint32_t LenLocal = (Plan.Shape == VectorSearchLatchShape::LenIdxSub16) ? LocalForRegister(LenReg) : UINT32_MAX;
  const uint32_t IdxLocal = (Plan.Shape == VectorSearchLatchShape::LenIdxSub16) ? LocalForRegister(IdxReg) : UINT32_MAX;
  const uint32_t CntLocal = (Plan.Shape == VectorSearchLatchShape::Countdown) ? LocalForRegister(CntReg) : UINT32_MAX;
  const uint32_t LimitLocal = (Plan.Shape == VectorSearchLatchShape::PtrLimit) ? LocalForRegister(LimitReg) : UINT32_MAX;
  const uint32_t NeedleBaseLocal = (!Plan.NeedleIsConstant) ? LocalForRegister(NeedleLoad.Base) : UINT32_MAX;

  auto EmitPushEffPtr = [&]() {
    Function.LocalGet(PtrLocal);
    if (Plan.PtrOffsetBytes != 0ULL) {
      Function.I64Const(std::bit_cast<int64_t>(Plan.PtrOffsetBytes));
      Function.I64Add();
    }
  };
  auto EmitPushNeedleAddr = [&]() {
    if (Plan.NeedleIsConstant) {
      Function.I64Const(std::bit_cast<int64_t>(Plan.NeedleConstAddr));
    } else {
      Function.LocalGet(NeedleBaseLocal);
      if (NeedleLoad.Off != 0ULL) {
        Function.I64Const(std::bit_cast<int64_t>(NeedleLoad.Off));
        Function.I64Add();
      }
    }
  };
  auto EmitPushRemBytes = [&]() {
    if (Plan.Shape == VectorSearchLatchShape::LenIdxSub16) {
      Function.LocalGet(LenLocal);
      Function.LocalGet(IdxLocal);
      Function.I64Add();
    } else if (Plan.Shape == VectorSearchLatchShape::Countdown) {
      Function.LocalGet(CntLocal);
    } else {
      Function.LocalGet(LimitLocal);
      EmitPushEffPtr();
      Function.I64Sub();
    }
  };

  auto EmitInlineReadSpanProbe = [&](auto&& PushAddr, auto&& PushSpanBytes, uint32_t OutHostPtrLocal,
                                     uint32_t MissBreakDepth, const char* Tag) {
    constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
    constexpr uint32_t Scale = 5;
    constexpr uint32_t Unit = 1u << Scale;
    constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
    constexpr uint32_t PermRead = 1u;
    static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
    static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) ==
                  offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));

    PushAddr();
    Function.LocalTee(WasmScratchLocal2);
    Function.I64Const(WasmMemoryPageShift - Scale);
    Function.I64ShrU();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
    Function.I64ShrU();
    Function.I64Xor();
    Function.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
    Function.I64And();
    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Add();
    Function.LocalTee(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)), Tag);
    Function.I64Const(static_cast<int64_t>(EpochMask | PermRead));
    Function.I64And();
    Function.LocalGet(WasmMemorySeqReadTagLocal);
    Function.I64Ne();
    Require(Function.BrIf(MissBreakDepth), Tag);

    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage)), Tag);
    Function.I64Sub();
    Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
    PushSpanBytes();
    Function.I64Sub();
    Function.I64GtU();
    Require(Function.BrIf(MissBreakDepth), Tag);

    Function.LocalGet(WasmScratchLocal2);
    Function.LocalGet(WasmMemFastValLocal);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta)), Tag);
    Function.I64Add();
    Function.LocalSet(OutHostPtrLocal);
  };

  // Block($done) wraps everything; any miss/short-tail breaks straight into original [H, H+1].
  Require(Function.Block(), "Wasm64 vec search done block");

  // Fast pre-check: null cache, insufficient budget, or < 2 full 16B iterations.
  Function.LocalGet(WasmPageCacheLocal);
  Function.I64Eqz();
  Require(Function.BrIf(0), "Wasm64 vec search null cache");

  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(static_cast<uint64_t>(Plan.BudgetReserve) +
                                         static_cast<uint64_t>(Plan.InsnsPerIter)));
  Function.I64LtU();
  Require(Function.BrIf(0), "Wasm64 vec search budget guard");

  if (Plan.Shape == VectorSearchLatchShape::PtrLimit) {
    Function.LocalGet(LimitLocal);
    EmitPushEffPtr();
    Function.I64LeU();
    Require(Function.BrIf(0), "Wasm64 vec search limit <= ptr");
    if (Plan.PtrLimitIsNeq) {
      EmitPushRemBytes();
      Function.I64Const(static_cast<int64_t>(kVecSearchStrideBytes - 1U));
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Require(Function.BrIf(0), "Wasm64 vec search unaligned NEQ limit");
    }
  }

  EmitPushRemBytes();
  Function.I64Const(static_cast<int64_t>(kVecSearchStrideBytes * 2ULL));
  Function.I64LtU();
  Require(Function.BrIf(0), "Wasm64 vec search rem < 32");

  // Hoist loop-invariant 16B needle vector once (zero stores in [H, H+1]).
  EmitInlineReadSpanProbe(
    EmitPushNeedleAddr,
    [&]() { Function.I64Const(static_cast<int64_t>(kVecSearchStrideBytes)); },
    WasmMemFastPtrLocal,
    0,
    "Wasm64 vec search needle TLB probe");
  Function.LocalGet(WasmMemFastPtrLocal);
  Require(Function.V128Load(0U, 0U), "Wasm64 vec search hoist needle v128.load");
  Function.LocalSet(WasmMemFastVecLocal);

  // Outer page-stepping loop (depth 0 = $page_loop, depth 1 = $done).
  Function.Loop();

  // PageIters = (PageSize - (EffPtr & (PageSize - 1))) >> 4 -> WasmMemFastAddrLocal
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
  EmitPushEffPtr();
  Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 1U));
  Function.I64And();
  Function.I64Sub();
  Function.I64Const(4);
  Function.I64ShrU();
  Function.LocalSet(WasmMemFastAddrLocal);

  // MaxNoTail = min(PageIters, RemBytes >> 4)
  EmitPushRemBytes();
  Function.I64Const(4);
  Function.I64ShrU();
  Function.LocalSet(WasmScratchLocal2);
  EmitBurstMinInto(Function, WasmMemFastAddrLocal, WasmScratchLocal2);

  // Need >= 2 iterations so >= 1 tail iteration stays for original [H, H+1].
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(2);
  Function.I64LtU();
  Require(Function.BrIf(1), "Wasm64 vec search page chunk < 2 iters");

  // MaxBurst = MaxNoTail - 1
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(1);
  Function.I64Sub();
  Function.LocalSet(WasmMemFastAddrLocal);

  // BudgetIters = (Budget - BudgetReserve) / InsnsPerIter (Budget >= BudgetReserve checked above)
  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(Plan.BudgetReserve));
  Function.I64Sub();
  Function.I64Const(static_cast<int64_t>(Plan.InsnsPerIter));
  Function.I64DivU();
  Function.LocalSet(WasmScratchLocal2);
  EmitBurstMinInto(Function, WasmMemFastAddrLocal, WasmScratchLocal2);

  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Eqz();
  Require(Function.BrIf(1), "Wasm64 vec search budget chunk == 0");

  // BurstBytes = BurstIters << 4 -> WasmScratchLocal1 (used for probe check, then zeroed).
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.I64Const(4);
  Function.I64Shl();
  Function.LocalSet(WasmScratchLocal1);

  EmitInlineReadSpanProbe(
    EmitPushEffPtr,
    [&]() { Function.LocalGet(WasmScratchLocal1); },
    WasmMemFastPtrLocal,
    1,
    "Wasm64 vec search page TLB probe");

  // Initialize RemIters (WasmScratchLocal0) and ExecBytes (WasmScratchLocal1 = 0).
  Function.LocalGet(WasmMemFastAddrLocal);
  Function.LocalSet(WasmScratchLocal0);
  Function.I64Const(0);
  Function.LocalSet(WasmScratchLocal1);

  EmitVectorSearchPageBurstLoop(Function, WasmMemFastPtrLocal, WasmMemFastVecLocal,
                                WasmScratchLocal0, WasmScratchLocal1);

  // Apply exact executed byte/iteration delta to guest registers & budget.
  Function.LocalGet(PtrLocal);
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Add();
  Function.LocalSet(PtrLocal);
  if (Plan.Shape == VectorSearchLatchShape::LenIdxSub16) {
    Function.LocalGet(IdxLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Sub();
    Function.LocalSet(IdxLocal);
  } else if (Plan.Shape == VectorSearchLatchShape::Countdown) {
    Function.LocalGet(CntLocal);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Sub();
    Function.LocalSet(CntLocal);
  }
  Function.LocalGet(WasmBudgetLocal);
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Const(4);
  Function.I64ShrU();
  Function.I64Const(static_cast<int64_t>(Plan.InsnsPerIter));
  Function.I64Mul();
  Function.I64Sub();
  Function.LocalSet(WasmBudgetLocal);

  // Continue to next page only if NO match (RemIters == 0), RemBytes >= 32, and budget suffices.
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Eqz();
  EmitPushRemBytes();
  Function.I64Const(static_cast<int64_t>(kVecSearchStrideBytes * 2ULL));
  Function.I64GeU();
  Function.I32And();
  Function.LocalGet(WasmBudgetLocal);
  Function.I64Const(static_cast<int64_t>(static_cast<uint64_t>(Plan.BudgetReserve) +
                                         static_cast<uint64_t>(Plan.InsnsPerIter)));
  Function.I64GeU();
  Function.I32And();
  Require(Function.BrIfLikely(0), "Wasm64 vec search outer page loop");

  Function.End(); // End Loop($page_loop)
  Function.End(); // End Block($done)
}
} // namespace FEXCore::CPU::Wasm64
