// SPDX-License-Identifier: MIT
#include "../../Source/Interface/Core/Helpers/X87Extract.h"

#include <cinttypes>
#include <cstdio>
#include <initializer_list>

using FEXCore::CPU::EvaluateX87Extract;
using FEXCore::CPU::X87ExtractResult;
using FEXCore::CPU::X87ExtractValue;

struct __attribute__((packed)) NativeValue {
  uint64_t Significand;
  uint16_t SignExponent;
};

X87ExtractResult NativeExtract(X87ExtractValue Input, uint16_t Control) {
  const NativeValue Source {Input.Significand, Input.SignExponent};
  NativeValue Significand, Exponent;
  uint16_t Before, After;
  asm volatile("fninit\n\tfldcw %[control]\n\tfldt %[input]\n\tfnstsw %[before]\n\tfxtract\n\tfnstsw %[after]\n\t"
               "fstpt %[significand]\n\tfstpt %[exponent]"
               : [significand] "=m"(Significand), [exponent] "=m"(Exponent), [before] "=m"(Before), [after] "=m"(After)
               : [input] "m"(Source), [control] "m"(Control)
               : "st", "st(1)", "memory");
  return {{Significand.Significand, Significand.SignExponent}, {Exponent.Significand, Exponent.SignExponent},
          static_cast<uint16_t>((After & ~Before) & 0x3f)};
}

constexpr bool Same(X87ExtractValue A, X87ExtractValue B) {
  return A.Significand == B.Significand && A.SignExponent == B.SignExponent;
}

constexpr bool Same(X87ExtractResult A, X87ExtractResult B) {
  return Same(A.Significand, B.Significand) && Same(A.Exponent, B.Exponent) && A.Raised == B.Raised;
}

constexpr X87ExtractValue Indefinite {0xc000000000000000ULL, 0xffff};
constexpr X87ExtractValue PositiveInfinity {0x8000000000000000ULL, 0x7fff};
constexpr X87ExtractValue NegativeInfinity {0x8000000000000000ULL, 0xffff};

int main() {
  constexpr uint8_t SignificandSign = 1;
  constexpr uint8_t ExponentSign = 2;
  constexpr struct {
    X87ExtractValue Input;
    X87ExtractResult Expected;
    uint8_t PropagateSign;
  } Cases[] = {
    {{0, 0}, {{0, 0}, NegativeInfinity, 0x04}, SignificandSign},
    {{0x8000000000000000ULL, 0x3fff}, {{0x8000000000000000ULL, 0x3fff}, {0, 0}, 0}, SignificandSign},
    {{0xffffffffffffffffULL, 0x7ffe}, {{0xffffffffffffffffULL, 0x3fff}, {0xfffc000000000000ULL, 0x400c}, 0}, SignificandSign},
    {{0x8123456789abcdefULL, 0x3fef}, {{0x8123456789abcdefULL, 0x3fff}, {0x8000000000000000ULL, 0xc003}, 0}, SignificandSign},
    {{1, 0}, {{0x8000000000000000ULL, 0x3fff}, {0x807a000000000000ULL, 0xc00d}, 0x02}, SignificandSign},
    {{0x0123456789abcdefULL, 0}, {{0x91a2b3c4d5e6f780ULL, 0x3fff}, {0x800a000000000000ULL, 0xc00d}, 0x02}, SignificandSign},
    {{0x7fffffffffffffffULL, 0}, {{0xfffffffffffffffeULL, 0x3fff}, {0xfffc000000000000ULL, 0xc00c}, 0x02}, SignificandSign},
    {{0x8000000000000001ULL, 0}, {{0x8000000000000001ULL, 0x3fff}, {0xfff8000000000000ULL, 0xc00c}, 0x02}, SignificandSign},
    {PositiveInfinity, {PositiveInfinity, PositiveInfinity, 0}, SignificandSign},
    {{0x8000000000000001ULL, 0x7fff}, {{0xc000000000000001ULL, 0x7fff}, {0xc000000000000001ULL, 0x7fff}, 0x01},
     SignificandSign | ExponentSign},
    {{0xc000000000000042ULL, 0x7fff}, {{0xc000000000000042ULL, 0x7fff}, {0xc000000000000042ULL, 0x7fff}, 0},
     SignificandSign | ExponentSign},
    {{0, 1}, {Indefinite, Indefinite, 0x01}, 0},                       // Unsupported zero significand.
    {{0x4123456789abcdefULL, 0x4000}, {Indefinite, Indefinite, 0x01}, 0}, // Unnormal.
    {{0, 0x7fff}, {Indefinite, Indefinite, 0x01}, 0},                 // Pseudo-infinity.
    {{0x42, 0x7fff}, {Indefinite, Indefinite, 0x01}, 0},              // Pseudo-signaling NaN.
    {{0x4000000000000042ULL, 0x7fff}, {Indefinite, Indefinite, 0x01}, 0}, // Pseudo-quiet NaN.
  };

  for (const auto& Test : Cases) {
    for (const uint16_t Sign : {uint16_t{0}, uint16_t{0x8000}}) {
      auto Input = Test.Input;
      auto Expected = Test.Expected;
      Input.SignExponent |= Sign;
      if (Test.PropagateSign & SignificandSign) {
        Expected.Significand.SignExponent |= Sign;
      }
      if (Test.PropagateSign & ExponentSign) {
        Expected.Exponent.SignExponent |= Sign;
      }
      for (uint16_t Precision : {uint16_t{0}, uint16_t{2}, uint16_t{3}}) {
        for (uint16_t Rounding = 0; Rounding < 4; ++Rounding) {
          const auto Control = static_cast<uint16_t>(0x7f | (Precision << 8) | (Rounding << 10));
          if (!Same(EvaluateX87Extract(Input), Expected) || !Same(NativeExtract(Input, Control), Expected)) {
            std::fprintf(stderr, "FXTRACT mismatch for %04x:%016" PRIx64 " FCW %04x\n",
                         static_cast<unsigned>(Input.SignExponent), Input.Significand, static_cast<unsigned>(Control));
            return 1;
          }
        }
      }
    }
  }

  for (unsigned LeadingBit = 0; LeadingBit < 64; ++LeadingBit) {
    const uint64_t Leading = uint64_t{1} << LeadingBit;
    const X87ExtractValue Input {Leading | (Leading >> 1), 0};
    if (!Same(EvaluateX87Extract(Input), NativeExtract(Input, 0x037f))) {
      std::fprintf(stderr, "FXTRACT denormal shift mismatch at bit %u\n", LeadingBit);
      return 2;
    }
  }
  std::puts("X87_EXTRACT_NATIVE_REFERENCE_OK");
}
