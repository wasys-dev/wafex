// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/X87IntegerEdgeState.h"

#include <cassert>
#include <cstdint>

namespace {
using namespace FEXCore::CPU;
using namespace FEXCore::CPU::X87IntegerEdge;
using namespace FEXCore::X86State;

constexpr uint64_t IntegerBit = X87ExtractDetail::IntegerBit;
constexpr uint16_t MaxExponent = X87ExtractDetail::MaxExponent;
constexpr uint16_t Bias = X87ExtractDetail::ExponentBias;
constexpr uint16_t SignBit = X87ExtractDetail::SignBit;

void ResetFlags(FEXCore::Core::CpuStateFrame& Frame) {
  for (unsigned i = X87FLAG_IE_LOC; i <= X87FLAG_B_LOC; ++i) {
    Frame.State.flags[i] = 0;
  }
}
} // namespace

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  // 1. Out-of-range int16/int32/int64 conversion with fractional part (e.g., 40000.5 -> int16):
  //    MUST raise IE, suppress PE, and return sign-extended indefinite.
  ResetFlags(Frame);
  const X87ExtractValue FortyThousandHalf {uint64_t {80001} << 47, Bias + 15};
  auto Res16 = EvaluateX87IntegerStore(FortyThousandHalf, X87IntegerStoreSize::Bits16, 0x037E, false);
  uint64_t Scalar16 = CommitScalarIntegerConversion(&Frame, 0x037E, X87IntegerStoreSize::Bits16, Res16);
  assert(Scalar16 == static_cast<uint64_t>(static_cast<int64_t>(INT16_MIN)));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 0);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 2. Rounding overflow (32767.6 -> 32768 in int16 RNE): raises ONLY IE, suppresses PE.
  ResetFlags(Frame);
  const X87ExtractValue NearLimit16 {uint64_t {0x7fff99999999999aULL} << 1, Bias + 14};
  auto Res16Round = EvaluateX87IntegerStore(NearLimit16, X87IntegerStoreSize::Bits16, 0x037F, false);
  uint64_t Scalar16Round = CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits16, Res16Round);
  assert(Scalar16Round == static_cast<uint64_t>(static_cast<int64_t>(INT16_MIN)));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 0);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 0);

  // 3. Unsupported encoding (Exponent != 0, IntegerBit == 0) in int32/int64: raises IE (+ ES/B if unmasked), suppresses PE.
  ResetFlags(Frame);
  auto Res32Unsup = EvaluateX87IntegerStore({1, Bias}, X87IntegerStoreSize::Bits32, 0x037E, false);
  uint64_t Scalar32Unsup = CommitScalarIntegerConversion(&Frame, 0x037E, X87IntegerStoreSize::Bits32, Res32Unsup);
  assert(Scalar32Unsup == static_cast<uint64_t>(static_cast<int64_t>(INT32_MIN)));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 0);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 4. SNaN / Inf in int64: raises IE, returns INT64_MIN, suppresses PE.
  ResetFlags(Frame);
  auto Res64Inf = EvaluateX87IntegerStore({IntegerBit, SignBit | MaxExponent}, X87IntegerStoreSize::Bits64, 0x037F, true);
  uint64_t Scalar64Inf = CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits64, Res64Inf);
  assert(Scalar64Inf == static_cast<uint64_t>(INT64_MIN));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  // 5. Inexact FISTTP (1.75 -> 1) with unmasked PM (FCW=0x035F): sets PE + ES + B.
  ResetFlags(Frame);
  auto Res32Trunc = EvaluateX87IntegerStore({uint64_t {7} << 61, Bias}, X87IntegerStoreSize::Bits32, 0x035F, true);
  uint64_t Scalar32Trunc = CommitScalarIntegerConversion(&Frame, 0x035F, X87IntegerStoreSize::Bits32, Res32Trunc);
  assert(Scalar32Trunc == 1);
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_PE_LOC] == 1);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 6. Float32/Float64 SNaN load & Unsupported ext80 store checks.
  assert(IsFloat32SNaN(0x7f800001u) && !IsFloat32SNaN(0x7fc00001u));
  assert(IsFloat64SNaN(UINT64_C(0x7ff0000000000001)) && !IsFloat64SNaN(UINT64_C(0x7ff8000000000001)));

  ResetFlags(Frame);
  RecordFloatLoadSNaN(&Frame, 0x037E, IsFloat32SNaN(0x7f800001u));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 &&
         Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  Frame.State.flags[X87FLAG_C1_LOC] = 1;
  assert(CheckUnsupportedExt80Store(&Frame, 0x037E, 1, Bias));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 &&
         Frame.State.flags[X87FLAG_B_LOC] == 1 && Frame.State.flags[X87FLAG_C1_LOC] == 0);

  // 7. Exact boundaries (INT16_MIN, INT16_MAX, INT32_MIN, INT64_MIN): IE=0, PE=0.
  ResetFlags(Frame);
  auto Res16Min = EvaluateX87IntegerStore({IntegerBit, SignBit | (Bias + 15)}, X87IntegerStoreSize::Bits16, 0x037F, false);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits16, Res16Min) ==
         static_cast<uint64_t>(static_cast<int64_t>(INT16_MIN)));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  ResetFlags(Frame);
  auto Res16Max = EvaluateX87IntegerStore({uint64_t {0x7fff} << 49, Bias + 14}, X87IntegerStoreSize::Bits16, 0x037F, false);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits16, Res16Max) == 32767ULL);
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  ResetFlags(Frame);
  auto Res32Min = EvaluateX87IntegerStore({IntegerBit, SignBit | (Bias + 31)}, X87IntegerStoreSize::Bits32, 0x037F, false);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits32, Res32Min) ==
         static_cast<uint64_t>(static_cast<int64_t>(INT32_MIN)));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  ResetFlags(Frame);
  auto Res64Min = EvaluateX87IntegerStore({IntegerBit, SignBit | (Bias + 63)}, X87IntegerStoreSize::Bits64, 0x037F, false);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits64, Res64Min) ==
         static_cast<uint64_t>(INT64_MIN));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  // 8. One-past-boundary overflow (+32768.0 -> int16, +2147483648.0 -> int32) and QNaN: IE=1, PE=0, indefinite.
  ResetFlags(Frame);
  auto Res16Over = EvaluateX87IntegerStore({IntegerBit, Bias + 15}, X87IntegerStoreSize::Bits16, 0x037F, false);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits16, Res16Over) ==
         static_cast<uint64_t>(static_cast<int64_t>(INT16_MIN)));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  ResetFlags(Frame);
  auto Res32Over = EvaluateX87IntegerStore({IntegerBit, Bias + 31}, X87IntegerStoreSize::Bits32, 0x037F, false);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits32, Res32Over) ==
         static_cast<uint64_t>(static_cast<int64_t>(INT32_MIN)));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  ResetFlags(Frame);
  auto Res16QNaN = EvaluateX87IntegerStore({IntegerBit | (uint64_t {1} << 62), MaxExponent}, X87IntegerStoreSize::Bits16, 0x037F, false);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits16, Res16QNaN) ==
         static_cast<uint64_t>(static_cast<int64_t>(INT16_MIN)));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  // 9. All 4 rounding modes on -2.5 (RNE=-2, Floor=-3, Ceil=-2, Trunc=-2) and -0.0 -> 0.
  const X87ExtractValue NegTwoPointFive {uint64_t {5} << 61, SignBit | (Bias + 1)};
  struct RoundCase {
    uint16_t FCW;
    int64_t Expected;
  };
  for (const auto& RC : {RoundCase {0x037F, -2}, RoundCase {0x077F, -3}, RoundCase {0x0B7F, -2}, RoundCase {0x0F7F, -2}}) {
    ResetFlags(Frame);
    auto Res = EvaluateX87IntegerStore(NegTwoPointFive, X87IntegerStoreSize::Bits32, RC.FCW, false);
    assert(CommitScalarIntegerConversion(&Frame, RC.FCW, X87IntegerStoreSize::Bits32, Res) ==
           static_cast<uint64_t>(RC.Expected));
    assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_PE_LOC] == 1);
  }

  ResetFlags(Frame);
  auto ResNegZero = EvaluateX87IntegerStore({0, SignBit}, X87IntegerStoreSize::Bits64, 0x037F, false);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits64, ResNegZero) == 0ULL);
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_PE_LOC] == 0);

  // 10. Masked PM on inexact conversion (1.75 -> 1) sets PE=1, ES=0;
  //     RecordFloatLoadSNaN(false) and valid CheckUnsupportedExt80Store do not set IE/ES.
  ResetFlags(Frame);
  auto Res32MaskedPE = EvaluateX87IntegerStore({uint64_t {7} << 61, Bias}, X87IntegerStoreSize::Bits32, 0x037F, true);
  assert(CommitScalarIntegerConversion(&Frame, 0x037F, X87IntegerStoreSize::Bits32, Res32MaskedPE) == 1ULL);
  assert(Frame.State.flags[X87FLAG_PE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  ResetFlags(Frame);
  RecordFloatLoadSNaN(&Frame, 0x037E, IsFloat32SNaN(0x7fc00001u));
  assert(!CheckUnsupportedExt80Store(&Frame, 0x037E, IntegerBit, Bias));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  // 11. CommitFloatStoreStatus: exact/zero/inf/NaN/unmasked OE/UE clear C1,
  //     inexact/masked OE/masked UE set C1 iff |Result| > |Input|,
  //     and UM=0 exact subnormal raises UE + ES + B with C1=0.
  auto CheckF64Store = [&](uint16_t FCW, uint64_t InSig, uint16_t InSE, uint64_t ResBits, uint8_t SFFlags,
                           uint8_t ExpUE, uint8_t ExpOE, uint8_t ExpPE, uint8_t ExpC1, uint8_t ExpES) {
    ResetFlags(Frame);
    Frame.State.flags[X87FLAG_C1_LOC] = static_cast<uint8_t>(ExpC1 ^ 1u);
    const bool Sub = (ResBits & UINT64_C(0x7ff0000000000000)) == 0 &&
                     (ResBits & UINT64_C(0x000fffffffffffff)) != 0;
    uint64_t AbsSig = 0;
    int32_t AbsExp = 0;
    Float64AbsToExt80(ResBits & UINT64_C(0x7fffffffffffffff), AbsSig, AbsExp);
    CommitFloatStoreStatus(&Frame, FCW, InSig, InSE, SFFlags, Sub, AbsSig, AbsExp);
    assert(Frame.State.flags[X87FLAG_UE_LOC] == ExpUE);
    assert(Frame.State.flags[X87FLAG_OE_LOC] == ExpOE);
    assert(Frame.State.flags[X87FLAG_PE_LOC] == ExpPE);
    assert(Frame.State.flags[X87FLAG_C1_LOC] == ExpC1);
    assert(Frame.State.flags[X87FLAG_ES_LOC] == ExpES);
  };
  // Exact and zero clear stale C1=1.
  CheckF64Store(0x037F, IntegerBit, Bias, UINT64_C(0x3ff0000000000000), 0, 0, 0, 0, 0, 0);
  CheckF64Store(0x037F, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  // Inexact normal RC=0..3: rdn_pos (1+eps) and rdn_neg (-(1+eps)).
  CheckF64Store(0x037F, IntegerBit | 1, Bias, UINT64_C(0x3ff0000000000000), 1, 0, 0, 1, 0, 0);
  CheckF64Store(0x037F, IntegerBit | 1, SignBit | Bias, UINT64_C(0xbff0000000000000), 1, 0, 0, 1, 0, 0);
  CheckF64Store(0x077F, IntegerBit | 1, SignBit | Bias, UINT64_C(0xbff0000000000001), 1, 0, 0, 1, 1, 0);
  CheckF64Store(0x0B7F, IntegerBit | 1, Bias, UINT64_C(0x3ff0000000000001), 1, 0, 0, 1, 1, 0);
  // Masked overflow RC=0..3: +-inf -> C1=1, +-MAX -> C1=0.
  CheckF64Store(0x037F, IntegerBit, 0x4500, UINT64_C(0x7ff0000000000000), 5, 0, 1, 1, 1, 0);
  CheckF64Store(0x077F, IntegerBit, 0x4500, UINT64_C(0x7fefffffffffffff), 5, 0, 1, 1, 0, 0);
  CheckF64Store(0x0B7F, IntegerBit, 0xC500, UINT64_C(0xffefffffffffffff), 5, 0, 1, 1, 0, 0);
  CheckF64Store(0x077F, IntegerBit, 0xC500, UINT64_C(0xfff0000000000000), 5, 0, 1, 1, 1, 0);
  // Masked underflow RC=0..2: +-0 -> C1=0, +-minSub -> C1=1.
  CheckF64Store(0x037F, IntegerBit, 0x3B00, 0, 3, 1, 0, 1, 0, 0);
  CheckF64Store(0x0B7F, IntegerBit, 0x3B00, 1, 3, 1, 0, 1, 1, 0);
  CheckF64Store(0x077F, IntegerBit, 0xBB00, UINT64_C(0x8000000000000001), 3, 1, 0, 1, 1, 0);
  // Exact subnormal (2^-1023): UM=1 -> UE=0, C1=0; UM=0 -> UE=1, ES=1, C1=0.
  CheckF64Store(0x037F, IntegerBit, Bias - 1023, UINT64_C(0x0008000000000000), 0, 0, 0, 0, 0, 0);
  CheckF64Store(0x036F, IntegerBit, Bias - 1023, UINT64_C(0x0008000000000000), 0, 1, 0, 0, 0, 1);
  // Inexact subnormal RC=2: UM=1 -> C1=1; UM=0 -> C1=0, ES=1.
  CheckF64Store(0x0B7F, IntegerBit | 1, Bias - 1023, UINT64_C(0x0008000000000001), 3, 1, 0, 1, 1, 0);
  CheckF64Store(0x0B6F, IntegerBit | 1, Bias - 1023, UINT64_C(0x0008000000000001), 3, 1, 0, 1, 0, 1);
  // Pseudo-denormal RC=2 -> minSub -> C1=1; true denormal RC=0 -> 0 -> C1=0.
  CheckF64Store(0x0B7F, IntegerBit, 0, 1, 3, 1, 0, 1, 1, 0);
  CheckF64Store(0x037F, 1, 0, 0, 3, 1, 0, 1, 0, 0);
  // Unmasked OM=0 -> C1=0, ES=1; unmasked PM=0 round-up -> C1=1, ES=1.
  CheckF64Store(0x0B77, IntegerBit, 0x4500, UINT64_C(0x7ff0000000000000), 5, 0, 1, 1, 0, 1);
  CheckF64Store(0x035F, IntegerBit | 0x401, Bias, UINT64_C(0x3ff0000000000001), 1, 0, 0, 1, 1, 1);
  // Inf / QNaN -> C1=0.
  CheckF64Store(0x037F, IntegerBit, MaxExponent, UINT64_C(0x7ff0000000000000), 0, 0, 0, 0, 0, 0);
  CheckF64Store(0x037F, IntegerBit | (uint64_t {1} << 62), MaxExponent, UINT64_C(0x7ff8000000000000), 0, 0, 0, 0, 0, 0);

  // f32 subnormal exact (UM=0 -> UE=1, ES=1, C1=0) and masked RC=2 minSub (C1=1).
  ResetFlags(Frame);
  Frame.State.flags[X87FLAG_C1_LOC] = 1;
  uint64_t F32Sig = 0;
  int32_t F32Exp = 0;
  Float32AbsToExt80(0x00400000u, F32Sig, F32Exp);
  CommitFloatStoreStatus(&Frame, 0x036F, IntegerBit, Bias - 127, 0, true, F32Sig, F32Exp);
  assert(Frame.State.flags[X87FLAG_UE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 &&
         Frame.State.flags[X87FLAG_C1_LOC] == 0);
  ResetFlags(Frame);
  Float32AbsToExt80(0x00000001u, F32Sig, F32Exp);
  CommitFloatStoreStatus(&Frame, 0x0B7F, IntegerBit, Bias - 149 - 10, 3, true, F32Sig, F32Exp);
  assert(Frame.State.flags[X87FLAG_UE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 1 &&
         Frame.State.flags[X87FLAG_C1_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  return 0;
}
