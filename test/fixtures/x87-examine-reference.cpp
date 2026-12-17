// SPDX-License-Identifier: MIT
#include "../../Source/Interface/Core/Helpers/X87Examine.h"

#include <array>
#include <cinttypes>
#include <cstddef>
#include <cstdio>
#include <cstring>

using FEXCore::CPU::EvaluateX87Examine;
using FEXCore::CPU::EvaluateX87ExamineBinary64;
using FEXCore::CPU::X87ExamineResult;
using FEXCore::CPU::X87ExtractValue;

struct alignas(16) FxState {
  uint16_t Control, Status;
  uint8_t Tags, Reserved;
  uint16_t Opcode;
  uint64_t IP, DP;
  uint32_t MXCSR, MXCSRMask;
  std::array<std::array<uint8_t, 16>, 8> Registers;
  uint8_t Remaining[352];
};
static_assert(sizeof(FxState) == 512 && offsetof(FxState, Registers) == 32);

FxState NativeExamine(const FxState& Before) {
  FxState After {};
  asm volatile("fxrstor64 %[before]\n\tfxam\n\tfxsave64 %[after]\n\tfninit"
               : [after] "=m"(After) : [before] "m"(Before)
               : "memory", "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)",
                 "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
                 "xmm12", "xmm13", "xmm14", "xmm15");
  return After;
}

bool KeepsState(const FxState& Before, const FxState& After, X87ExamineResult Expected) {
  const auto Status = After.Status;
  const unsigned Class = ((Status >> 12) & 4u) | ((Status >> 9) & 2u) | ((Status >> 8) & 1u);
  const bool Negative = (Status & 0x0200) != 0;
  if (Class != Expected.Class || Negative != Expected.Negative || ((Before.Status ^ Status) & ~0x4700) != 0 ||
      Before.Control != After.Control || Before.Tags != After.Tags || Before.MXCSR != After.MXCSR) {
    return false;
  }
  for (std::size_t Register = 0; Register < Before.Registers.size(); ++Register) {
    if (std::memcmp(Before.Registers[Register].data(), After.Registers[Register].data(), 10) != 0) {
      return false;
    }
  }
  return true;
}

int main() {
  constexpr struct {
    X87ExtractValue Input;
    uint8_t Class;
  } Cases[] = {
    {{0, 0}, 4},
    {{0x8123456789abcdefULL, 0x3fff}, 2},
    {{1, 0}, 6},
    {{0x7fffffffffffffffULL, 0}, 6},
    {{0x8000000000000000ULL, 0}, 6}, // Pseudo-denormal.
    {{0xffffffffffffffffULL, 0}, 6}, // Pseudo-denormal with payload.
    {{0x8000000000000000ULL, 0x7fff}, 3},
    {{0x8000000000000001ULL, 0x7fff}, 1},
    {{0xc000000000000042ULL, 0x7fff}, 1},
    {{0, 0x3fff}, 0},
    {{0x4123456789abcdefULL, 0x3fff}, 0}, // Unnormal.
    {{0, 0x7fff}, 0},                    // Pseudo-infinity.
    {{1, 0x7fff}, 0},                    // Pseudo-signaling NaN.
    {{0x4000000000000042ULL, 0x7fff}, 0}, // Pseudo-quiet NaN.
  };
  FxState Base {};
  asm volatile("fninit\n\tfxsave64 %0" : "=m"(Base) : : "memory");
  Base.Control = 0x0378; // IE, DE and ZE unmasked, precision remains masked and sticky.
  Base.MXCSR = 0x1f84;
  for (const auto& Test : Cases) {
    for (unsigned Sign = 0; Sign < 2; ++Sign) {
      auto Input = Test.Input;
      Input.SignExponent |= static_cast<uint16_t>(Sign << 15);
      for (unsigned Occupied = 0; Occupied < 2; ++Occupied) {
        const X87ExamineResult Expected {Occupied ? Test.Class : uint8_t{5}, Sign != 0};
        const auto Model = EvaluateX87Examine(Input, Occupied != 0);
        for (unsigned Top = 0; Top < 8; ++Top) {
          FxState Before = Base;
          Before.Status = static_cast<uint16_t>(0x4720 | (Top << 11));
          // FXSAVE stores registers in logical order and tags in physical order.
          Before.Tags = static_cast<uint8_t>((Occupied << Top) | (1u << ((Top + 3) & 7u)));
          std::memcpy(Before.Registers[0].data(), &Input.Significand, 8);
          std::memcpy(Before.Registers[0].data() + 8, &Input.SignExponent, 2);
          if (Model.Class != Expected.Class || Model.Negative != Expected.Negative ||
              !KeepsState(Before, NativeExamine(Before), Expected)) {
            std::fprintf(stderr, "FXAM ext80 mismatch %04x:%016" PRIx64 " tag %u TOP %u\n",
                         static_cast<unsigned>(Input.SignExponent), Input.Significand, Occupied, Top);
            return 1;
          }
        }
      }
    }
  }

  constexpr struct {
    uint64_t Bits;
    uint8_t Class;
  } BinaryCases[] = {
    {0, 4}, {1, 2}, {0x000fffffffffffffULL, 2}, {0x3ff0000000000000ULL, 2}, {0x7fefffffffffffffULL, 2},
    {0x7ff0000000000000ULL, 3}, {0x7ff0000000000001ULL, 1}, {0x7ff8000000000042ULL, 1},
  };
  for (const auto& Test : BinaryCases) {
    for (unsigned Sign = 0; Sign < 2; ++Sign) {
      const uint64_t Bits = Test.Bits | (uint64_t{Sign} << 63);
      FxState Promoted {};
      // Capture FLDL's own DE or IE before executing FXAM.
      asm volatile("fninit\n\tfldl %[input]\n\tfxsave64 %[output]\n\tfninit"
                   : [output] "=m"(Promoted) : [input] "m"(Bits) : "st", "memory");
      for (unsigned Occupied = 0; Occupied < 2; ++Occupied) {
        auto Before = Promoted;
        if (!Occupied) {
          Before.Tags = 0;
        }
        const X87ExamineResult Expected {Occupied ? Test.Class : uint8_t{5}, Sign != 0};
        const auto Model = EvaluateX87ExamineBinary64(Bits, Occupied != 0);
        if (Model.Class != Expected.Class || Model.Negative != Expected.Negative ||
            !KeepsState(Before, NativeExamine(Before), Expected)) {
          std::fprintf(stderr, "FXAM promoted binary64 mismatch %016" PRIx64 " tag %u\n", Bits, Occupied);
          return 2;
        }
      }
    }
  }
  std::puts("X87_EXAMINE_NATIVE_REFERENCE_OK");
}
