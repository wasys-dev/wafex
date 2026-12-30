// SPDX-License-Identifier: MIT
#pragma once

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Utils/LogManager.h>

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
// Use Wasm's natural wraparound width. Each reader emits a replayable i32
// operand independent of Result. Leave the packed condition bits on the stack.
template<typename EmitLeft, typename EmitRight>
inline void EmitI32AddSubFlags(CodeEmitter::FunctionEmitter& Function, bool Subtract, uint32_t Result,
                               EmitLeft Left, EmitRight Right,
                               uint32_t* LeftCacheSlot = nullptr, uint32_t* RightCacheSlot = nullptr) {
  // H2-w330: keep non-constant i32 operands in lazy i32 scratch locals so
  // each operand emits i32.wrap_i64 ONCE instead of 3-4 times per add/sub/cmp.
  const bool SameCache = (LeftCacheSlot != nullptr && RightCacheSlot == LeftCacheSlot);
  uint32_t LeftCached = UINT32_MAX;
  uint32_t RightCached = UINT32_MAX;
  const auto EmitLeftFirst = [&]() {
    Left();
    if (LeftCacheSlot != nullptr) {
      LeftCached = Function.AllocI32Scratch(*LeftCacheSlot);
      Function.LocalTee(LeftCached);
    }
  };
  const auto EmitLeftAgain = [&]() {
    if (LeftCached != UINT32_MAX) {
      Function.LocalGet(LeftCached);
    } else {
      Left();
    }
  };
  const auto EmitRightFirst = [&]() {
    if (SameCache && LeftCached != UINT32_MAX) {
      RightCached = LeftCached;
      Function.LocalGet(RightCached);
      return;
    }
    Right();
    if (RightCacheSlot != nullptr) {
      RightCached = Function.AllocI32Scratch(*RightCacheSlot);
      Function.LocalTee(RightCached);
    }
  };
  const auto EmitRightAgain = [&]() {
    if (RightCached != UINT32_MAX) {
      Function.LocalGet(RightCached);
    } else {
      Right();
    }
  };
  EmitLeftFirst();
  EmitRightFirst();
  if (Subtract) {
    Function.I32Sub();
  } else {
    Function.I32Add();
  }
  Function.LocalTee(Result);
  Function.I32Const(INT32_MIN);
  Function.I32And();

  Function.LocalGet(Result);
  Function.I32Eqz();
  Function.I32Const(30);
  Function.I32Shl();
  Function.I32Or();

  // The IR consumes no-borrow for subtraction and carry-out for addition.
  if (Subtract) {
    EmitLeftAgain();
    EmitRightAgain();
    Function.I32GeU();
  } else {
    Function.LocalGet(Result);
    EmitLeftAgain();
    Function.I32LtU();
  }
  Function.I32Const(29);
  Function.I32Shl();
  Function.I32Or();

  // Overflow requires a result sign change from Left. For subtraction
  // the operands have opposite signs. For addition both differ from Result.
  EmitLeftAgain();
  Function.LocalGet(Result);
  Function.I32Xor();
  if (Subtract) {
    EmitLeftAgain();
  } else {
    Function.LocalGet(Result);
  }
  EmitRightAgain();
  Function.I32Xor();
  Function.I32And();
  Function.I32Const(31);
  Function.I32ShrU();
  Function.I32Const(28);
  Function.I32Shl();
  Function.I32Or();
}

