// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint64_t CRC32CReflectedPolynomial = 0x82f63b78;

  uint32_t CRCInputByteCount(IR::OpSize Size) {
    switch (Size) {
    case IR::OpSize::i8Bit: return 1;
    case IR::OpSize::i16Bit: return 2;
    case IR::OpSize::i32Bit: return 4;
    case IR::OpSize::i64Bit: return 8;
    default: Require(false, "Wasm64 CRC32 does not support source size {}", static_cast<uint32_t>(Size)); return 0;
    }
  }

  void EmitCRCByte(CodeEmitter::FunctionEmitter& Function) {
    // CRC state is reflected: xor in the next low byte, then apply the reversed
    // CRC32C polynomial whenever a shifted-out low bit is set.
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(0xff);
    Function.I64And();
    Function.I64Xor();
    Function.LocalSet(WasmScratchLocal0);

    for (uint32_t Bit = 0; Bit < 8; ++Bit) {
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(1);
      Function.I64And();
      Function.I64Sub();
      Function.I64Const(static_cast<int64_t>(CRC32CReflectedPolynomial));
      Function.I64And();
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(1);
      Function.I64ShrU();
      Function.I64Xor();
      Function.LocalSet(WasmScratchLocal0);
    }

    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(8);
    Function.I64ShrU();
    Function.LocalSet(WasmScratchLocal1);
  }
} // namespace

void EmitChecksum(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_CRC32, "Wasm64 checksum lowering received unexpected IR opcode {}", IR::GetName(IROp->Op));
  Require(IROp->Size == IR::OpSize::i32Bit, "Wasm64 CRC32 result must be i32");
  const auto* Op = Context.IR.GetOp<IR::IROp_CRC32>(CodeNode);
  const uint32_t SourceBytes = CRCInputByteCount(Op->SrcSize);

  const IR::PhysicalRegister Destination(CodeNode);
  Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 CRC32 result must "
                                                                                                               "use a GPR local");
  const uint32_t DestinationLocal = LocalForRegister(Destination);
  auto& Function = Context.Function;

  // Snapshot both operands before writing the result; the destination may
  // share a physical local with either input.
  EmitValue(Function, Context.IR, Op->Src1, Context.GuestEntry);
  Function.I64Const(0xffff'ffff);
  Function.I64And();
  Function.LocalSet(WasmScratchLocal0);

  EmitValue(Function, Context.IR, Op->Src2, Context.GuestEntry);
  Function.I64Const(static_cast<int64_t>(LowBitsMask(SourceBytes * 8)));
  Function.I64And();
  Function.LocalSet(WasmScratchLocal1);

  for (uint32_t Byte = 0; Byte < SourceBytes; ++Byte) {
    EmitCRCByte(Function);
  }

  Function.LocalGet(WasmScratchLocal0);
  NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
  Function.LocalSet(DestinationLocal);
}

} // namespace FEXCore::CPU::Wasm64
