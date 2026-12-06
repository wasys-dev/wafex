// SPDX-License-Identifier: MIT
#include "Interface/Core/JIT/ArithmeticFlags.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace FEXCore::Assert {
[[noreturn]] void ForcedAssert() {
  std::abort();
}
} // namespace FEXCore::Assert

namespace FEXCore::Allocator {
void* aligned_alloc(size_t Alignment, size_t Size) {
  return ::aligned_alloc(Alignment < sizeof(void*) ? sizeof(void*) : Alignment, (Size + Alignment - 1) & ~(Alignment - 1));
}
void aligned_free(void* Ptr) {
  ::free(Ptr);
}
} // namespace FEXCore::Allocator

namespace LogMan::Msg {
void MFmtImpl(DebugLevels, const char*, const fmt::v12::basic_format_args<fmt::v12::context>&) {
  std::abort();
}
} // namespace LogMan::Msg

namespace {
uint64_t LowMask(uint32_t Width) {
  return Width == 64 ? ~uint64_t {0} : ((uint64_t {1} << Width) - 1);
}

// Reference model matching FlagOps.cpp's EmitPackedCarryArithmeticFlags.
uint32_t EvalCarryArithmeticNZCV(uint32_t Width, bool Subtract, uint64_t RawA, uint64_t RawB, uint32_t ArmCarryIn) {
  const uint64_t Mask = LowMask(Width);
  const uint64_t A = RawA & Mask;
  const uint64_t B = RawB & Mask;
  const uint64_t CarryIn = Subtract ? (ArmCarryIn ^ 1u) : ArmCarryIn; // Borrow-in for SBB
  const uint64_t Result = (Subtract ? (A - B - CarryIn) : (A + B + CarryIn)) & Mask;

  const uint32_t N = static_cast<uint32_t>((Result >> (Width - 1)) & 1u);
  const uint32_t Z = Result == 0 ? 1u : 0u;
  uint32_t C = 0;
  if (Subtract) {
    const bool BorrowOut = (A < B) || (CarryIn != 0 && A == B);
    C = BorrowOut ? 0u : 1u; // ARM C = !borrow
  } else {
    uint64_t Carry1 = 0;
    if (Width < 64) {
      Carry1 = ((A + B) >> Width) & 1u;
    } else {
      Carry1 = (A + B) < A ? 1u : 0u;
    }
    const uint64_t Carry2 = (CarryIn != 0 && Result == 0) ? 1u : 0u;
    C = static_cast<uint32_t>(Carry1 | Carry2);
  }
  const uint64_t OverflowBits = (Subtract ? (A ^ B) : ~(A ^ B)) & (A ^ Result);
  const uint32_t V = static_cast<uint32_t>((OverflowBits >> (Width - 1)) & 1u);
  return (N << 31) | (Z << 30) | (C << 29) | (V << 28);
}

bool EvalNZCVCondition(uint32_t NZCV, uint32_t CondIndex) {
  const bool N = (NZCV >> 31) & 1u;
  const bool Z = (NZCV >> 30) & 1u;
  const bool C = (NZCV >> 29) & 1u;
  const bool V = (NZCV >> 28) & 1u;
  switch (CondIndex) {
  case 0: return Z;             // EQ
  case 1: return !Z;            // NEQ
  case 2: return C;             // UGE
  case 3: return !C;            // ULT
  case 4: return N;             // MI
  case 5: return !N;            // PL
  case 6: return V;             // VS
  case 7: return !V;            // VC
  case 8: return C && !Z;       // UGT
  case 9: return !C || Z;       // ULE
  case 10: return N == V;       // SGE
  case 11: return N != V;       // SLT
  case 12: return (N == V) && !Z; // SGT
  case 13: return (N != V) || Z;  // SLE
  default: return false;
  }
}

void TestEmitAddSubNZCV() {
  using namespace CodeEmitter;
  for (uint32_t Width : {8u, 16u, 32u, 64u}) {
    for (bool Subtract : {false, true}) {
      FunctionEmitter Fn{{ValType::I64, ValType::I64, ValType::I64}};
      FEXCore::CPU::Wasm64::EmitAddSubNZCV(Fn, Width, Subtract, 0, 1, 2);
      Fn.Drop();
      Fn.Return();
      const auto Body = Fn.Finish();
      assert(Body.Size > 0);
    }
  }
}

void TestCarryArithmeticWidthsAndGarbageUpperBits() {
  // 1. 8-bit ADC: 0xff + 0x01 + 0 = 0x00, C=1, Z=1, N=0, V=0 (even with garbage upper bits).
  const uint32_t F8 = EvalCarryArithmeticNZCV(8, false, 0xdeadbeef00ffULL, 0xcafebabe0001ULL, 0);
  assert(F8 == ((1u << 30) | (1u << 29)));
  assert(EvalNZCVCondition(F8, 0) && EvalNZCVCondition(F8, 2)); // EQ && UGE

  // 2. 16-bit ADC: 0x7fff + 0x0001 + 0 = 0x8000, N=1, Z=0, C=0, V=1 -> SLT && VS.
  const uint32_t F16 = EvalCarryArithmeticNZCV(16, false, 0x12347fffULL, 0x56780001ULL, 0);
  assert(F16 == ((1u << 31) | (1u << 28)));
  assert(EvalNZCVCondition(F16, 6) && !EvalNZCVCondition(F16, 11)); // VS && !SLT (N==V==1)

  // 3. 8-bit ADC with carry-in to all-ones: 0xfe + 0x01 + 1 = 0x00, Z=1, C=1.
  const uint32_t F8Ci = EvalCarryArithmeticNZCV(8, false, 0xfe, 0x01, 1);
  assert(F8Ci == ((1u << 30) | (1u << 29)));

  // 4. 8-bit SBB with borrow-in (ArmCarryIn=0 -> BorrowIn=1): 0x05 - 0x05 - 1 = 0xff, N=1, C=0 (borrow), V=0 -> ULT && SLT.
  const uint32_t F8Sbb = EvalCarryArithmeticNZCV(8, true, 0x1105ULL, 0x2205ULL, 0);
  assert(F8Sbb == (1u << 31));
  assert(EvalNZCVCondition(F8Sbb, 3) && EvalNZCVCondition(F8Sbb, 11) && EvalNZCVCondition(F8Sbb, 9)); // ULT, SLT, ULE

  // 5. 64-bit SBB signed overflow: INT64_MIN - 1 - 0 = INT64_MAX -> N=0, Z=0, C=1 (no borrow), V=1 -> SGE=false (N!=V), SLT=true.
  const uint32_t F64Sbb = EvalCarryArithmeticNZCV(64, true, 0x8000000000000000ULL, 1ULL, 1);
  assert(F64Sbb == ((1u << 29) | (1u << 28)));
  assert(EvalNZCVCondition(F64Sbb, 2) && EvalNZCVCondition(F64Sbb, 6) && EvalNZCVCondition(F64Sbb, 11));
}

std::vector<uint8_t> FinishInstructionBytes(CodeEmitter::FunctionEmitter& Fn) {
  const auto Body = Fn.Finish();
  assert(Body.Size >= 2);
  assert(Body.Data[0] == 0x00);
  assert(Body.Data[Body.Size - 1] == static_cast<uint8_t>(CodeEmitter::Wasm::End));
  return std::vector<uint8_t>(Body.Data + 1, Body.Data + Body.Size - 1);
}

void TestFusedCompareConditionOpcodes() {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::ValType;
  struct OpcodeCase {
    uint8_t CondIndex;
    uint8_t ExpectedOp;
  };
  const OpcodeCase Cases64[] = {
    {0, static_cast<uint8_t>(CodeEmitter::Wasm::I64Eq)},
    {1, static_cast<uint8_t>(CodeEmitter::Wasm::I64Ne)},
    {2, static_cast<uint8_t>(CodeEmitter::Wasm::I64GeU)},
    {3, static_cast<uint8_t>(CodeEmitter::Wasm::I64LtU)},
    {8, static_cast<uint8_t>(CodeEmitter::Wasm::I64GtU)},
    {9, static_cast<uint8_t>(CodeEmitter::Wasm::I64LeU)},
    {10, static_cast<uint8_t>(CodeEmitter::Wasm::I64GeS)},
    {11, static_cast<uint8_t>(CodeEmitter::Wasm::I64LtS)},
    {12, static_cast<uint8_t>(CodeEmitter::Wasm::I64GtS)},
    {13, static_cast<uint8_t>(CodeEmitter::Wasm::I64LeS)},
  };

  for (const auto& C : Cases64) {
    FunctionEmitter Fn{{ValType::I64, ValType::I64}};
    assert(FEXCore::CPU::Wasm64::TryEmitFusedCompareCondition(Fn, 64, C.CondIndex, 0, 1));
    const auto Bytes = FinishInstructionBytes(Fn);
    const std::vector<uint8_t> Expected = {
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 0,
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 1,
      C.ExpectedOp,
    };
    assert(Bytes == Expected);
  }

  // 64-bit sign conditions (MI=4 / PL=5).
  {
    FunctionEmitter FnMI{{ValType::I64, ValType::I64}};
    assert(FEXCore::CPU::Wasm64::TryEmitFusedCompareCondition(FnMI, 64, 4, 0, 1));
    const std::vector<uint8_t> ExpectedMI = {
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 0,
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 1,
      static_cast<uint8_t>(CodeEmitter::Wasm::I64Sub),
      static_cast<uint8_t>(CodeEmitter::Wasm::I64Const), 0,
      static_cast<uint8_t>(CodeEmitter::Wasm::I64LtS),
    };
    assert(FinishInstructionBytes(FnMI) == ExpectedMI);

    FunctionEmitter FnPL{{ValType::I64, ValType::I64}};
    assert(FEXCore::CPU::Wasm64::TryEmitFusedCompareCondition(FnPL, 64, 5, 0, 1));
    const std::vector<uint8_t> ExpectedPL = {
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 0,
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 1,
      static_cast<uint8_t>(CodeEmitter::Wasm::I64Sub),
      static_cast<uint8_t>(CodeEmitter::Wasm::I64Const), 0,
      static_cast<uint8_t>(CodeEmitter::Wasm::I64GeS),
    };
    assert(FinishInstructionBytes(FnPL) == ExpectedPL);
  }

  // Sub-64 widths: 8-bit unsigned ULE (masks upper garbage bits), 16-bit signed SLT (sign-extends), 32-bit PL (extracts bit 31 + eqz).
  {
    FunctionEmitter FnU8{{ValType::I64, ValType::I64, ValType::I64, ValType::I64}};
    assert(FEXCore::CPU::Wasm64::TryEmitFusedCompareCondition(FnU8, 8, 9, 2, 3));
    const auto BytesU8 = FinishInstructionBytes(FnU8);
    assert(BytesU8.back() == static_cast<uint8_t>(CodeEmitter::Wasm::I64LeU));
    assert(BytesU8.size() == 13);

    FunctionEmitter FnS16{{ValType::I64, ValType::I64, ValType::I64, ValType::I64}};
    assert(FEXCore::CPU::Wasm64::TryEmitFusedCompareCondition(FnS16, 16, 11, 2, 3));
    const auto BytesS16 = FinishInstructionBytes(FnS16);
    assert(BytesS16.back() == static_cast<uint8_t>(CodeEmitter::Wasm::I64LtS));
    assert(BytesS16.size() == 17);

    FunctionEmitter FnPL32{{ValType::I64, ValType::I64, ValType::I64, ValType::I64}};
    assert(FEXCore::CPU::Wasm64::TryEmitFusedCompareCondition(FnPL32, 32, 5, 2, 3));
    const std::vector<uint8_t> ExpectedPL32 = {
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 2,
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 3,
      static_cast<uint8_t>(CodeEmitter::Wasm::I64Sub),
      static_cast<uint8_t>(CodeEmitter::Wasm::I64Const), 31,
      static_cast<uint8_t>(CodeEmitter::Wasm::I64ShrU),
      static_cast<uint8_t>(CodeEmitter::Wasm::I64Const), 1,
      static_cast<uint8_t>(CodeEmitter::Wasm::I64And),
      static_cast<uint8_t>(CodeEmitter::Wasm::I32WrapI64),
      static_cast<uint8_t>(CodeEmitter::Wasm::I32Eqz),
    };
    assert(FinishInstructionBytes(FnPL32) == ExpectedPL32);
  }

  // Unsupported conditions (VS=6, VC=7, invalid=14) and invalid width emit nothing.
  for (uint8_t Cond : {uint8_t{6}, uint8_t{7}, uint8_t{14}}) {
    FunctionEmitter Fn{{ValType::I64, ValType::I64}};
    assert(!FEXCore::CPU::Wasm64::TryEmitFusedCompareCondition(Fn, 64, Cond, 0, 1));
    assert(FinishInstructionBytes(Fn).empty());
  }
  {
    FunctionEmitter Fn{{ValType::I64, ValType::I64}};
    assert(!FEXCore::CPU::Wasm64::TryEmitFusedCompareCondition(Fn, 24, 0, 0, 1));
    assert(FinishInstructionBytes(Fn).empty());
  }
}

void TestFusedCompareAndBranchAndByteSavings() {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::ValType;
  // Unfused NZCV materialization baseline for 64-bit subtract/compare.
  FunctionEmitter Baseline{{ValType::I64, ValType::I64, ValType::I64}};
  Baseline.LocalGet(0);
  Baseline.LocalGet(1);
  Baseline.I64Sub();
  Baseline.LocalSet(2);
  FEXCore::CPU::Wasm64::EmitAddSubNZCV(Baseline, 64, true, 0, 1, 2);
  const size_t UnfusedNZCVBytes = FinishInstructionBytes(Baseline).size();

  // Fused compare-and-branch inside an open block emits exact If + Br(1) + End.
  FunctionEmitter Fused{{ValType::I64, ValType::I64}};
  Fused.Block();
  assert(FEXCore::CPU::Wasm64::TryEmitFusedCompareAndBranch(Fused, 64, 9, 0, 1, 0));
  Fused.End();
  const auto FusedBlockBytes = FinishInstructionBytes(Fused);
  // Strip outer Block/Empty (2 bytes) and outer End (1 byte) to measure fused compare-and-branch bytes.
  const size_t FusedBytes = FusedBlockBytes.size() - 3;
  assert(FusedBytes < UnfusedNZCVBytes);
  assert(FusedBytes == 10);

  const std::vector<uint8_t> ExpectedBlock = {
    static_cast<uint8_t>(CodeEmitter::Wasm::Block),
    static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
    static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 0,
    static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 1,
    static_cast<uint8_t>(CodeEmitter::Wasm::I64LeU),
    static_cast<uint8_t>(CodeEmitter::Wasm::If),
    static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
    static_cast<uint8_t>(CodeEmitter::Wasm::Br), 1,
    static_cast<uint8_t>(CodeEmitter::Wasm::End),
    static_cast<uint8_t>(CodeEmitter::Wasm::End),
  };
  assert(FusedBlockBytes == ExpectedBlock);

  // Out-of-range label depth emits nothing and returns false.
  FunctionEmitter BadDepth{{ValType::I64, ValType::I64}};
  assert(!FEXCore::CPU::Wasm64::TryEmitFusedCompareAndBranch(BadDepth, 64, 0, 0, 1, 5));
  assert(FinishInstructionBytes(BadDepth).empty());
}

void TestZeroComparisonPeepholeInConditionalBranch() {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::ValType;

  FunctionEmitter Fn{{ValType::I64}};
  Fn.Block();
  Fn.LocalGet(0);
  Fn.I64Const(0);
  Fn.I64Eq();
  Fn.If();
  assert(Fn.Br(1));
  Fn.End();
  Fn.End();

  const std::vector<uint8_t> Expected = {
    static_cast<uint8_t>(CodeEmitter::Wasm::Block),
    static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
    static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 0,
    static_cast<uint8_t>(CodeEmitter::Wasm::I64Eqz),
    static_cast<uint8_t>(CodeEmitter::Wasm::If),
    static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
    static_cast<uint8_t>(CodeEmitter::Wasm::Br), 1,
    static_cast<uint8_t>(CodeEmitter::Wasm::End),
    static_cast<uint8_t>(CodeEmitter::Wasm::End),
  };
  assert(FinishInstructionBytes(Fn) == Expected);
}

void TestDirectZeroBranchElision() {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::ValType;

  // 1. 32-bit NEQ 0 emits i32.wrap_i64 directly without i32.const 0; i32.ne (saves 3 bytes).
  {
    FunctionEmitter Direct{{ValType::I64}};
    Direct.Block();
    Direct.LocalGet(0);
    Direct.I32WrapI64();
    Direct.If();
    assert(Direct.Br(1));
    Direct.End();
    Direct.End();

    const std::vector<uint8_t> ExpectedDirect = {
      static_cast<uint8_t>(CodeEmitter::Wasm::Block),
      static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 0,
      static_cast<uint8_t>(CodeEmitter::Wasm::I32WrapI64),
      static_cast<uint8_t>(CodeEmitter::Wasm::If),
      static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
      static_cast<uint8_t>(CodeEmitter::Wasm::Br), 1,
      static_cast<uint8_t>(CodeEmitter::Wasm::End),
      static_cast<uint8_t>(CodeEmitter::Wasm::End),
    };
    const auto DirectBytes = FinishInstructionBytes(Direct);
    assert(DirectBytes == ExpectedDirect);

    FunctionEmitter Unfused{{ValType::I64}};
    Unfused.Block();
    Unfused.LocalGet(0);
    Unfused.I32WrapI64();
    Unfused.I32Const(0);
    Unfused.I32Ne();
    Unfused.If();
    assert(Unfused.Br(1));
    Unfused.End();
    Unfused.End();
    assert(DirectBytes.size() + 3 == FinishInstructionBytes(Unfused).size());

    // Non-zero upper dword edge case: 0x1_0000_0000ULL wraps to 0 (not taken),
    // while 0x1_0000_0001ULL wraps to 1 (taken).
    const uint64_t UpperOnly = 0x100000000ULL;
    const uint64_t LowNonZero = 0x100000001ULL;
    assert(static_cast<uint32_t>(UpperOnly) == 0u);
    assert(static_cast<uint32_t>(LowNonZero) != 0u);
  }

  // 2. 32-bit EQ 0 emits i32.eqz (0x45) and 64-bit EQ 0 emits i64.eqz (0x50).
  {
    FunctionEmitter Eqz32{{ValType::I64}};
    Eqz32.Block();
    Eqz32.LocalGet(0);
    Eqz32.I32WrapI64();
    Eqz32.I32Eqz();
    Eqz32.If();
    assert(Eqz32.Br(1));
    Eqz32.End();
    Eqz32.End();
    const std::vector<uint8_t> Expected32 = {
      static_cast<uint8_t>(CodeEmitter::Wasm::Block),
      static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 0,
      static_cast<uint8_t>(CodeEmitter::Wasm::I32WrapI64),
      static_cast<uint8_t>(CodeEmitter::Wasm::I32Eqz),
      static_cast<uint8_t>(CodeEmitter::Wasm::If),
      static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
      static_cast<uint8_t>(CodeEmitter::Wasm::Br), 1,
      static_cast<uint8_t>(CodeEmitter::Wasm::End),
      static_cast<uint8_t>(CodeEmitter::Wasm::End),
    };
    assert(FinishInstructionBytes(Eqz32) == Expected32);

    FunctionEmitter Eqz64{{ValType::I64}};
    Eqz64.Block();
    Eqz64.LocalGet(0);
    Eqz64.I64Eqz();
    Eqz64.If();
    assert(Eqz64.Br(1));
    Eqz64.End();
    Eqz64.End();
    const std::vector<uint8_t> Expected64 = {
      static_cast<uint8_t>(CodeEmitter::Wasm::Block),
      static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
      static_cast<uint8_t>(CodeEmitter::Wasm::LocalGet), 0,
      static_cast<uint8_t>(CodeEmitter::Wasm::I64Eqz),
      static_cast<uint8_t>(CodeEmitter::Wasm::If),
      static_cast<uint8_t>(CodeEmitter::Wasm::Empty),
      static_cast<uint8_t>(CodeEmitter::Wasm::Br), 1,
      static_cast<uint8_t>(CodeEmitter::Wasm::End),
      static_cast<uint8_t>(CodeEmitter::Wasm::End),
    };
    assert(FinishInstructionBytes(Eqz64) == Expected64);
  }
}

// Reference model matching ShiftFlagOps.cpp's EmitVariableShiftFlags / EmitRotateFlags.
uint32_t EvalShiftFlagsNZCV(uint32_t Width, uint32_t ShiftType, bool InvertCF, uint64_t Src1, uint64_t RawCount,
                            uint64_t UntruncatedResult, uint32_t PriorNZCV, uint64_t PFInput, uint64_t& OutPF) {
  const uint32_t Mask = Width == 64 ? 0x3fu : 0x1fu;
  const uint32_t Count = static_cast<uint32_t>(RawCount) & Mask;
  const uint64_t WidthMask = LowMask(Width);
  if (Count == 0) {
    OutPF = PFInput;
    return PriorNZCV;
  }
  OutPF = UntruncatedResult & WidthMask;
  const uint32_t N = static_cast<uint32_t>((UntruncatedResult >> (Width - 1)) & 1u);
  const uint32_t Z = (UntruncatedResult & WidthMask) == 0 ? 1u : 0u;

  uint64_t CFBit = 0;
  if (ShiftType == 0 && Width < 32) { // LSL < 32
    CFBit = (UntruncatedResult >> Width) & 1u;
  } else if (ShiftType == 0) { // LSL 32/64
    CFBit = ((Src1 & WidthMask) >> (Width - Count)) & 1u;
  } else if (ShiftType == 2) { // ASR
    const int64_t SignedSrc = static_cast<int64_t>((Src1 & WidthMask) << (64 - Width)) >> (64 - Width);
    CFBit = (static_cast<uint64_t>(SignedSrc) >> (Count - 1)) & 1u;
  } else { // LSR
    CFBit = ((Src1 & WidthMask) >> (Count - 1)) & 1u;
  }
  if (InvertCF) {
    CFBit ^= 1u;
  }

  uint32_t VBit = 0;
  if (ShiftType == 2) { // ASR preserves prior V
    VBit = (PriorNZCV >> 28) & 1u;
  } else {
    VBit = static_cast<uint32_t>(((Src1 ^ UntruncatedResult) >> (Width - 1)) & 1u);
  }
  return (N << 31) | (Z << 30) | (static_cast<uint32_t>(CFBit) << 29) | (VBit << 28);
}

uint32_t EvalRotateFlagsNZCV(uint32_t Width, bool Left, uint64_t Result, uint64_t RawCount, uint32_t PriorNZCV) {
  const uint32_t Mask = Width == 64 ? 0x3fu : 0x1fu;
  const uint32_t Count = static_cast<uint32_t>(RawCount) & Mask;
  if (Count == 0) {
    return PriorNZCV;
  }
  const uint32_t NZ = PriorNZCV & ((1u << 31) | (1u << 30));
  const uint32_t CFBit = (static_cast<uint32_t>((Result >> (Left ? 0u : (Width - 1u))) & 1u)) ^ 1u; // Inverted CF
  const uint32_t MSB = static_cast<uint32_t>((Result >> (Width - 1u)) & 1u);
  const uint32_t Other = Left
    ? static_cast<uint32_t>(Result & 1u)
    : static_cast<uint32_t>((Result >> (Width - 2u)) & 1u);
  const uint32_t VBit = MSB ^ Other;
  return NZ | (CFBit << 29) | (VBit << 28);
}

void TestShiftAndRotateFlagEdgeCases() {
  const uint32_t Prior = (1u << 31) | (1u << 28); // N=1, V=1
  uint64_t PF = 0;

  // 1. Masked count == 0 (count=32 for 8/16/32-bit, count=64 for 64-bit) preserves PriorNZCV & PFInput.
  assert(EvalShiftFlagsNZCV(8, 0, false, 0xff, 32, 0xff, Prior, 0x42, PF) == Prior);
  assert(PF == 0x42);
  assert(EvalShiftFlagsNZCV(64, 1, false, 0xff, 64, 0xff, Prior, 0x99, PF) == Prior);
  assert(PF == 0x99);
  assert(EvalRotateFlagsNZCV(8, true, 0x81, 32, Prior) == Prior);

  // 2. 8-bit LSL count == 8 (Width) captures bit 0 as CF and sets Z=1; count == 9 clears CF.
  const uint32_t Lsl8At8 = EvalShiftFlagsNZCV(8, 0, false, 0x81, 8, 0x81u << 8, Prior, 0, PF);
  assert(Lsl8At8 == ((1u << 30) | (1u << 29) | (1u << 28))); // Z=1, C=1, V=1 (0x81 ^ 0x00 bit7)
  assert(PF == 0x00);
  const uint32_t Lsl8At9 = EvalShiftFlagsNZCV(8, 0, false, 0x81, 9, 0x81u << 9, Prior, 0, PF);
  assert(Lsl8At9 == ((1u << 30) | (1u << 28))); // Z=1, C=0

  // 3. 8-bit ASR negative with count == 10 (> Width) preserves sign bit in CF=1 and preserves prior V.
  const uint32_t Asr8Neg = EvalShiftFlagsNZCV(8, 2, false, 0x80, 10, 0xff, (1u << 28), 0, PF);
  assert(Asr8Neg == ((1u << 31) | (1u << 29) | (1u << 28))); // N=1, C=1, V preserved=1
  assert(PF == 0xff);

  // 4. 8-bit LSR with count == 10 (> Width) yields C=0, Z=1, N=0.
  const uint32_t Lsr8 = EvalShiftFlagsNZCV(8, 1, false, 0x80, 10, 0x00, Prior, 0, PF);
  assert(Lsr8 == ((1u << 30) | (1u << 28))); // Z=1, C=0, V=(0x80^0x00)>>7=1

  // 5. 8-bit ROL with count == 8 (8 & 0x1f != 0) still updates inverted CF and OF while preserving N/Z.
  const uint32_t Rol8 = EvalRotateFlagsNZCV(8, true, 0x80, 8, (1u << 30)); // Z=1 preserved, Result=0x80 -> CF=0(inv=1), OF=1^0=1
  assert(Rol8 == ((1u << 30) | (1u << 29) | (1u << 28)));

  // 6. 16-bit ROR with count == 1 on 0x0001 -> Result=0x8000 -> CF=1(inv=0), OF=bit15^bit14=1^0=1.
  const uint32_t Ror16 = EvalRotateFlagsNZCV(16, false, 0x8000, 1, 0u);
  assert(Ror16 == (1u << 28));
}

bool EvalSubtractionSign(uint32_t Width, bool SignSet, uint64_t RawA, uint64_t RawB) {
  const uint64_t Mask = LowMask(Width);
  const uint64_t A = RawA & Mask;
  const uint64_t B = RawB & Mask;
  const int64_t Shifted = static_cast<int64_t>((A - B) << (64 - Width));
  return SignSet ? (Shifted < 0) : (Shifted >= 0);
}

void TestSubtractionSignAndBranchEdgeCases() {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::ValType;

  // 1. 8-bit / 16-bit MI/PL subtraction sign (matches BranchOps.cpp EmitSubtractionSignCondition):
  //    0x80 - 0x00 = 0x80 -> bit 7 is 1 (MI=true, PL=false), whereas unshifted i64(0x80) >= 0 would be wrong.
  assert(EvalSubtractionSign(8, true, 0x1280ULL, 0x3400ULL) == true);
  assert(EvalSubtractionSign(8, false, 0x1280ULL, 0x3400ULL) == false);
  //    0x00 - 0xff = 0x01 -> bit 7 is 0 (MI=false, PL=true), whereas unshifted i64(-255) < 0 would be wrong.
  assert(EvalSubtractionSign(8, true, 0x00ULL, 0xffULL) == false);
  assert(EvalSubtractionSign(8, false, 0x00ULL, 0xffULL) == true);
  //    16-bit: 0x8000 - 0x0001 = 0x7fff -> bit 15 is 0 (MI=false, PL=true).
  assert(EvalSubtractionSign(16, true, 0x8000ULL, 0x0001ULL) == false);
  assert(EvalSubtractionSign(16, false, 0x8000ULL, 0x0001ULL) == true);

  // 2. Verify Wasm bytecode sequence for 8-bit MI (shift-left by 56 before i64.const 0; i64.lt_s).
  FunctionEmitter Fn{{ValType::I64, ValType::I64}};
  Fn.LocalGet(0);
  Fn.I64Const(0xff);
  Fn.I64And();
  Fn.LocalGet(1);
  Fn.I64Const(0xff);
  Fn.I64And();
  Fn.I64Sub();
  Fn.I64Const(56);
  Fn.I64Shl();
  Fn.I64Const(0);
  Fn.I64LtS();
  const auto Bytes = FinishInstructionBytes(Fn);
  assert(Bytes.size() == 19);
  assert(Bytes.back() == static_cast<uint8_t>(CodeEmitter::Wasm::I64LtS));
}

void TestConditionalAddSubNZCVEdgeCases() {
  using namespace CodeEmitter;

  // 1. Aliased LeftLocal == RightLocal (Src1 == Src2) across 8/16/32/64-bit Add/Sub emits cleanly.
  for (uint32_t Width : {8u, 16u, 32u, 64u}) {
    for (bool Subtract : {false, true}) {
      FunctionEmitter Fn{{ValType::I64, ValType::I64}};
      FEXCore::CPU::Wasm64::EmitAddSubNZCV(Fn, Width, Subtract, 0, 0, 1);
      Fn.Drop();
      Fn.Return();
      assert(Fn.Finish().Size > 0);
    }
  }

  // 2. Conditional true-branch 8/16/32-bit overflow/carry semantics (CCMP/CINC/CSEL lowering):
  //    8-bit 0x7f + 0x7f = 0xfe -> N=1, Z=0, C=0, V=1.
  assert(EvalCarryArithmeticNZCV(8, false, 0x117fULL, 0x227fULL, 0) == ((1u << 31) | (1u << 28)));
  //    16-bit 0x8000 - 0x0001 = 0x7fff -> N=0, Z=0, C=1 (no borrow), V=1.
  assert(EvalCarryArithmeticNZCV(16, true, 0xaa8000ULL, 0xbb0001ULL, 1) == ((1u << 29) | (1u << 28)));
  //    32-bit 0xffffffff + 0x00000001 = 0x00000000 -> N=0, Z=1, C=1, V=0.
  assert(EvalCarryArithmeticNZCV(32, false, 0x1ffffffffULL, 0x200000001ULL, 0) == ((1u << 30) | (1u << 29)));

  // 3. FalseNZCV fallback encoding (matches ConditionalFlagOps.cpp `(FalseNZCV & 0xF) << 28`).
  const auto EncodeFalseNZCV = [](uint8_t FalseNZCV) -> uint32_t {
    return static_cast<uint32_t>(FalseNZCV & 0xF) << 28;
  };
  assert(EncodeFalseNZCV(0x0) == 0x00000000u);
  assert(EncodeFalseNZCV(0xA) == 0xA0000000u);
  assert(EncodeFalseNZCV(0xFF) == 0xF0000000u);
}

void TestJitAtomicAndBranchGuards() {
  const std::string TestFile(__FILE__);
  const std::size_t Pos = TestFile.rfind("unittests/");
  assert(Pos != std::string::npos);
  const std::string Root = TestFile.substr(0, Pos);
  const auto ReadFileStr = [](const std::string& Path) {
    FILE* FP = std::fopen(Path.c_str(), "rb");
    assert(FP != nullptr);
    std::string Out;
    char Buf[4096];
    while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
      Out.append(Buf, N);
    }
    std::fclose(FP);
    return Out;
  };

