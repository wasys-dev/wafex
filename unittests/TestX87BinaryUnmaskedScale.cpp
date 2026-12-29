// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/X87BinaryUnmaskedScale.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {
using FEXCore::CPU::X87BinaryUnmasked::BuildRescalePlan;
using FEXCore::CPU::X87BinaryUnmasked::CheckBinaryStackEmptyTag;
using FEXCore::CPU::X87BinaryUnmasked::Ext80IntegerBit;
using FEXCore::CPU::X87BinaryUnmasked::Ext80Parts;
using FEXCore::CPU::X87BinaryUnmasked::RescaleMode;
using FEXCore::CPU::X87BinaryUnmasked::UnmaskedExponentBiasAdjust;
} // namespace

int main() {
  constexpr Ext80Parts Max80 {0, 0x7ffeu, UINT64_C(0xffffffffffffffff)};
  constexpr Ext80Parts NegMax80 {1, 0x7ffeu, UINT64_C(0xffffffffffffffff)};
  constexpr Ext80Parts MinNormal80 {0, 0x0001u, Ext80IntegerBit};
  constexpr Ext80Parts MinSub80 {0, 0x0000u, UINT64_C(0x0000000000000001)};
  constexpr Ext80Parts PseudoDen80 {0, 0x0000u, Ext80IntegerBit};
  constexpr Ext80Parts Two80 {0, 0x4000u, Ext80IntegerBit};
  constexpr Ext80Parts Half80 {0, 0x3ffeu, Ext80IntegerBit};
  constexpr Ext80Parts Three80 {0, 0x4000u, UINT64_C(0xc000000000000000)};
  constexpr Ext80Parts OneThird80 {0, 0x3ffdu, UINT64_C(0xaaaaaaaaaaaaaaaa)};
  constexpr Ext80Parts Zero80 {0, 0x0000u, 0};
  constexpr Ext80Parts Inf80 {0, 0x7fffu, Ext80IntegerBit};

  // 1. faddp(max, max) OM=0: both scaled by -24576 (0x7ffe -> 0x1ffe).
  {
    const auto Plan = BuildRescalePlan(0, Max80, Max80, Inf80, true);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Sign == 0 && Plan.Left.Exponent == 0x1ffeu && Plan.Left.Significand == Max80.Significand);
    assert(Plan.Right.Sign == 0 && Plan.Right.Exponent == 0x1ffeu && Plan.Right.Significand == Max80.Significand);
  }

  // 2. faddp(max, min) OM=0: tiny addend becomes sticky surrogate at ScaledMax - 200.
  {
    const auto Plan = BuildRescalePlan(0, Max80, MinNormal80, Inf80, true);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == 0x1ffeu && Plan.Left.Significand == Max80.Significand);
    assert(Plan.Right.Sign == 0 && Plan.Right.Exponent == 0x1ffeu - 200 && Plan.Right.Significand == Ext80IntegerBit);
  }

  // 3. fsubp(-max, max) OM=0: signs preserved.
  {
    const auto Plan = BuildRescalePlan(1, NegMax80, Max80, {1, 0x7fffu, Ext80IntegerBit}, true);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Sign == 1 && Plan.Left.Exponent == 0x1ffeu);
    assert(Plan.Right.Sign == 0 && Plan.Right.Exponent == 0x1ffeu);
  }

  // 4. faddp(max, 0) OM=0 (e.g. PC=53/24 rounding overflow): zero preserved.
  {
    const auto Plan = BuildRescalePlan(0, Max80, Zero80, Inf80, true);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == 0x1ffeu && Plan.Left.Significand == Max80.Significand);
    assert(Plan.Right.Exponent == 0 && Plan.Right.Significand == 0);
  }

  // 5. fmulp(max, max) OM=0: both scaled by -12288 (0x7ffe -> 0x4ffe).
  {
    const auto Plan = BuildRescalePlan(2, Max80, Max80, Inf80, true);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == 0x4ffeu && Plan.Right.Exponent == 0x4ffeu);
    assert(Plan.Left.Significand == Max80.Significand && Plan.Right.Significand == Max80.Significand);
  }

  // 6. fmulp(max, 2) OM=0: product shifted by -24576 (0x4ffe + 0x1000 - 0x3fff = 0x1fff).
  {
    const auto Plan = BuildRescalePlan(2, Max80, Two80, Inf80, true);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == 0x4ffeu && Plan.Right.Exponent == 0x1000u);
    assert(Plan.Left.Exponent + Plan.Right.Exponent - 0x3fff == 0x1fff);
  }

  // 7. fmulp(min, 0.5) UM=0: both scaled by +12288 (sum - 0x3fff = 0x6000).
  {
    const auto Plan = BuildRescalePlan(2, MinNormal80, Half80, {0, 0, Ext80IntegerBit >> 1}, false);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == 0x3001u && Plan.Right.Exponent == 0x6ffeu);
    assert(Plan.Left.Exponent + Plan.Right.Exponent - 0x3fff == 0x6000);
  }

  // 8. fmulp(min_sub, 0.5) UM=0: subnormal normalized (biased exp -62) then +12288.
  {
    const auto Plan = BuildRescalePlan(2, MinSub80, Half80, Zero80, false);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == static_cast<uint16_t>(-62 + 12288));
    assert(Plan.Left.Significand == Ext80IntegerBit);
    assert(Plan.Right.Exponent == 0x6ffeu);
    assert(Plan.Left.Exponent + Plan.Right.Exponent - 0x3fff == 0x5fc1);
  }

  // 9. fmulp(pseudo_den, 0.5) UM=0: pseudo-denormal normalized as exp 1.
  {
    const auto Plan = BuildRescalePlan(2, PseudoDen80, Half80, {0, 0, Ext80IntegerBit >> 1}, false);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == 0x3001u && Plan.Left.Significand == Ext80IntegerBit);
  }

  // 10. fdivp(min, 3) UM=0: L +12288, R -12288.
  {
    const auto Plan = BuildRescalePlan(3, MinNormal80, Three80, Zero80, false);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == 0x3001u && Plan.Right.Exponent == 0x1000u);
  }

  // 11. fdivp(max, 1/3) OM=0: L -12288, R +12288.
  {
    const auto Plan = BuildRescalePlan(3, Max80, OneThird80, Inf80, true);
    assert(Plan.Mode == RescaleMode::ReevaluateOperands);
    assert(Plan.Left.Exponent == 0x4ffeu && Plan.Right.Exponent == 0x6ffdu);
  }

  // 12. Cancellation underflow of large normals uses ExactResultShift (+24576).
  {
    const Ext80Parts BigA {0, 0x3fffu, Ext80IntegerBit};
    const Ext80Parts TinyDiff {0, 0, UINT64_C(0x4000000000000000)}; // 2^-16383
    const auto Plan = BuildRescalePlan(1, BigA, BigA, TinyDiff, false);
    assert(Plan.Mode == RescaleMode::ExactResultShift);
    assert(Plan.ExactResult.Exponent == UnmaskedExponentBiasAdjust);
    assert(Plan.ExactResult.Significand == Ext80IntegerBit);
  }

  // 13. Non-finite operands and invalid OpKind return Mode::None.
  assert(BuildRescalePlan(0, Inf80, Max80, Inf80, true).Mode == RescaleMode::None);
  assert(BuildRescalePlan(4, Max80, Max80, Inf80, true).Mode == RescaleMode::None);
  assert(BuildRescalePlan(2, Zero80, MinNormal80, Zero80, false).Mode == RescaleMode::None);

  // 14. Sweep all extreme normal/subnormal mul & div underflow/overflow exponent boundaries.
  uint64_t Checked = 0;
  for (int32_t ExpL = -62; ExpL <= 0x7ffe; ExpL += 73) {
    for (int32_t ExpR = -62; ExpR <= 0x7ffe; ExpR += 73) {
      const Ext80Parts L = ExpL <= 0
                             ? Ext80Parts {0, 0, uint64_t {1} << (ExpL + 62)}
                             : Ext80Parts {0, static_cast<uint16_t>(ExpL), Ext80IntegerBit};
      const Ext80Parts R = ExpR <= 0
                             ? Ext80Parts {0, 0, uint64_t {1} << (ExpR + 62)}
                             : Ext80Parts {0, static_cast<uint16_t>(ExpR), Ext80IntegerBit};
      const int32_t MulExp = ExpL + ExpR - 0x3fff;
      if (MulExp >= 0x7fff || MulExp <= 0) {
        const auto Plan = BuildRescalePlan(2, L, R, MulExp >= 0x7fff ? Inf80 : Zero80, MulExp >= 0x7fff);
        assert(Plan.Mode == RescaleMode::ReevaluateOperands);
        assert(Plan.Left.Exponent >= 1 && Plan.Left.Exponent <= 0x7ffe);
        assert(Plan.Right.Exponent >= 1 && Plan.Right.Exponent <= 0x7ffe);
        ++Checked;
      }
      const int32_t DivExp = ExpL - ExpR + 0x3fff;
      if (DivExp >= 0x7fff || DivExp <= 0) {
        const auto Plan = BuildRescalePlan(3, L, R, DivExp >= 0x7fff ? Inf80 : Zero80, DivExp >= 0x7fff);
        assert(Plan.Mode == RescaleMode::ReevaluateOperands);
        assert(Plan.Left.Exponent >= 1 && Plan.Left.Exponent <= 0x7ffe);
        assert(Plan.Right.Exponent >= 1 && Plan.Right.Exponent <= 0x7ffe);
        ++Checked;
      }
    }
  }
  assert(Checked > 100000);

  // 15. Wasm64 CommitX87BinaryStack stack-tag underflow checks (SF=1, IE=1, C1=0).
  {
    const auto MaskedSrc1 = CheckBinaryStackEmptyTag(0xFE, 0, 1, 0x037F);
    assert(MaskedSrc1.Underflow && !MaskedSrc1.UnmaskedInvalid && MaskedSrc1.WriteIndefinite &&
           MaskedSrc1.Pop && !MaskedSrc1.C1);
    const auto MaskedSrc2 = CheckBinaryStackEmptyTag(0xFD, 0, 1, 0x037F);
    assert(MaskedSrc2.Underflow && !MaskedSrc2.UnmaskedInvalid && MaskedSrc2.WriteIndefinite &&
           MaskedSrc2.Pop && !MaskedSrc2.C1);
    const auto UnmaskedBoth = CheckBinaryStackEmptyTag(0x00, 0, 1, 0x037E);
    assert(UnmaskedBoth.Underflow && UnmaskedBoth.UnmaskedInvalid && !UnmaskedBoth.WriteIndefinite &&
           !UnmaskedBoth.Pop && !UnmaskedBoth.C1);
    const auto Occupied = CheckBinaryStackEmptyTag(0x03, 0, 1, 0x037E);
    assert(!Occupied.Underflow && !Occupied.UnmaskedInvalid && !Occupied.WriteIndefinite && !Occupied.Pop);
    const auto Wrapped = CheckBinaryStackEmptyTag(0x7F, 7, 8, 0x037F); // 8 wraps to slot 0 (occupied)
    assert(Wrapped.Underflow && Wrapped.WriteIndefinite && Wrapped.Pop && !Wrapped.C1);
  }

  std::printf("TestX87BinaryUnmaskedScale PASS (swept=%llu)\n", static_cast<unsigned long long>(Checked));
  return 0;
}
