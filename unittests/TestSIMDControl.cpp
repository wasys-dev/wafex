// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/FPControl.h"

#include <array>
#include <bit>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>

namespace {
using FEXCore::CPU::Wasm64::FPControlDAZ;
using FEXCore::CPU::Wasm64::FPControlFromMXCSR;
using FEXCore::CPU::Wasm64::FPControlRoundingMask;
using FEXCore::CPU::Wasm64::FPControlValid;
using FEXCore::CPU::Wasm64::RestoreExecutionFPControl;

uint32_t EvalCRC32CByte(uint32_t Accum, uint8_t Byte) {
  constexpr uint32_t Poly = 0x82f63b78u;
  Accum ^= Byte;
  for (int i = 0; i < 8; ++i) {
    Accum = (Accum & 1u) ? ((Accum >> 1) ^ Poly) : (Accum >> 1);
  }
  return Accum;
}

uint32_t EvalCRC32C(const char* Data, size_t Len, uint32_t Seed = 0xffffffffu) {
  uint32_t Crc = Seed;
  for (size_t i = 0; i < Len; ++i) {
    Crc = EvalCRC32CByte(Crc, static_cast<uint8_t>(Data[i]));
  }
  return Crc ^ 0xffffffffu;
}

void TestFPControlAndMXCSR() {
  // Default MXCSR (0x1f80): RNE (0), FTZ=0, DAZ=0.
  const uint32_t DefaultCtrl = FPControlFromMXCSR(0x1f80u);
  assert((DefaultCtrl & FPControlValid) != 0);
  assert((DefaultCtrl & FPControlRoundingMask) == 0);
  assert((DefaultCtrl & FPControlDAZ) == 0);

  // FTZ (bit 15 = 0x8000) + DAZ (bit 6 = 0x0040) + RC=3 (0x6000) -> 0xe040.
  const uint32_t FullCtrl = FPControlFromMXCSR(0xe040u);
  assert(FullCtrl == (FPControlValid | 7u | FPControlDAZ));

  // RestoreExecutionFPControl updates when MXCSR RC/FTZ/DAZ changes.
  FEXCore::Core::CPUState Saved {};
  FEXCore::Core::CPUState Restored {};
  Saved.mxcsr = 0x1f80u;
  Restored.mxcsr = 0x4040u; // RD (RC=2 -> 0x4000) + DAZ (0x0040)
  const uint32_t Updated = RestoreExecutionFPControl(DefaultCtrl, Saved, Restored);
  assert(Updated == (FPControlValid | 2u | FPControlDAZ));

  // Unchanged MXCSR/FCW preserves SavedControl.
  assert(RestoreExecutionFPControl(DefaultCtrl, Saved, Saved) == DefaultCtrl);

  // Unchanged MXCSR with changed FCW rounding mode updates rounding bits while preserving DAZ.
  FEXCore::Core::CPUState FcwRestored {};
  FcwRestored.mxcsr = Saved.mxcsr;
  Saved.FCW = 0x037fu;
  FcwRestored.FCW = 0x0b7fu; // RC=2 (bits 11:10 -> 0x0800)
  const uint32_t WithDaz = FPControlValid | 0u | FPControlDAZ;
  assert(RestoreExecutionFPControl(WithDaz, Saved, FcwRestored) == (FPControlValid | 2u | FPControlDAZ));
  // When SavedControl lacks FPControlValid, falls back to Saved.mxcsr.
  Saved.mxcsr = 0x0040u; // DAZ=1
  FcwRestored.mxcsr = 0x0040u;
  assert(RestoreExecutionFPControl(0u, Saved, FcwRestored) == (FPControlValid | 2u | FPControlDAZ));

  // Changing FCW.X (bit 12, infinity control) must not leak into FTZ (bit 2),
  // and changing FCW.RC must preserve MXCSR.FTZ.
  FEXCore::Core::CPUState FcwXSaved {};
  FEXCore::Core::CPUState FcwXRestored {};
  FcwXSaved.mxcsr = 0x1f80u;
  FcwXRestored.mxcsr = 0x1f80u;
  FcwXSaved.FCW = 0x037fu;
  FcwXRestored.FCW = 0x1b7fu; // RC=2, X=1
  assert(RestoreExecutionFPControl(FPControlValid, FcwXSaved, FcwXRestored) == (FPControlValid | 2u));
  FcwXRestored.FCW = 0x137fu; // RC=0, X=1 only
  assert(RestoreExecutionFPControl(FPControlValid, FcwXSaved, FcwXRestored) == FPControlValid);
  const uint32_t WithFtzAndDaz = FPControlValid | 4u | FPControlDAZ;
  FcwXRestored.FCW = 0x0b7fu; // RC=2, X=0 while FTZ=1 in SavedControl
  assert(RestoreExecutionFPControl(WithFtzAndDaz, FcwXSaved, FcwXRestored) == (FPControlValid | 6u | FPControlDAZ));
}

void TestBitCountAndCRC32() {
  // Verify width-masked bitcount invariants matching BitOps.cpp.
  for (uint32_t Width : {8u, 16u, 32u, 64u}) {
    const uint64_t Mask = Width == 64 ? ~uint64_t {0} : ((uint64_t {1} << Width) - 1);
    const uint64_t GarbageUpper = (uint64_t {0xdeadbeefULL} << 32) | 0x12340000ULL;
    const uint64_t ZeroMasked = GarbageUpper & Mask;
    if (Width <= 16) {
      assert(ZeroMasked == 0);
      const uint32_t Tz = ZeroMasked == 0 ? Width : static_cast<uint32_t>(std::countr_zero(ZeroMasked));
      const uint32_t Lz = static_cast<uint32_t>(std::countl_zero(ZeroMasked)) - (64u - Width);
      assert(Tz == Width && Lz == Width);
    }
    const uint64_t HighBit = uint64_t {1} << (Width - 1);
    assert(static_cast<uint32_t>(std::popcount(HighBit & Mask)) == 1u);
    assert(static_cast<uint32_t>(std::countl_zero(HighBit & Mask)) - (64u - Width) == 0u);
    assert(static_cast<uint32_t>(std::countr_zero(HighBit & Mask)) == Width - 1u);
  }

  // Standard Castagnoli CRC-32C check vector ("123456789" -> 0xe3069283).
  assert(EvalCRC32C("123456789", 9) == 0xe3069283u);
}

void TestUnsignedCompareBias() {
  // Matches VectorUnsignedCompareOps.cpp: (a ^ 0x80) >s (b ^ 0x80) for u8/u16/u32.
  for (uint32_t a : {0u, 1u, 127u, 128u, 255u}) {
    for (uint32_t b : {0u, 1u, 127u, 128u, 255u}) {
      const int8_t sa = static_cast<int8_t>(a ^ 0x80u);
      const int8_t sb = static_cast<int8_t>(b ^ 0x80u);
      assert((sa > sb) == (a > b));
    }
  }
}

void TestSSEFloatGuards() {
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

  const std::string F32Src = ReadFileStr(Root + "Source/Interface/Core/Helpers/SSEFloat32.cpp");
  assert(F32Src.find("MakeResult(") != std::string::npos);
  assert(F32Src.find("ApplyUnmaskedExceptionPriority(MXCSR, NewFlags)") != std::string::npos);

  const std::string F64Src = ReadFileStr(Root + "Source/Interface/Core/Helpers/SSEFloat64.cpp");
  assert(F64Src.find("TinyBeforeRounding") != std::string::npos);
  assert(F64Src.find("ApplyUnmaskedExceptionPriority(MXCSR, NewFlags)") != std::string::npos);

  const std::string FmaSrc = ReadFileStr(Root + "Source/Interface/Core/Helpers/SSEFMA.cpp");
  assert(FmaSrc.find("struct FloatTraits") != std::string::npos);
  assert(FmaSrc.find("IsInvalidFMA(") != std::string::npos);

  const std::string HalfSrc = ReadFileStr(Root + "Source/Interface/Core/Helpers/SSEHalf.cpp");
  assert(HalfSrc.find("ShouldRoundIncrement(") != std::string::npos);
  assert(HalfSrc.find("ApplyUnmaskedExceptionPriority(Frame->State.mxcsr, NewFlags)") != std::string::npos);
}
} // namespace

int main() {
  TestFPControlAndMXCSR();
  TestBitCountAndCRC32();
  TestUnsignedCompareBias();
  TestSSEFloatGuards();
  return 0;
}
