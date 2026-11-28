// SPDX-License-Identifier: MIT
#include "Interface/Core/JIT/ArithmeticFlags.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <cassert>
#include <cstdint>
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
} // namespace

int main() {
  TestEmitAddSubNZCV();
  TestCarryArithmeticWidthsAndGarbageUpperBits();
  return 0;
}
