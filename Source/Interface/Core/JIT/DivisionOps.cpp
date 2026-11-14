// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <optional>
#include <signal.h>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t RequireDivisionWidth(IR::OpSize Size) {
    switch (Size) {
    case IR::OpSize::i8Bit: return 8;
    case IR::OpSize::i16Bit: return 16;
    case IR::OpSize::i32Bit: return 32;
    case IR::OpSize::i64Bit: return 64;
    default:
      Require(false, "Wasm64 integer division supports only 8-bit, 16-bit, 32-bit, and 64-bit operands");
      return 0;
    }
  }

  std::optional<uint32_t> DivisionOutputLocal(IR::OrderedNodeWrapper Value, const char* OutputName) {
    if (Value.IsInvalid()) {
      return std::nullopt;
    }
    const IR::PhysicalRegister Register(Value);
    Require(Register.AsRegClass() == IR::RegClass::GPR || Register.AsRegClass() == IR::RegClass::GPRFixed,
            "Wasm64 integer division {} output must use an allocated or fixed GPR", OutputName);
    return LocalForRegister(Register);
  }

  uint64_t DivisionWidthMask(uint32_t Width) {
    return Width == 64 ? ~uint64_t {} : (uint64_t {1} << Width) - 1;
  }

  void EmitMaskWidth(CodeEmitter::FunctionEmitter& Function, uint32_t Width) {
    if (Width == 64) {
      return;
    }
    Function.I64Const(static_cast<int64_t>(DivisionWidthMask(Width)));
    Function.I64And();
  }

  void EmitSignExtendWidth(CodeEmitter::FunctionEmitter& Function, uint32_t Width) {
    if (Width == 64) {
      return;
    }
    const uint32_t Shift = 64 - Width;
    Function.I64Const(Shift);
    Function.I64Shl();
    Function.I64Const(Shift);
    Function.I64ShrS();
  }

  void EmitLoadDivisionOperand(LoweringContext& Context, IR::OrderedNodeWrapper Value, uint32_t Width, bool Signed,
                               uint32_t DestinationLocal) {
    EmitValue(Context.Function, Context.IR, Value, Context.GuestEntry);
    EmitMaskWidth(Context.Function, Width);
    if (Signed) {
      EmitSignExtendWidth(Context.Function, Width);
    }
    Context.Function.LocalSet(DestinationLocal);
  }

  void EmitCombineNarrowDividend(LoweringContext& Context, IR::OrderedNodeWrapper Lower, IR::OrderedNodeWrapper Upper,
                                uint32_t Width, bool Signed) {
    auto& Function = Context.Function;
    // The IR represents a double-width dividend as Upper:Lower. Mask each
    // half independently before combining it so upper garbage cannot change
    // the guest dividend.
    EmitValue(Function, Context.IR, Lower, Context.GuestEntry);
    EmitMaskWidth(Function, Width);
    Function.LocalSet(WasmScratchLocal0);

    EmitValue(Function, Context.IR, Upper, Context.GuestEntry);
    EmitMaskWidth(Function, Width);
    Function.I64Const(Width);
    Function.I64Shl();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Or();
    if (Signed && Width * 2 < 64) {
      EmitSignExtendWidth(Function, Width * 2);
    }
    Function.LocalSet(WasmScratchLocal0);
  }

  IR::BreakDefinition IntegerDivideFault() {
    return IR::BreakDefinition {
      .ErrorRegister = 0,
      .Signal = SIGFPE,
      .TrapNumber = 0,
      .si_code = FPE_INTDIV,
    };
  }

  void EmitGuestFaultIf(LoweringContext& Context) {
    auto& Function = Context.Function;
    Function.If();
    EmitGuestFaultExit(Context, IntegerDivideFault(), true);
    Function.End();
  }

  void EmitRequireNarrowQuotientFits(LoweringContext& Context, uint32_t QuotientLocal, uint32_t Width, bool Signed) {
    auto& Function = Context.Function;
    if (Signed) {
      Function.LocalGet(QuotientLocal);
      EmitSignExtendWidth(Function, Width);
      Function.LocalGet(QuotientLocal);
      Function.I64Ne();
    } else {
      Function.LocalGet(QuotientLocal);
      Function.I64Const(Width);
      Function.I64ShrU();
      Function.I64Eqz();
      Function.I32Eqz();
    }
    EmitGuestFaultIf(Context);
  }

  void EmitCommitDivisionOutput(CodeEmitter::FunctionEmitter& Function, uint32_t SourceLocal,
                                std::optional<uint32_t> Destination, uint32_t Width) {
    if (!Destination) {
      return;
    }
    Function.LocalGet(SourceLocal);
    if (Width == 32) {
      NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    }
    Function.LocalSet(*Destination);
  }

  void EmitUnsignedLongDivide64(LoweringContext& Context, IR::OrderedNodeWrapper Lower, IR::OrderedNodeWrapper Upper,
                                IR::OrderedNodeWrapper Divisor, std::optional<uint32_t> QuotientDestination,
                                std::optional<uint32_t> RemainderDestination,
                                bool Signed) {
    auto& Function = Context.Function;

    // Keep the original three operands in scratch before any output register
    // is modified. For signed division, ArithmeticResult stores the two sign
    // bits: bit 0 is the dividend sign and bit 1 is the divisor sign.
    EmitValue(Function, Context.IR, Upper, Context.GuestEntry);
    Function.LocalSet(WasmScratchLocal0);
    EmitValue(Function, Context.IR, Divisor, Context.GuestEntry);
    Function.LocalSet(WasmScratchLocal1);
    EmitValue(Function, Context.IR, Lower, Context.GuestEntry);
    Function.LocalSet(WasmScratchLocal2);

    if (Signed) {
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(63);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64And();
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(63);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64And();
      Function.I64Const(1);
      Function.I64Shl();
      Function.I64Or();
      Function.LocalSet(WasmArithmeticResultLocal);
    } else {
      Function.I64Const(0);
      Function.LocalSet(WasmArithmeticResultLocal);
    }

    // Divide by zero and a 128-bit quotient wider than 64 bits are x86 #DE.
    // Transfer these faults to the synchronous guest-signal path.
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Eqz();
    EmitGuestFaultIf(Context);

    if (Signed) {
      // Convert the 128-bit dividend to its unsigned magnitude. For a
      // two-word two's-complement value, lowAbs = 0 - low and
      // highAbs = ~high + (lowAbs == 0).
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(1);
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Sub();
      Function.LocalSet(WasmScratchLocal2);

      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(-1);
      Function.I64Xor();
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Eqz();
      Function.I64ExtendI32U();
      Function.I64Add();
      Function.LocalSet(WasmScratchLocal0);
      Function.End();

      // abs(INT64_MIN) is the unsigned value 2^63 and remains representable.
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(2);
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Sub();
      Function.LocalSet(WasmScratchLocal1);
      Function.End();
    }

    // The 64-step restoring divide has a 64-bit quotient iff high < divisor.
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    Function.I64GeU();
    EmitGuestFaultIf(Context);

    // Fixed-count, statically expanded unsigned 128-by-64 restoring divide.
    // Scratch0 is the running remainder/high half, Scratch1 the divisor, and
    // Scratch2 shifts from the low half into the quotient.
    for (uint32_t Bit = 0; Bit < 64; ++Bit) {
      // Keep the old remainder's carry on the Wasm operand stack while the
      // shifted remainder and quotient are stored into their scratch locals.
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(63);
      Function.I64ShrU();
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(1);
      Function.I64Shl();
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(63);
      Function.I64ShrU();
      Function.I64Or();
      Function.LocalSet(WasmScratchLocal0);

      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(1);
      Function.I64Shl();
      Function.LocalSet(WasmScratchLocal2);

      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64GeU();
      Function.I64ExtendI32U();
      Function.I64Or();
      Function.I32WrapI64();
      Function.If();
      Function.LocalGet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Sub();
      Function.LocalSet(WasmScratchLocal0);
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(1);
      Function.I64Or();
      Function.LocalSet(WasmScratchLocal2);
      Function.End();
    }

    if (Signed) {
      // Reject a magnitude that cannot be represented with the quotient's
      // sign. The negative endpoint may have magnitude exactly 2^63.
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(1);
      Function.I64And();
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(1);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64And();
      Function.I64Xor();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(INT64_MIN);
      Function.I64GtU();
      EmitGuestFaultIf(Context);
      Function.Else();
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(INT64_MAX);
      Function.I64GtU();
      EmitGuestFaultIf(Context);
      Function.End();

      // Quotient sign is dividend XOR divisor; remainder sign follows the
      // dividend, matching signed x86 division.
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(1);
      Function.I64And();
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(1);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64And();
      Function.I64Xor();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Sub();
      Function.LocalSet(WasmScratchLocal2);
      Function.End();

      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(1);
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.I64Const(0);
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Sub();
      Function.LocalSet(WasmScratchLocal0);
      Function.End();
    }

    // Both signed-adjusted results are ready before committing either output.
    EmitCommitDivisionOutput(Function, WasmScratchLocal2, QuotientDestination, 64);
    EmitCommitDivisionOutput(Function, WasmScratchLocal0, RemainderDestination, 64);
  }

  template<typename OpType>
  void EmitDivision(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool Signed) {
    auto& Function = Context.Function;
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    const uint32_t Width = RequireDivisionWidth(IROp->Size);
    const auto QuotientDestination = DivisionOutputLocal(Op->OutQuotient, "quotient");
    const auto RemainderDestination = DivisionOutputLocal(Op->OutRemainder, "remainder");

    Require(!Op->Lower.IsInvalid() && !Op->Divisor.IsInvalid(), "Wasm64 integer division requires lower dividend and divisor operands");
    const bool HasUpper = !Op->Upper.IsInvalid();
    if (Width == 64 && HasUpper) {
      EmitUnsignedLongDivide64(Context, Op->Lower, Op->Upper, Op->Divisor, QuotientDestination, RemainderDestination, Signed);
      return;
    }

    // Preserve all inputs before writing either physical output register.
    if (Width <= 32 && HasUpper) {
      EmitCombineNarrowDividend(Context, Op->Lower, Op->Upper, Width, Signed);
    } else {
      EmitLoadDivisionOperand(Context, Op->Lower, Width, Signed, WasmScratchLocal0);
    }
    EmitLoadDivisionOperand(Context, Op->Divisor, Width, Signed, WasmScratchLocal1);

    // WebAssembly signed division traps for i64::MIN / -1. Check that case
    // explicitly as x86 #DE so it takes the same guest signal exit as the
    // divide-by-zero and quotient-width faults below.
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Eqz();
    EmitGuestFaultIf(Context);
    if (Signed) {
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(INT64_MIN);
      Function.I64Eq();
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(-1);
      Function.I64Eq();
      Function.I32And();
      EmitGuestFaultIf(Context);
    }

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    if (Signed) {
      Function.I64DivS();
    } else {
      Function.I64DivU();
    }
    Function.LocalSet(WasmScratchLocal2);

    if (Width < 64) {
      EmitRequireNarrowQuotientFits(Context, WasmScratchLocal2, Width, Signed);
    }

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    if (Signed) {
      Function.I64RemS();
    } else {
      Function.I64RemU();
    }
    Function.LocalSet(WasmArithmeticResultLocal);

    // Commit only after both results exist in scratch locals. The output
    // registers may alias Lower, Upper, or Divisor.
    EmitCommitDivisionOutput(Function, WasmScratchLocal2, QuotientDestination, Width);
    EmitCommitDivisionOutput(Function, WasmArithmeticResultLocal, RemainderDestination, Width);
  }
} // namespace

void EmitDivision(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_DIV: EmitDivision<IR::IROp_Div>(Context, CodeNode, IROp, true); return;
  case IR::IROps::OP_UDIV: EmitDivision<IR::IROp_UDiv>(Context, CodeNode, IROp, false); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