// Inputs are zero-extended to Width bits before this helper is called. The
// helper leaves those input locals untouched, writes the truncated arithmetic
// result to ResultLocal, and leaves the packed NZCV flags on the operand stack.
inline void EmitAddSubNZCV(CodeEmitter::FunctionEmitter& Function, uint32_t Width, bool Subtract,
                           uint32_t LeftLocal, uint32_t RightLocal, uint32_t ResultLocal) {
  if (Width != 8 && Width != 16 && Width != 32 && Width != 64) {
    ERROR_AND_DIE_FMT("Wasm64 add/sub flags require width 8, 16, 32, or 64, got {}", Width);
  }
  if (ResultLocal == LeftLocal || ResultLocal == RightLocal) {
    ERROR_AND_DIE_FMT("Wasm64 add/sub result local must not alias either input local");
  }

  Function.LocalGet(LeftLocal);
  Function.LocalGet(RightLocal);
  if (Subtract) {
    Function.I64Sub();
  } else {
    Function.I64Add();
  }
  if (Width == 32) {
    Function.I32WrapI64();
    Function.I64ExtendI32U();
  } else if (Width < 64) {
    const uint64_t WidthMask = (uint64_t {1} << Width) - 1;
    Function.I64Const(static_cast<int64_t>(WidthMask));
    Function.I64And();
  }
  Function.LocalSet(ResultLocal);

  // N = result[Width - 1].
  Function.LocalGet(ResultLocal);
  Function.I64Const(Width - 1);
  Function.I64ShrU();
  if (Width < 64) {
    Function.I64Const(1);
    Function.I64And();
  }
  Function.I64Const(31);
  Function.I64Shl();

  // Z = (result == 0).
  Function.LocalGet(ResultLocal);
  Function.I64Eqz();
  Function.I64ExtendI32U();
  Function.I64Const(30);
  Function.I64Shl();
  Function.I64Or();

  // C is ARM's no-borrow bit for subtraction and carry-out for addition.
  if (Subtract) {
    Function.LocalGet(LeftLocal);
    Function.LocalGet(RightLocal);
    Function.I64GeU();
  } else {
    Function.LocalGet(ResultLocal);
    Function.LocalGet(LeftLocal);
    Function.I64LtU();
  }
  Function.I64ExtendI32U();
  Function.I64Const(29);
  Function.I64Shl();
  Function.I64Or();

  // V = ((left ^ right) & (left ^ result))[sign] for SUB, with the first
  // term complemented for ADD.
  Function.LocalGet(LeftLocal);
  Function.LocalGet(RightLocal);
  Function.I64Xor();
  if (!Subtract) {
    Function.I64Const(-1);
    Function.I64Xor();
  }
  Function.LocalGet(LeftLocal);
  Function.LocalGet(ResultLocal);
  Function.I64Xor();
  Function.I64And();
  Function.I64Const(Width - 1);
  Function.I64ShrU();
  if (Width < 64) {
    Function.I64Const(1);
    Function.I64And();
  }
  Function.I64Const(28);
  Function.I64Shl();
  Function.I64Or();
}

