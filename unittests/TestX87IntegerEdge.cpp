// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/X87IntegerEdgeState.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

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
  assert(CheckUnsupportedExt80Store(&Frame, 0x037E, 1, Bias));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 &&
         Frame.State.flags[X87FLAG_B_LOC] == 1);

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

  // 11. CommitScalarIntegerConversion propagates C1 (round-up sets 1; exact, round-down,
  //     FISTTP, overflow/IE, and unnormal clear stale C1=1 -> 0).
  struct C1IntCase {
    const char* Name;
    X87ExtractValue Val;
    X87IntegerStoreSize Size;
    uint16_t FCW;
    bool Trunc;
    uint64_t ExpBits;
    uint8_t ExpIE;
    uint8_t ExpPE;
    uint8_t ExpC1;
  };
  const C1IntCase C1Cases[] {
    {"1.5_rc0", {UINT64_C(0xC000000000000000), Bias}, X87IntegerStoreSize::Bits64, 0x037F, false, 2ULL, 0, 1, 1},
    {"1.5_rc1", {UINT64_C(0xC000000000000000), Bias}, X87IntegerStoreSize::Bits64, 0x077F, false, 1ULL, 0, 1, 0},
    {"2.5_rc0", {UINT64_C(0xA000000000000000), Bias + 1}, X87IntegerStoreSize::Bits64, 0x037F, false, 2ULL, 0, 1, 0},
    {"-1.5_rc1", {UINT64_C(0xC000000000000000), SignBit | Bias}, X87IntegerStoreSize::Bits64, 0x077F, false, UINT64_C(-2), 0, 1, 1},
    {"-1.5_rc2", {UINT64_C(0xC000000000000000), SignBit | Bias}, X87IntegerStoreSize::Bits64, 0x0B7F, false, UINT64_C(-1), 0, 1, 0},
    {"fisttp_1.5", {UINT64_C(0xC000000000000000), Bias}, X87IntegerStoreSize::Bits64, 0x0B7F, true, 1ULL, 0, 1, 0},
    {"den1_rc2", {1ULL, 0}, X87IntegerStoreSize::Bits64, 0x0B7F, false, 1ULL, 0, 1, 1},
    {"den1_rc0", {1ULL, 0}, X87IntegerStoreSize::Bits64, 0x037F, false, 0ULL, 0, 1, 0},
    {"exact_1", {IntegerBit, Bias}, X87IntegerStoreSize::Bits32, 0x037F, false, 1ULL, 0, 0, 0},
    {"unnorm", {UINT64_C(0x4000000000000000), Bias}, X87IntegerStoreSize::Bits64, 0x037F, false, UINT64_C(0x8000000000000000), 1, 0, 0},
    {"i64max_rc0", {UINT64_C(0xFFFFFFFFFFFFFFFF), Bias + 62}, X87IntegerStoreSize::Bits64, 0x037F, false, UINT64_C(0x8000000000000000), 1, 0, 0},
  };
  int C1Failures = 0;
  for (const auto& C : C1Cases) {
    ResetFlags(Frame);
    Frame.State.flags[X87FLAG_C1_LOC] = C.ExpC1 ? 0 : 1; // Set opposite pre-C1 to catch stale retention.
    const auto Res = EvaluateX87IntegerStore(C.Val, C.Size, C.FCW, C.Trunc);
    const uint64_t GotBits = CommitScalarIntegerConversion(&Frame, C.FCW, C.Size, Res);
    const uint8_t GotIE = Frame.State.flags[X87FLAG_IE_LOC];
    const uint8_t GotPE = Frame.State.flags[X87FLAG_PE_LOC];
    const uint8_t GotC1 = Frame.State.flags[X87FLAG_C1_LOC];
    if (GotBits != C.ExpBits || GotIE != C.ExpIE || GotPE != C.ExpPE || GotC1 != C.ExpC1) {
      ++C1Failures;
      std::fprintf(stderr, "FAIL %s got=(0x%llx IE=%u PE=%u C1=%u) exp=(0x%llx IE=%u PE=%u C1=%u)\n",
                   C.Name, static_cast<unsigned long long>(GotBits), GotIE, GotPE, GotC1,
                   static_cast<unsigned long long>(C.ExpBits), C.ExpIE, C.ExpPE, C.ExpC1);
    }
  }
  assert(C1Failures == 0);

  return 0;
}
