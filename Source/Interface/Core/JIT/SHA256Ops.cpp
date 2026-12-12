// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  uint32_t SHA256DestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 SHA256 result must use an allocated or fixed FPR local");
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 SHA256 allocated FPR {} is out of range", Destination.Reg);
    } else {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 SHA256 fixed FPR {} is out of range", Destination.Reg);
    }
    return LocalForRegister(Destination);
  }

  void ValidateVectorOperand(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation, const char* OperandName) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid {} operand", Operation, OperandName);
    if (!Value.IsImmediate()) {
      const IR::OpSize Size = IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(Size == IR::OpSize::i128Bit,
              "Wasm64 {} {} operand must be a typed 128-bit vector (got {} bits)", Operation, OperandName, IR::OpSizeAsBits(Size));
    }
  }

  void EmitOperandLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Operand, uint8_t Lane,
                       const char* Operation) {
    EmitFPRValue(Function, IR, Operand);
    Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract source dword lane {}", Operation, Lane);
  }

  void EmitStateLane(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint8_t Lane, const char* Operation) {
    Function.LocalGet(VectorLocal);
    Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract state dword lane {}", Operation, Lane);
  }

  void EmitScratchI32(CodeEmitter::FunctionEmitter& Function, uint32_t Local) {
    Function.LocalGet(Local);
    Function.I32WrapI64();
  }

  void EmitStoreI32(CodeEmitter::FunctionEmitter& Function, uint32_t Local) {
    Function.I64ExtendI32U();
    Function.LocalSet(Local);
  }

  void EmitRoundSigma(CodeEmitter::FunctionEmitter& Function, uint32_t Word, uint8_t R0, uint8_t R1, uint8_t R2) {
    Function.LocalGet(Word);
    Function.I32Const(R0);
    Function.I32Rotr();
    Function.LocalGet(Word);
    Function.I32Const(R1);
    Function.I32Rotr();
    Function.I32Xor();
    Function.LocalGet(Word);
    Function.I32Const(R2);
    Function.I32Rotr();
    Function.I32Xor();
  }

  void EmitSHA256RNDS2(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "WasmSHA256RNDS2";
    Require(IROp->Size == IR::OpSize::i128Bit && Context.SHA256LocalBase, "Wasm64 SHA256RNDS2 requires 128-bit state and word locals");
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmSHA256RNDS2>(CodeNode);
    ValidateVectorOperand(Context.IR, Op->CDGH, Operation, "destination input");
    ValidateVectorOperand(Context.IR, Op->ABEF, Operation, "source input");
    ValidateVectorOperand(Context.IR, Op->WK, Operation, "round keys");
    auto& Function = Context.Function;

    // In increasing lane order the operands are [H,G,D,C] and [F,E,B,A].
    // All input vectors, including an aliased XMM0, stay live through both rounds.
    const uint32_t Base = Context.SHA256LocalBase;
    constexpr std::array<uint8_t, 4> CDGH {7, 6, 3, 2};
    constexpr std::array<uint8_t, 4> ABEF {5, 4, 1, 0};
    for (uint8_t Lane = 0; Lane != 4; ++Lane) {
      EmitOperandLane(Function, Context.IR, Op->CDGH, Lane, Operation);
      Function.LocalSet(Base + CDGH[Lane]);
      EmitOperandLane(Function, Context.IR, Op->ABEF, Lane, Operation);
      Function.LocalSet(Base + ABEF[Lane]);
    }

    // Rotate local indices at code generation time. Each round only replaces
    // D and H, which become the next E and A. All additions wrap at 32 bits.
    for (uint8_t Round = 0; Round != 2; ++Round) {
      const auto Word = [=](uint32_t Index) { return Base + ((Index + 8 - Round) & 7); };
      const auto A = Word(0), B = Word(1), C = Word(2), D = Word(3);
      const auto E = Word(4), F = Word(5), G = Word(6), H = Word(7);

      Function.LocalGet(H);
      EmitRoundSigma(Function, E, 6, 11, 25);
      Function.I32Add();
      Function.LocalGet(F);
      Function.LocalGet(G);
      Function.I32Xor();
      Function.LocalGet(E);
      Function.I32And();
      Function.LocalGet(G);
      Function.I32Xor(); // Ch(E,F,G)
      Function.I32Add();
      EmitOperandLane(Function, Context.IR, Op->WK, Round, Operation);
      Function.I32Add();
      Function.LocalTee(H); // T1
      Function.LocalGet(D);
      Function.I32Add();
      Function.LocalSet(D);

      Function.LocalGet(H);
      EmitRoundSigma(Function, A, 2, 13, 22);
      Function.I32Add();
      Function.LocalGet(A);
      Function.LocalGet(B);
      Function.I32And();
      Function.LocalGet(A);
      Function.LocalGet(B);
      Function.I32Xor();
      Function.LocalGet(C);
      Function.I32And();
      Function.I32Or(); // Maj(A,B,C)
      Function.I32Add();
      Function.LocalSet(H);
    }

    // After two rotations [F',E',B',A'] occupy the original [D,C,H,G].
    constexpr std::array<uint8_t, 4> Result {3, 2, 7, 6};
    Function.LocalGet(Base + Result[0]);
    Function.I32x4Splat();
    for (uint8_t Lane = 1; Lane != 4; ++Lane) {
      Function.LocalGet(Base + Result[Lane]);
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 SHA256RNDS2 invalid result lane {}", Lane);
    }
    Function.LocalSet(SHA256DestinationLocal(CodeNode));
  }

  void EmitSigma0Operand(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Operand, uint8_t Lane,
                         const char* Operation) {
    EmitOperandLane(Function, IR, Operand, Lane, Operation);
    Function.I32Const(7);
    Function.I32Rotr();
    EmitOperandLane(Function, IR, Operand, Lane, Operation);
    Function.I32Const(18);
    Function.I32Rotr();
    Function.I32Xor();
    EmitOperandLane(Function, IR, Operand, Lane, Operation);
    Function.I32Const(3);
    Function.I32ShrU();
    Function.I32Xor();
  }

  void EmitSigma1Operand(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Operand, uint8_t Lane,
                         const char* Operation) {
    EmitOperandLane(Function, IR, Operand, Lane, Operation);
    Function.I32Const(17);
    Function.I32Rotr();
    EmitOperandLane(Function, IR, Operand, Lane, Operation);
    Function.I32Const(19);
    Function.I32Rotr();
    Function.I32Xor();
    EmitOperandLane(Function, IR, Operand, Lane, Operation);
    Function.I32Const(10);
    Function.I32ShrU();
    Function.I32Xor();
  }

  void EmitSigma1Scratch(CodeEmitter::FunctionEmitter& Function, uint32_t Local) {
    EmitScratchI32(Function, Local);
    Function.I32Const(17);
    Function.I32Rotr();
    EmitScratchI32(Function, Local);
    Function.I32Const(19);
    Function.I32Rotr();
    Function.I32Xor();
    EmitScratchI32(Function, Local);
    Function.I32Const(10);
    Function.I32ShrU();
    Function.I32Xor();
  }

  void EmitSigma0State(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint8_t Lane, const char* Operation) {
    EmitStateLane(Function, VectorLocal, Lane, Operation);
    Function.I32Const(2);
    Function.I32Rotr();
    EmitStateLane(Function, VectorLocal, Lane, Operation);
    Function.I32Const(13);
    Function.I32Rotr();
    Function.I32Xor();
    EmitStateLane(Function, VectorLocal, Lane, Operation);
    Function.I32Const(22);
    Function.I32Rotr();
    Function.I32Xor();
  }

  void EmitSigma1State(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint8_t Lane, const char* Operation) {
    EmitStateLane(Function, VectorLocal, Lane, Operation);
    Function.I32Const(6);
    Function.I32Rotr();
    EmitStateLane(Function, VectorLocal, Lane, Operation);
    Function.I32Const(11);
    Function.I32Rotr();
    Function.I32Xor();
    EmitStateLane(Function, VectorLocal, Lane, Operation);
    Function.I32Const(25);
    Function.I32Rotr();
    Function.I32Xor();
  }

  void EmitChoose(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, const char* Operation) {
    // Ch(x,y,z) = ((y ^ z) & x) ^ z.
    EmitStateLane(Function, VectorLocal, 1, Operation);
    EmitStateLane(Function, VectorLocal, 2, Operation);
    Function.I32Xor();
    EmitStateLane(Function, VectorLocal, 0, Operation);
    Function.I32And();
    EmitStateLane(Function, VectorLocal, 2, Operation);
    Function.I32Xor();
  }

  void EmitMajority(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, const char* Operation) {
    // Maj(x,y,z) = (x & y) | (x & z) | (y & z).
    EmitStateLane(Function, VectorLocal, 0, Operation);
    EmitStateLane(Function, VectorLocal, 1, Operation);
    Function.I32And();
    EmitStateLane(Function, VectorLocal, 0, Operation);
    EmitStateLane(Function, VectorLocal, 2, Operation);
    Function.I32And();
    Function.I32Or();
    EmitStateLane(Function, VectorLocal, 1, Operation);
    EmitStateLane(Function, VectorLocal, 2, Operation);
    Function.I32And();
    Function.I32Or();
  }

  void EmitReplaceStateLane(CodeEmitter::FunctionEmitter& Function, uint32_t VectorLocal, uint32_t ScalarLocal, uint8_t Lane,
                            const char* Operation) {
    Function.LocalGet(VectorLocal);
    EmitScratchI32(Function, ScalarLocal);
    Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace state dword lane {}", Operation, Lane);
    Function.LocalSet(VectorLocal);
  }

  void EmitRotateSHAStatePair(CodeEmitter::FunctionEmitter& Function, const char* Operation) {
    // SHA256hash rotates the concatenated 256-bit Y:X pair left by one dword:
    // X' = [Y3, X0, X1, X2], Y' = [X3, Y0, Y1, Y2]. Keep both old vectors
    // on the operand stack until both shuffles have consumed them.
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    constexpr std::array<uint8_t, 16> NewX {28, 29, 30, 31, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    Require(Function.I8x16Shuffle(NewX), "Wasm64 {} could not encode SHA256 X-state rotation", Operation);

    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    constexpr std::array<uint8_t, 16> NewY {12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
    Require(Function.I8x16Shuffle(NewY), "Wasm64 {} could not encode SHA256 Y-state rotation", Operation);
    Function.LocalSet(WasmSecondaryVectorLocal);
    Function.LocalSet(WasmSystemVectorLocal);
  }

  void EmitSHA256HashRounds(LoweringContext& Context, IR::OrderedNodeWrapper XSource, IR::OrderedNodeWrapper YSource,
                            IR::OrderedNodeWrapper WSource, bool ReturnX, const char* Operation) {
    auto& Function = Context.Function;

    // X and Y are the ARM-shaped SHA256 state vectors. The frontend converts
    // x86 SHA256RNDS2 state ordering before emitting these operations; W lanes
    // are consumed low dword first. Snapshot both mutable states before any
    // result write so physical-register aliases remain safe.
    EmitFPRValue(Function, Context.IR, XSource);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFPRValue(Function, Context.IR, YSource);
    Function.LocalSet(WasmSecondaryVectorLocal);

    for (uint8_t Round = 0; Round < 4; ++Round) {
      // t = Y3 + Sigma1(Y0) + Ch(Y0,Y1,Y2) + W[Round]. Every term is i32,
      // so Wasm addition has the required SHA-256 modulo-2^32 semantics.
      EmitStateLane(Function, WasmSecondaryVectorLocal, 3, Operation);
      EmitSigma1State(Function, WasmSecondaryVectorLocal, 0, Operation);
      Function.I32Add();
      EmitChoose(Function, WasmSecondaryVectorLocal, Operation);
      Function.I32Add();
      EmitOperandLane(Function, Context.IR, WSource, Round, Operation);
      Function.I32Add();
      EmitStoreI32(Function, WasmScratchLocal0);

      EmitStateLane(Function, WasmSystemVectorLocal, 3, Operation);
      EmitScratchI32(Function, WasmScratchLocal0);
      Function.I32Add();
      EmitStoreI32(Function, WasmScratchLocal1); // X3 + t

      EmitScratchI32(Function, WasmScratchLocal0);
      EmitSigma0State(Function, WasmSystemVectorLocal, 0, Operation);
      Function.I32Add();
      EmitMajority(Function, WasmSystemVectorLocal, Operation);
      Function.I32Add();
      EmitStoreI32(Function, WasmScratchLocal2); // t + Sigma0(X0) + Maj(X0,X1,X2)

      EmitReplaceStateLane(Function, WasmSystemVectorLocal, WasmScratchLocal1, 3, Operation);
      EmitReplaceStateLane(Function, WasmSecondaryVectorLocal, WasmScratchLocal2, 3, Operation);
      EmitRotateSHAStatePair(Function, Operation);
    }

    Function.LocalGet(ReturnX ? WasmSystemVectorLocal : WasmSecondaryVectorLocal);
  }

  void EmitSHA256U0(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VSha256U0";
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);
    const auto* Op = Context.IR.GetOp<IR::IROp_VSha256U0>(CodeNode);
    ValidateVectorOperand(Context.IR, Op->Src1, Operation, "first source");
    ValidateVectorOperand(Context.IR, Op->Src2, Operation, "second source");

    auto& Function = Context.Function;
    const uint32_t DestinationLocal = SHA256DestinationLocal(CodeNode);

    // SHA256MSG1 lane 0..2 use the next dword in Src1; lane 3 uses Src2[0].
    // Build on top of Src1 and write only after all lanes are computed.
    EmitFPRValue(Function, Context.IR, Op->Src1);
    for (uint8_t Lane = 0; Lane < 4; ++Lane) {
      EmitOperandLane(Function, Context.IR, Op->Src1, Lane, Operation);
      EmitSigma0Operand(Function, Context.IR, Lane == 3 ? Op->Src2 : Op->Src1, Lane == 3 ? 0 : static_cast<uint8_t>(Lane + 1), Operation);
      Function.I32Add();
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace result dword lane {}", Operation, Lane);
    }
    Function.LocalSet(DestinationLocal);
  }

  void EmitSHA256U1(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VSha256U1";
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);
    const auto* Op = Context.IR.GetOp<IR::IROp_VSha256U1>(CodeNode);
    ValidateVectorOperand(Context.IR, Op->Src1, Operation, "first source");
    ValidateVectorOperand(Context.IR, Op->Src2, Operation, "second source");

    auto& Function = Context.Function;
    const uint32_t DestinationLocal = SHA256DestinationLocal(CodeNode);

    // These IR operands are the SHA256SU1 Vn and Vm operands created by the
    // x86 frontend's VExtr/VDupElement/VZip2 sequence. The ARM operation forms
    // T0 = [Src1[1], Src1[2], Src1[3], Src2[0]], then adds sigma1(Src2[2]),
    // sigma1(Src2[3]), sigma1(r0), and sigma1(r1) to those four lanes.
    EmitSigma1Operand(Function, Context.IR, Op->Src2, 2, Operation);
    EmitOperandLane(Function, Context.IR, Op->Src1, 1, Operation);
    Function.I32Add();
    EmitStoreI32(Function, WasmScratchLocal0); // r0

    EmitSigma1Operand(Function, Context.IR, Op->Src2, 3, Operation);
    EmitOperandLane(Function, Context.IR, Op->Src1, 2, Operation);
    Function.I32Add();
    EmitStoreI32(Function, WasmScratchLocal1); // r1

    EmitSigma1Scratch(Function, WasmScratchLocal0);
    EmitOperandLane(Function, Context.IR, Op->Src1, 3, Operation);
    Function.I32Add();
    EmitStoreI32(Function, WasmScratchLocal2); // r2

    EmitSigma1Scratch(Function, WasmScratchLocal1);
    EmitOperandLane(Function, Context.IR, Op->Src2, 0, Operation);
    Function.I32Add();
    EmitStoreI32(Function, WasmArithmeticResultLocal); // r3

    Function.V128Const(ZeroVector);
    for (uint8_t Lane = 0; Lane < 4; ++Lane) {
      const uint32_t ScalarLocal = Lane == 0 ? WasmScratchLocal0
                                : Lane == 1 ? WasmScratchLocal1
                                : Lane == 2 ? WasmScratchLocal2
                                            : WasmArithmeticResultLocal;
      EmitScratchI32(Function, ScalarLocal);
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 {} could not replace result dword lane {}", Operation, Lane);
    }
    Function.LocalSet(DestinationLocal);
  }

  template<typename OpType>
  void EmitSHA256Rounds(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool H2) {
    constexpr const char* Operation = "VSha256H/H2";
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 128-bit vectors", Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    ValidateVectorOperand(Context.IR, Op->Src1, Operation, "first state");
    ValidateVectorOperand(Context.IR, Op->Src2, Operation, "second state");
    ValidateVectorOperand(Context.IR, Op->Src3, Operation, "round-key vector");

    const uint32_t DestinationLocal = SHA256DestinationLocal(CodeNode);
    if (H2) {
      // SHA256H2 swaps Vd/Vn when calling the shared ARM SHA256hash routine
      // and returns its Y half. Src1 is the tied Vd; Src2 is Vn.
      EmitSHA256HashRounds(Context, Op->Src2, Op->Src1, Op->Src3, false, Operation);
    } else {
      // SHA256H calls SHA256hash(Vd,Vn,Vm,part1=TRUE), returning X.
      EmitSHA256HashRounds(Context, Op->Src1, Op->Src2, Op->Src3, true, Operation);
    }
    Context.Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitSHA256(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_WASMSHA256RNDS2: EmitSHA256RNDS2(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VSHA256U0: EmitSHA256U0(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VSHA256U1: EmitSHA256U1(Context, CodeNode, IROp); return;
  case IR::IROps::OP_VSHA256H: EmitSHA256Rounds<IR::IROp_VSha256H>(Context, CodeNode, IROp, false); return;
  case IR::IROps::OP_VSHA256H2: EmitSHA256Rounds<IR::IROp_VSha256H2>(Context, CodeNode, IROp, true); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