// Same semantics as EmitAddSubNZCV, but packs NZCV directly as an i32 on top of the stack.
inline void EmitAddSubNZCVI32(CodeEmitter::FunctionEmitter& Function, uint32_t Width, bool Subtract,
                              uint32_t LeftLocal, uint32_t RightLocal, uint32_t ResultLocal) {
  if (Width != 8 && Width != 16 && Width != 32 && Width != 64) {
    ERROR_AND_DIE_FMT("Wasm64 add/sub flags require width 8, 16, 32, or 64, got {}", Width);
  }
  if (ResultLocal == LeftLocal || ResultLocal == RightLocal) {
    ERROR_AND_DIE_FMT("Wasm64 add/sub result local must not alias either input local");
  }

  Function.LocalGet(LeftLocal);
  Function.LocalGet(RightLocal);
  if (Subtract) {
    Function.I64Sub();
  } else {
    Function.I64Add();
  }
  if (Width == 32) {
    Function.I32WrapI64();
    Function.I64ExtendI32U();
  } else if (Width < 64) {
    const uint64_t WidthMask = (uint64_t {1} << Width) - 1;
    Function.I64Const(static_cast<int64_t>(WidthMask));
    Function.I64And();
  }
  Function.LocalSet(ResultLocal);

  // N = result[Width - 1] in bit 31.
  Function.LocalGet(ResultLocal);
  if (Width == 64) {
    // C3-w184: bit 63 -> bit 31 via (x <s 0) << 31 (-1 op, -1 wrap, -5 B vs shr 32; wrap; and INT32_MIN).
    Function.I64Const(0);
    Function.I64LtS();
    Function.I32Const(31);
    Function.I32Shl();
  } else {
    Function.I32WrapI64();
    if (Width == 8) {
      // C3-w227: ResultLocal is already masked to 8 bits; >127 << 31 saves -3 B (same 4 ops).
      Function.I32Const(127);
      Function.I32GtU();
      Function.I32Const(31);
      Function.I32Shl();
    } else if (Width == 16) {
      // C3-w227: ResultLocal is already masked to 16 bits; >32767 << 31 saves -2 B (same 4 ops).
      Function.I32Const(32767);
      Function.I32GtU();
      Function.I32Const(31);
      Function.I32Shl();
    } else {
      Function.I32Const(INT32_MIN);
      Function.I32And();
    }
  }

  // Z = (result == 0) in bit 30.
  Function.LocalGet(ResultLocal);
  Function.I64Eqz();
  Function.I32Const(30);
  Function.I32Shl();
  Function.I32Or();

  // C is ARM's no-borrow bit for subtraction and carry-out for addition in bit 29.
  if (Subtract) {
    Function.LocalGet(LeftLocal);
    Function.LocalGet(RightLocal);
    Function.I64GeU();
  } else {
    Function.LocalGet(ResultLocal);
    Function.LocalGet(LeftLocal);
    Function.I64LtU();
  }
  Function.I32Const(29);
  Function.I32Shl();
  Function.I32Or();

  // V in bit 28: ((L ^ R) & (L ^ Res))[sign] for SUB, ((L ^ Res) & (R ^ Res))[sign] for ADD.
  Function.LocalGet(LeftLocal);
  Function.LocalGet(ResultLocal);
  Function.I64Xor();
  Function.LocalGet(Subtract ? LeftLocal : ResultLocal);
  Function.LocalGet(RightLocal);
  Function.I64Xor();
  Function.I64And();
  if (Width == 64) {
    // C3-w184: bit 63 -> bit 28 via (x <s 0) << 28 (-1 op, -1 wrap, -5 B vs shr 35; wrap; and 1<<28).
    Function.I64Const(0);
    Function.I64LtS();
    Function.I32Const(28);
    Function.I32Shl();
  } else {
    Function.I32WrapI64();
    if (Width == 32) {
      // C3-w227: Match EmitI32AddSubFlags: (x >>u 31) << 28 saves -4 B (same 4 ops vs shr 3; and 1<<28).
      Function.I32Const(31);
      Function.I32ShrU();
      Function.I32Const(28);
      Function.I32Shl();
    } else if (Width == 8) {
      // Inputs and ResultLocal are zero-extended to 8 bits, so >127 << 28 saves -3 B.
      Function.I32Const(127);
      Function.I32GtU();
      Function.I32Const(28);
      Function.I32Shl();
    } else if (Width == 16) {
      // Inputs and ResultLocal are zero-extended to 16 bits, so >32767 << 28 saves -2 B.
      Function.I32Const(32767);
      Function.I32GtU();
      Function.I32Const(28);
      Function.I32Shl();
    } else {
      if (Width < 29) {
        Function.I32Const(static_cast<int32_t>(29 - Width));
        Function.I32Shl();
      } else {
        Function.I32Const(static_cast<int32_t>(Width - 29));
        Function.I32ShrU();
      }
      Function.I32Const(1 << 28);
      Function.I32And();
    }
  }
  Function.I32Or();
}

enum class FusedCompareCond : uint8_t {
  EQ = 0,
  NEQ = 1,
  UGE = 2,
  ULT = 3,
  MI = 4,
  PL = 5,
  // 6 (VS) and 7 (VC) require overflow evaluation and are not directly fused.
  UGT = 8,
  ULE = 9,
  SGE = 10,
  SLT = 11,
  SGT = 12,
  SLE = 13,
};

namespace Detail {
inline bool IsSupportedFlagWidth(uint8_t Width) {
  return Width == 8 || Width == 16 || Width == 32 || Width == 64;
}

inline void EmitCompareOperand(CodeEmitter::FunctionEmitter& Function, uint8_t Width, bool Signed, uint32_t Local) {
  Function.LocalGet(Local);
  if (Width == 64) {
    return;
  }
  if (Signed) {
    const int64_t Shift = 64 - Width;
    Function.I64Const(Shift);
    Function.I64Shl();
    Function.I64Const(Shift);
    Function.I64ShrS();
  } else if (Width == 32) {
    Function.I32WrapI64();
    Function.I64ExtendI32U();
  } else {
    const uint64_t Mask = (1ULL << Width) - 1ULL;
    Function.I64Const(static_cast<int64_t>(Mask));
    Function.I64And();
  }
}
} // namespace Detail

