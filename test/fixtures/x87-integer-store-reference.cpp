// SPDX-License-Identifier: MIT
#include "../../Source/Interface/Core/Helpers/X87IntegerStore.h"

#include <cinttypes>
#include <cstdio>

using FEXCore::CPU::EvaluateX87IntegerStore;
using FEXCore::CPU::X87ExtractValue;
using FEXCore::CPU::X87IntegerStoreResult;
using FEXCore::CPU::X87IntegerStoreSize;

struct __attribute__((packed)) NativeValue {
  uint64_t Significand;
  uint16_t SignExponent;
};

enum class Instruction { Store, StorePop, TruncatePop };

template<X87IntegerStoreSize Size, typename UInt>
X87IntegerStoreResult NativeStore(X87ExtractValue Input, uint16_t Control, Instruction Op) {
  const NativeValue Source {Input.Significand, Input.SignExponent};
  UInt Integer;
  uint16_t Status;
#define NATIVE_STORE(mnemonic)                                                                                                         \
  asm volatile("fninit\n\tfldcw %[control]\n\tfldt %[input]\n\t" mnemonic " %[integer]\n\tfnstsw %[status]\n\tfninit" \
               : [integer] "=m"(Integer), [status] "=m"(Status)                                                                       \
               : [input] "m"(Source), [control] "m"(Control)                                                                            \
               : "st", "memory")
  if constexpr (Size == X87IntegerStoreSize::Bits16) {
    switch (Op) {
    case Instruction::Store: NATIVE_STORE("fists"); break;
    case Instruction::StorePop: NATIVE_STORE("fistps"); break;
    case Instruction::TruncatePop: NATIVE_STORE("fisttps"); break;
    }
  } else if constexpr (Size == X87IntegerStoreSize::Bits32) {
    switch (Op) {
    case Instruction::Store: NATIVE_STORE("fistl"); break;
    case Instruction::StorePop: NATIVE_STORE("fistpl"); break;
    case Instruction::TruncatePop: NATIVE_STORE("fisttpl"); break;
    }
  } else if (Op == Instruction::TruncatePop) {
    NATIVE_STORE("fisttpq");
  } else {
    NATIVE_STORE("fistpq"); // The 64-bit operand has only pop encodings.
  }
#undef NATIVE_STORE
  return {Integer, static_cast<uint16_t>(Status & 0x3f), (Status & 0x0200) != 0};
}

template<X87IntegerStoreSize Size, typename UInt>
bool CheckInput(X87ExtractValue Input) {
  constexpr unsigned FirstInstruction = Size == X87IntegerStoreSize::Bits64 ? 1 : 0;
  for (unsigned Mode = 0; Mode < 4; ++Mode) {
    const auto Control = static_cast<uint16_t>(0x037f | (Mode << 10));
    for (unsigned Code = FirstInstruction; Code < 3; ++Code) {
      const auto Op = static_cast<Instruction>(Code);
      const auto Actual = EvaluateX87IntegerStore(Input, Size, Control, Op == Instruction::TruncatePop);
      const auto Expected = NativeStore<Size, UInt>(Input, Control, Op);
      if (Actual.Bits != Expected.Bits || Actual.Raised != Expected.Raised || Actual.C1 != Expected.C1) {
        std::fprintf(stderr, "FIST width %u op %u RC %u input %04x:%016" PRIx64
                             " expected %016" PRIx64 "/%02x/%d got %016" PRIx64 "/%02x/%d\n",
                     static_cast<unsigned>(Size), Code, Mode, static_cast<unsigned>(Input.SignExponent), Input.Significand,
                     Expected.Bits, static_cast<unsigned>(Expected.Raised), Expected.C1,
                     Actual.Bits, static_cast<unsigned>(Actual.Raised), Actual.C1);
        return false;
      }
    }
  }
  return true;
}

template<X87IntegerStoreSize Size, typename UInt>
bool CheckWidth() {
  constexpr unsigned Width = static_cast<unsigned>(Size);
  constexpr unsigned Bias = 0x3fff;
  constexpr uint64_t IntegerBit = uint64_t{1} << 63;
  constexpr X87ExtractValue Cases[] = {
    {0, 0},
    {1, 0},                                                   // Smallest subnormal.
    {IntegerBit - 1, 0},                                      // Largest subnormal.
    {IntegerBit + 1, 0},                                      // Pseudo-denormal.
    {IntegerBit, 1},                                         // Smallest normal.
    {UINT64_MAX, Bias - 2},                                  // Just below one half.
    {IntegerBit, Bias - 1},                                  // Exactly one half.
    {IntegerBit + 1, Bias - 1},                              // Just above one half.
    {0xc000000000000000ULL, Bias},                           // 1.5.
    {0xa000000000000000ULL, Bias + 1},                       // 2.5.
    {0xe000000000000000ULL, Bias + 1},                       // 3.5.
    {0x8000000000000001ULL, Bias},                           // Precision beyond binary64.
    {0xa000000000000000ULL, Bias + 2},                       // Exact integer.
    {(UINT64_MAX << (64 - Width)) - 1, Bias + Width - 2},    // Just below max + 0.5.
    {UINT64_MAX << (64 - Width), Bias + Width - 2},          // Max + 0.5.
    {UINT64_MAX, Bias + Width - 2},                          // Just below the signed limit.
    {IntegerBit, Bias + Width - 1},                          // Exact signed limit.
    {IntegerBit + 1, Bias + Width - 1},                      // Just above the signed limit.
    {IntegerBit, Bias + Width},                              // One exponent beyond the signed limit.
    {UINT64_MAX, 0x7ffe},
    {0, Bias},                                              // Unnormal zero significand.
    {1, Bias},                                              // Unnormal nonzero significand.
    {0, 0x7fff},                                            // Pseudo-infinity.
    {0x4000000000000042ULL, 0x7fff},                         // Pseudo-NaN.
    {IntegerBit, 0x7fff},                                   // Infinity.
    {IntegerBit + 1, 0x7fff},                               // Signaling NaN.
    {0xc000000000000042ULL, 0x7fff},                         // Quiet NaN.
  };
  for (auto Input : Cases) {
    if (!CheckInput<Size, UInt>(Input)) {
      return false;
    }
    Input.SignExponent |= 0x8000;
    if (!CheckInput<Size, UInt>(Input)) {
      return false;
    }
  }
  uint64_t Seed = 0x123456789abcdef0ULL;
  for (unsigned Index = 0; Index < 128; ++Index) {
    Seed ^= Seed << 13;
    Seed ^= Seed >> 7;
    Seed ^= Seed << 17;
    const auto Exponent = static_cast<uint16_t>((Seed >> 48) % (Width + 5) + Bias - 3);
    if (!CheckInput<Size, UInt>({Seed | IntegerBit, static_cast<uint16_t>(Exponent | ((Seed & 1) << 15))})) {
      return false;
    }
  }
  return true;
}

int main() {
  if (!CheckWidth<X87IntegerStoreSize::Bits16, uint16_t>() || !CheckWidth<X87IntegerStoreSize::Bits32, uint32_t>() ||
      !CheckWidth<X87IntegerStoreSize::Bits64, uint64_t>()) {
    return 1;
  }
  std::puts("X87_INTEGER_STORE_NATIVE_REFERENCE_OK");
}