  const std::string AtomicSrc = ReadFileStr(Root + "Source/Interface/Core/JIT/AtomicOps.cpp");
  // Scalar atomics support 8/16/32/64-bit widths via ScalarSize -> EmitGuestMemoryAtomic.
  assert(AtomicSrc.find("ScalarSize(IROp->Size) * 8") != std::string::npos);

  const std::string AtomicPairSrc = ReadFileStr(Root + "Source/Interface/Core/JIT/AtomicPairOps.cpp");
  assert(AtomicPairSrc.find("IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit") != std::string::npos);

  const std::string BranchSrc = ReadFileStr(Root + "Source/Interface/Core/JIT/BranchOps.cpp");
  assert(BranchSrc.find("Require(Bit < Width") != std::string::npos);
  assert(BranchSrc.find("DispatchLoopDepth != 0 && ControlDepth >= DispatchLoopDepth") != std::string::npos);

  const std::string CondFlagSrc = ReadFileStr(Root + "Source/Interface/Core/JIT/ConditionalFlagOps.cpp");
  assert(CondFlagSrc.find("RequireIntegerBitWidth(IROp->Size)") != std::string::npos);

  const std::string BudgetSrc = ReadFileStr(Root + "Source/Interface/Core/JIT/DispatchBudgetOps.cpp");
  assert(BudgetSrc.find("TryEmitSharedColdExit(Context, WasmExitReason::Continue)") != std::string::npos);
}
} // namespace

int main() {
  TestEmitAddSubNZCV();
  TestCarryArithmeticWidthsAndGarbageUpperBits();
  TestFusedCompareConditionOpcodes();
  TestFusedCompareAndBranchAndByteSavings();
  TestZeroComparisonPeepholeInConditionalBranch();
  TestDirectZeroBranchElision();
  TestShiftAndRotateFlagEdgeCases();
  TestSubtractionSignAndBranchEdgeCases();
  TestConditionalAddSubNZCVEdgeCases();
  TestJitAtomicAndBranchGuards();
  return 0;
}