/**
 * Emits a direct Wasm i32 comparison (0 or 1) for `cmp LeftLocal, RightLocal`
 * without materializing intermediate NZCV flags. Returns false (emitting no
 * bytes) for unsupported widths or overflow-dependent conditions (VS/VC).
 */
inline bool TryEmitFusedCompareCondition(CodeEmitter::FunctionEmitter& Function, uint8_t Width, uint8_t CondIndex,
                                         uint32_t LeftLocal, uint32_t RightLocal) {
  if (!Detail::IsSupportedFlagWidth(Width)) {
    return false;
  }

  switch (static_cast<FusedCompareCond>(CondIndex)) {
  case FusedCompareCond::EQ:
  case FusedCompareCond::NEQ:
  case FusedCompareCond::UGE:
  case FusedCompareCond::ULT:
  case FusedCompareCond::UGT:
  case FusedCompareCond::ULE: {
    Detail::EmitCompareOperand(Function, Width, false, LeftLocal);
    Detail::EmitCompareOperand(Function, Width, false, RightLocal);
    switch (static_cast<FusedCompareCond>(CondIndex)) {
    case FusedCompareCond::EQ: Function.I64Eq(); break;
    case FusedCompareCond::NEQ: Function.I64Ne(); break;
    case FusedCompareCond::UGE: Function.I64GeU(); break;
    case FusedCompareCond::ULT: Function.I64LtU(); break;
    case FusedCompareCond::UGT: Function.I64GtU(); break;
    case FusedCompareCond::ULE: Function.I64LeU(); break;
    default: break;
    }
    return true;
  }

  case FusedCompareCond::SGE:
  case FusedCompareCond::SLT:
  case FusedCompareCond::SGT:
  case FusedCompareCond::SLE: {
    Detail::EmitCompareOperand(Function, Width, true, LeftLocal);
    Detail::EmitCompareOperand(Function, Width, true, RightLocal);
    switch (static_cast<FusedCompareCond>(CondIndex)) {
    case FusedCompareCond::SGE: Function.I64GeS(); break;
    case FusedCompareCond::SLT: Function.I64LtS(); break;
    case FusedCompareCond::SGT: Function.I64GtS(); break;
    case FusedCompareCond::SLE: Function.I64LeS(); break;
    default: break;
    }
    return true;
  }

  case FusedCompareCond::MI:
  case FusedCompareCond::PL: {
    Function.LocalGet(LeftLocal);
    Function.LocalGet(RightLocal);
    Function.I64Sub();
    if (Width == 64) {
      Function.I64Const(0);
      if (CondIndex == static_cast<uint8_t>(FusedCompareCond::MI)) {
        Function.I64LtS();
      } else {
        Function.I64GeS();
      }
    } else {
      Function.I64Const(Width - 1);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64And();
      Function.I32WrapI64();
      if (CondIndex == static_cast<uint8_t>(FusedCompareCond::PL)) {
        Function.I32Eqz();
      }
    }
    return true;
  }

  default:
    return false;
  }
}

/**
 * Emits a fused compare-and-branch to `LabelDepth` (relative to the current
 * control depth before emitting) without materializing intermediate NZCV flags.
 * Returns false (emitting no bytes) if the condition or depth is unsupported.
 */
inline bool TryEmitFusedCompareAndBranch(CodeEmitter::FunctionEmitter& Function, uint8_t Width, uint8_t CondIndex,
                                         uint32_t LeftLocal, uint32_t RightLocal, uint32_t LabelDepth) {
  if (LabelDepth > Function.CurrentControlDepth()) {
    return false;
  }
  if (!TryEmitFusedCompareCondition(Function, Width, CondIndex, LeftLocal, RightLocal)) {
    return false;
  }
  Function.If();
  (void)Function.Br(LabelDepth + 1);
  Function.End();
  return true;
}
} // namespace FEXCore::CPU::Wasm64
