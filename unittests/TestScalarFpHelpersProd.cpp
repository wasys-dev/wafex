// SPDX-License-Identifier: MIT
// Opt-in production host test for WafexSSEFloat32, WafexSSEFMA32, and
// WafexSoftFloatUnary (linked directly against WafexGuestIR + softfloat_3e +
// cephes_128bit; zero mock copies).
#include "Interface/Core/Helpers/SSEFMA.h"
#include "Interface/Core/Helpers/SSEFloat.h"
#include "Interface/Core/Helpers/SoftFloat.h"
#include "Interface/Core/Helpers/SoftFloatUnary.h"
#include "Interface/Core/Helpers/X87UnaryEdgeState.h"

#include <FEXCore/Core/CoreState.h>
#include "Interface/Context/Context.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/IR/PassManager.h"
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Core/X86Enums.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace {

uint32_t g_checks = 0;

} // namespace

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    ++g_checks;                                                                             \
    if (!(cond)) {                                                                          \
      std::fprintf(stderr, "CHECK FAILED at %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
      std::exit(1);                                                                         \
    }                                                                                       \
  } while (0)

namespace {

constexpr uint32_t kMXCSRUE = 1U << 4;
constexpr uint32_t kMXCSRPE = 1U << 5;
constexpr uint32_t kMXCSRDefault = 0x1F80U;
constexpr uint32_t kMXCSRFTZDAZ = 0x9FC0U;
constexpr uint32_t kMXCSRUnmaskedUE = 0x1780U; // FTZ=0, UM=0 (bit 11 clear), PM=1, RNE

constexpr uint32_t kF32PosZero = 0x00000000U;
constexpr uint32_t kF32NegZero = 0x80000000U;
constexpr uint32_t kF32PosFltMin = 0x00800000U;    // 2^-126
constexpr uint32_t kF32NegFltMin = 0x80800000U;    // -2^-126
constexpr uint32_t kF32One = 0x3F800000U;          // 1.0f
constexpr uint32_t kF32Half = 0x3F000000U;         // 0.5f
constexpr uint32_t kF32OneMinusUlp = 0x3F7FFFFFU;  // 1.0f - 2^-24
constexpr uint32_t kF32OnePlus2m23 = 0x3F800001U;  // 1.0f + 2^-23
constexpr uint32_t kF32OneMinus2m23 = 0x3F7FFFFEU; // 1.0f - 2^-23
constexpr uint32_t kF32NegOne = 0xBF800000U;       // -1.0f
constexpr uint32_t kF32Neg2m46 = 0xA8800000U;      // -2^-46

struct UnpackedSSEResult {
  uint64_t Bits;
  uint64_t Flags;
};

UnpackedSSEResult Unpack(FEXCore::CPU::WasmSSEResult Res) {
  const auto Words = std::bit_cast<std::array<uint64_t, 2>>(Res);
  return {Words[0], Words[1]};
}

void TestSSEFloat32BeforeRoundingFTZ() {
  // FLT_MIN * (1 - 2^-24) = 2^-126 - 2^-150: strictly tiny before rounding,
  // rounds up to +FLT_MIN under RNE. With FTZ=1 and UM=1, x86 flushes to +0.0
  // with UE|PE (0x30).
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRFTZDAZ;
    auto Pos = Unpack(WafexSSEFloat32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEOperation::Multiply),
      kF32PosFltMin, kF32OneMinusUlp));
    CHECK(Pos.Bits == kF32PosZero);
    CHECK(Pos.Flags == (kMXCSRUE | kMXCSRPE));
    CHECK((Frame.State.mxcsr & 0x3FU) == (kMXCSRUE | kMXCSRPE));
  }

  // Negative counterpart preserves sign bit (-0.0f) with UE|PE.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRFTZDAZ;
    auto Neg = Unpack(WafexSSEFloat32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEOperation::Multiply),
      kF32NegFltMin, kF32OneMinusUlp));
    CHECK(Neg.Bits == kF32NegZero);
    CHECK(Neg.Flags == (kMXCSRUE | kMXCSRPE));
    CHECK((Frame.State.mxcsr & 0x3FU) == (kMXCSRUE | kMXCSRPE));
  }

  // Unmasked UE (UM=0, PM=1, FTZ=0): reports UE without PE, candidate unflushed.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRUnmaskedUE;
    auto Unm = Unpack(WafexSSEFloat32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEOperation::Multiply),
      kF32PosFltMin, kF32OneMinusUlp));
    CHECK(Unm.Bits == kF32PosFltMin);
    CHECK(Unm.Flags == kMXCSRUE);
    CHECK((Frame.State.mxcsr & 0x3FU) == kMXCSRUE);
  }

  // Exact normal control: FLT_MIN * 1.0f must NOT be flushed.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRFTZDAZ;
    auto Exact = Unpack(WafexSSEFloat32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEOperation::Multiply),
      kF32PosFltMin, kF32One));
    CHECK(Exact.Bits == kF32PosFltMin);
    CHECK(Exact.Flags == 0U);
    CHECK((Frame.State.mxcsr & 0x3FU) == 0U);
  }

  // Exact subnormal control: FLT_MIN * 0.5f flushes to +0.0f with UE|PE.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRFTZDAZ;
    auto Sub = Unpack(WafexSSEFloat32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEOperation::Multiply),
      kF32PosFltMin, kF32Half));
    CHECK(Sub.Bits == kF32PosZero);
    CHECK(Sub.Flags == (kMXCSRUE | kMXCSRPE));
  }
}

void TestSSEFMA32BeforeRoundingFTZ() {
  // FMA32: FLT_MIN * (1 - 2^-24) + (+0.0f) under FTZ=1, UM=1 -> +0.0f, UE|PE.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRFTZDAZ;
    auto Pos = Unpack(WafexSSEFMA32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEFMAOperation::MultiplyAdd),
      kF32PosFltMin, kF32OneMinusUlp, kF32PosZero));
    CHECK(Pos.Bits == kF32PosZero);
    CHECK(Pos.Flags == (kMXCSRUE | kMXCSRPE));
    CHECK((Frame.State.mxcsr & 0x3FU) == (kMXCSRUE | kMXCSRPE));
  }

  // Negative counterpart preserves sign bit (-0.0f) with UE|PE.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRFTZDAZ;
    auto Neg = Unpack(WafexSSEFMA32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEFMAOperation::MultiplyAdd),
      kF32NegFltMin, kF32OneMinusUlp, kF32NegZero));
    CHECK(Neg.Bits == kF32NegZero);
    CHECK(Neg.Flags == (kMXCSRUE | kMXCSRPE));
  }

  // Unmasked UE (UM=0, PM=1, FTZ=0): reports UE without PE, candidate unflushed.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRUnmaskedUE;
    auto Unm = Unpack(WafexSSEFMA32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEFMAOperation::MultiplyAdd),
      kF32PosFltMin, kF32OneMinusUlp, kF32PosZero));
    CHECK(Unm.Bits == kF32PosFltMin);
    CHECK(Unm.Flags == kMXCSRUE);
  }

  // Exact normal control: FLT_MIN * 1.0f + 0.0f must NOT be flushed.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRFTZDAZ;
    auto Exact = Unpack(WafexSSEFMA32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEFMAOperation::MultiplyAdd),
      kF32PosFltMin, kF32One, kF32PosZero));
    CHECK(Exact.Bits == kF32PosFltMin);
    CHECK(Exact.Flags == 0U);
  }

  // Single-rounding FMA exact cancellation residual: (1 + 2^-23)*(1 - 2^-23) - 1 = -2^-46.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = kMXCSRDefault;
    auto SingleRound = Unpack(WafexSSEFMA32(
      &Frame, static_cast<uint32_t>(FEXCore::CPU::WasmSSEFMAOperation::MultiplyAdd),
      kF32OnePlus2m23, kF32OneMinus2m23, kF32NegOne));
    CHECK(SingleRound.Bits == kF32Neg2m46);
    CHECK(SingleRound.Flags == 0U);
  }
}

void TestSSEFMAUnmaskedExactInexactPE() {
  constexpr uint32_t kMXCSROE = 1U << 3;
  constexpr uint32_t kMXCSRUnmaskedOE = 0x1B80U; // FTZ=0, OM=0 (bit 10 clear), PM=1, RNE
  const uint32_t MulAdd = static_cast<uint32_t>(FEXCore::CPU::WasmSSEFMAOperation::MultiplyAdd);

  auto Run32 = [&](uint32_t MXCSR, uint32_t A, uint32_t B, uint32_t C) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = MXCSR;
    auto Res = Unpack(WafexSSEFMA32(&Frame, MulAdd, A, B, C));
    CHECK((Frame.State.mxcsr & 0x3FU) == Res.Flags);
    return Res.Flags;
  };
  auto Run64 = [&](uint32_t MXCSR, uint64_t A, uint64_t B, uint64_t C) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = MXCSR;
    auto Res = Unpack(WafexSSEFMA64(&Frame, MulAdd, A, B, C));
    CHECK((Frame.State.mxcsr & 0x3FU) == Res.Flags);
    return Res.Flags;
  };

  // FMA32 exact vs inexact overflow (unmasked OE and masked OE).
  CHECK(Run32(kMXCSRUnmaskedOE, 0x7F000000U, 0x40000000U, 0U) == kMXCSROE);
  CHECK(Run32(kMXCSRUnmaskedOE, 0x7F000000U, 0x40000000U, kF32One) == (kMXCSROE | kMXCSRPE));
  CHECK(Run32(kMXCSRDefault, 0x7F000000U, 0x40000000U, 0U) == (kMXCSROE | kMXCSRPE));

  // FMA32 normal tiny exact vs inexact underflow (unmasked UE).
  CHECK(Run32(kMXCSRUnmaskedUE, 0x0D800000U, 0x32000001U, 0U) == kMXCSRUE);
  CHECK(Run32(kMXCSRUnmaskedUE, 0x0D800001U, 0x32000001U, 0U) == (kMXCSRUE | kMXCSRPE));

  // FMA64 exact vs inexact overflow (unmasked OE and masked OE).
  CHECK(Run64(kMXCSRUnmaskedOE, UINT64_C(0x7FE0000000000000), UINT64_C(0x4000000000000000), 0ULL) == kMXCSROE);
  CHECK(Run64(kMXCSRUnmaskedOE, UINT64_C(0x7FE0000000000000), UINT64_C(0x4000000000000000), UINT64_C(0x3FF0000000000000)) == (kMXCSROE | kMXCSRPE));
  CHECK(Run64(kMXCSRDefault, UINT64_C(0x7FE0000000000000), UINT64_C(0x4000000000000000), 0ULL) == (kMXCSROE | kMXCSRPE));

  // FMA64 normal tiny exact vs inexact underflow (unmasked UE).
  CHECK(Run64(kMXCSRUnmaskedUE, UINT64_C(0x0DF0000000000000), UINT64_C(0x3200000000000000), 0ULL) == kMXCSRUE);
  CHECK(Run64(kMXCSRUnmaskedUE, UINT64_C(0x0DF0000000000001), UINT64_C(0x3200000000000001), 0ULL) == (kMXCSRUE | kMXCSRPE));
}

void InitX87Frame(FEXCore::Core::CpuStateFrame& Frame, uint16_t FCW, uint64_t Sig, uint16_t SignExp) {
  Frame.State.FCW = FCW;
  Frame.State.AbridgedFTW = 1U; // ST(0) valid at TOP=0
  Frame.State.mm[0][0] = Sig;
  Frame.State.mm[0][1] = SignExp;
}

void TestX87TrigUnmaskedExceptions() {
  using namespace FEXCore::X86State;
  const FEXCore::CPU::WasmSoftFloatVector SinKind {0U, 0U, 0U, 0U};
  const uint32_t TrigOp = static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatUnaryOperation::TrigStack);

  // 1. FSIN(1.0) with all exceptions masked (FCW=0x037F): PE=1, ES=0, B=0.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    InitX87Frame(Frame, 0x037FU, UINT64_C(0x8000000000000000), 0x3FFFU);
    (void)WafexSoftFloatUnary(&Frame, TrigOp, SinKind);
    CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_ES_LOC] == 0);
    CHECK(Frame.State.flags[X87FLAG_B_LOC] == 0);
  }

  // 2. FSIN(1.0) with PM unmasked (FCW=0x035F): PE=1, ES=1, B=1.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    InitX87Frame(Frame, 0x035FU, UINT64_C(0x8000000000000000), 0x3FFFU);
    (void)WafexSoftFloatUnary(&Frame, TrigOp, SinKind);
    CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_ES_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_B_LOC] == 1);
  }

  // 3. FSIN(denormal) with DM=1, UM=0, PM=1 (FCW=0x036F): DE=1, and if UE is
  // raised by f128_to_extF80 then ES/B must be set even with PM masked.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    InitX87Frame(Frame, 0x036FU, UINT64_C(0x4000000000000001), 0x0000U);
    (void)WafexSoftFloatUnary(&Frame, TrigOp, SinKind);
    CHECK(Frame.State.flags[X87FLAG_DE_LOC] == 1);
    if (Frame.State.flags[X87FLAG_UE_LOC] != 0) {
      CHECK(Frame.State.flags[X87FLAG_ES_LOC] == 1);
      CHECK(Frame.State.flags[X87FLAG_B_LOC] == 1);
    }
  }

  // 4. Direct helper contract used by EvalX87TrigValue: unmasked UF/OF with PM masked.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    InitX87Frame(Frame, 0x036FU, 0U, 0U);
    CHECK(FEXCore::CPU::X87UnaryEdge::SignalSoftFloatUnmasked(&Frame, 0x036FU, 2U | 1U));
    CHECK(Frame.State.flags[X87FLAG_ES_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_B_LOC] == 1);
  }
  {
    FEXCore::Core::CpuStateFrame Frame {};
    InitX87Frame(Frame, 0x0377U, 0U, 0U); // OM=0, PM=1
    CHECK(FEXCore::CPU::X87UnaryEdge::SignalSoftFloatUnmasked(&Frame, 0x0377U, 4U | 1U));
    CHECK(Frame.State.flags[X87FLAG_ES_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_B_LOC] == 1);
  }
  {
    FEXCore::Core::CpuStateFrame Frame {};
    InitX87Frame(Frame, 0x037FU, 0U, 0U); // all masked
    CHECK(!FEXCore::CPU::X87UnaryEdge::SignalSoftFloatUnmasked(&Frame, 0x037FU, 4U | 2U | 1U));
    CHECK(Frame.State.flags[X87FLAG_ES_LOC] == 0);
    CHECK(Frame.State.flags[X87FLAG_B_LOC] == 0);
  }

  // 5. FSQRT C1 rounding direction across PC=24/53/64 x RC=0..3, pseudo-denormal,
  //    and stale C1 clearing on exact/#IE/#DE paths (and FRNDINT stale C1 clearing).
  {
    using FEXCore::CPU::WasmSoftFloatUnaryOperation;
    auto MakeVal = [](uint64_t Sig, uint16_t SignExp) -> FEXCore::CPU::WasmSoftFloatVector {
      return {static_cast<uint32_t>(Sig), static_cast<uint32_t>(Sig >> 32), SignExp, 0U};
    };
    auto CheckSqrt = [&](uint16_t FCW, uint64_t InSig, uint16_t InExp, uint64_t ExpSig, uint16_t ExpSignExp,
                         uint8_t ExpDE, uint8_t ExpPE, uint8_t ExpC1, uint8_t ExpIE) {
      FEXCore::Core::CpuStateFrame Frame {};
      Frame.State.FCW = FCW;
      Frame.State.flags[X87FLAG_C1_LOC] = 1; // stale C1=1 must be cleared when not rounded up
      const auto Out = WafexSoftFloatUnary(&Frame, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::Sqrt),
                                           MakeVal(InSig, InExp));
      CHECK((uint64_t {Out[0]} | (uint64_t {Out[1]} << 32)) == ExpSig);
      CHECK(static_cast<uint16_t>(Out[2]) == ExpSignExp);
      CHECK(Frame.State.flags[X87FLAG_DE_LOC] == ExpDE);
      CHECK(Frame.State.flags[X87FLAG_PE_LOC] == ExpPE);
      CHECK(Frame.State.flags[X87FLAG_C1_LOC] == ExpC1);
      CHECK(Frame.State.flags[X87FLAG_IE_LOC] == ExpIE);
    };
    constexpr uint64_t OneSig = UINT64_C(0x8000000000000000);
    // FSQRT(2.0) PC=24/53/64 x RC=0..3
    CheckSqrt(0x007FU, OneSig, 0x4000U, UINT64_C(0xB504F30000000000), 0x3FFFU, 0, 1, 0, 0);
    CheckSqrt(0x047FU, OneSig, 0x4000U, UINT64_C(0xB504F30000000000), 0x3FFFU, 0, 1, 0, 0);
    CheckSqrt(0x087FU, OneSig, 0x4000U, UINT64_C(0xB504F40000000000), 0x3FFFU, 0, 1, 1, 0);
    CheckSqrt(0x0C7FU, OneSig, 0x4000U, UINT64_C(0xB504F30000000000), 0x3FFFU, 0, 1, 0, 0);
    CheckSqrt(0x027FU, OneSig, 0x4000U, UINT64_C(0xB504F333F9DE6800), 0x3FFFU, 0, 1, 1, 0);
    CheckSqrt(0x067FU, OneSig, 0x4000U, UINT64_C(0xB504F333F9DE6000), 0x3FFFU, 0, 1, 0, 0);
    CheckSqrt(0x0A7FU, OneSig, 0x4000U, UINT64_C(0xB504F333F9DE6800), 0x3FFFU, 0, 1, 1, 0);
    CheckSqrt(0x0E7FU, OneSig, 0x4000U, UINT64_C(0xB504F333F9DE6000), 0x3FFFU, 0, 1, 0, 0);
    CheckSqrt(0x037FU, OneSig, 0x4000U, UINT64_C(0xB504F333F9DE6484), 0x3FFFU, 0, 1, 0, 0);
    CheckSqrt(0x0B7FU, OneSig, 0x4000U, UINT64_C(0xB504F333F9DE6485), 0x3FFFU, 0, 1, 1, 0);
    // FSQRT(+den1) PC=64 RC=0/2, exact +pden8, inexact +pdenc RC=2, stale C1 on exact/#IE/#DE
    CheckSqrt(0x037FU, 1U, 0x0000U, UINT64_C(0xB504F333F9DE6484), 0x1FE0U, 1, 1, 0, 0);
    CheckSqrt(0x0B7FU, 1U, 0x0000U, UINT64_C(0xB504F333F9DE6485), 0x1FE0U, 1, 1, 1, 0);
    CheckSqrt(0x037FU, OneSig, 0x0000U, OneSig, 0x2000U, 1, 0, 0, 0);
    CheckSqrt(0x0B7FU, UINT64_C(0xC000000000000000), 0x0000U, UINT64_C(0x9CC470A0490973E9), 0x2000U, 1, 1, 1, 0);
    CheckSqrt(0x037FU, OneSig, 0x4001U, OneSig, 0x4000U, 0, 0, 0, 0);
    CheckSqrt(0x037FU, OneSig, 0xBFFFU, UINT64_C(0xC000000000000000), 0xFFFFU, 0, 0, 0, 1);
    CheckSqrt(0x037DU, 1U, 0x0000U, 1U, 0x0000U, 1, 0, 0, 0);

    // FRNDINT clears stale C1 on #IE (unnormal) and #DE (DM=0), and sets C1=1 on +pden8 RU.
    FEXCore::Core::CpuStateFrame R1 {};
    R1.State.FCW = 0x037FU;
    R1.State.flags[X87FLAG_C1_LOC] = 1;
    (void)WafexSoftFloatUnary(&R1, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::Round),
                              MakeVal(UINT64_C(0x4000000000000000), 0x3FFFU));
    CHECK(R1.State.flags[X87FLAG_IE_LOC] == 1);
    CHECK(R1.State.flags[X87FLAG_C1_LOC] == 0);

    FEXCore::Core::CpuStateFrame R2 {};
    R2.State.FCW = 0x037DU;
    R2.State.flags[X87FLAG_C1_LOC] = 1;
    (void)WafexSoftFloatUnary(&R2, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::Round), MakeVal(1U, 0x0000U));
    CHECK(R2.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(R2.State.flags[X87FLAG_C1_LOC] == 0);

    FEXCore::Core::CpuStateFrame R3 {};
    R3.State.FCW = 0x0B7FU; // RU
    const auto R3Out = WafexSoftFloatUnary(&R3, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::Round),
                                           MakeVal(OneSig, 0x0000U));
    CHECK((uint64_t {R3Out[0]} | (uint64_t {R3Out[1]} << 32)) == OneSig);
    CHECK(static_cast<uint16_t>(R3Out[2]) == 0x3FFFU);
    CHECK(R3.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(R3.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(R3.State.flags[X87FLAG_C1_LOC] == 1);
  }
}

FEXCore::CPU::WasmSoftFloatVector MakeExt80(uint64_t Sig, uint16_t SignExp) {
  return FEXCore::CPU::WasmSoftFloatVector {
    static_cast<uint32_t>(Sig),
    static_cast<uint32_t>(Sig >> 32),
    static_cast<uint32_t>(SignExp),
    0U,
  };
}

void TestX87BinaryUnmaskedExceptions() {
  using namespace FEXCore::X86State;
  using FEXCore::CPU::WasmSoftFloatBinary;

  const auto Zero = MakeExt80(0U, 0U);
  const auto One = MakeExt80(UINT64_C(0x8000000000000000), 0x3FFFU);
  const auto Half = MakeExt80(UINT64_C(0x8000000000000000), 0x3FFEU);
  const auto Two = MakeExt80(UINT64_C(0x8000000000000000), 0x4000U);
  const auto Four = MakeExt80(UINT64_C(0x8000000000000000), 0x4001U);
  const auto Scale32768 = MakeExt80(UINT64_C(0x8000000000000000), 0x400EU);
  const auto ScaleNeg32768 = MakeExt80(UINT64_C(0x8000000000000000), 0xC00EU);
  const auto MaxPow2 = MakeExt80(UINT64_C(0x8000000000000000), 0x7FFEU);
  const auto MinNormal = MakeExt80(UINT64_C(0x8000000000000000), 0x0001U);
  const auto Denorm = MakeExt80(1U, 0x0000U);
  const auto SNaN = MakeExt80(UINT64_C(0x8000000000000001), 0x7FFFU);

  auto Run = [](uint16_t FCW, WasmSoftFloatBinary Op,
                FEXCore::CPU::WasmSoftFloatVector Left,
                FEXCore::CPU::WasmSoftFloatVector Right) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = FCW;
    (void)WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(Op), Left, Right);
    return std::to_array(Frame.State.flags);
  };

  // FYL2X: SNaN unmasked IM sets IE/ES/B; masked leaves ES/B clear.
  {
    auto F = Run(0x037EU, WasmSoftFloatBinary::Fyl2x, SNaN, One);
    CHECK(F[X87FLAG_IE_LOC] == 1);
    CHECK(F[X87FLAG_ES_LOC] == 1);
    CHECK(F[X87FLAG_B_LOC] == 1);
    auto M = Run(0x037FU, WasmSoftFloatBinary::Fyl2x, SNaN, One);
    CHECK(M[X87FLAG_IE_LOC] == 1);
    CHECK(M[X87FLAG_ES_LOC] == 0);
    CHECK(M[X87FLAG_B_LOC] == 0);
  }
  // FYL2X: overflow (2^16383 * log2(4)) with unmasked OM sets OE/ES/B.
  {
    auto F = Run(0x0377U, WasmSoftFloatBinary::Fyl2x, Four, MaxPow2);
    CHECK(F[X87FLAG_OE_LOC] == 1);
    CHECK(F[X87FLAG_ES_LOC] == 1);
    CHECK(F[X87FLAG_B_LOC] == 1);
  }
  // FYL2X(+/-0, +/-Inf) and FYL2XP1(-1, +/-Inf) return -/+Inf without raising ZE.
  {
    const auto PosInf = MakeExt80(UINT64_C(0x8000000000000000), 0x7FFFU);
    const auto NegInf = MakeExt80(UINT64_C(0x8000000000000000), 0xFFFFU);
    const auto NegOne = MakeExt80(UINT64_C(0x8000000000000000), 0xBFFFU);
    auto ZI = Run(0x037BU, WasmSoftFloatBinary::Fyl2x, Zero, PosInf);
    CHECK(ZI[X87FLAG_ZE_LOC] == 0);
    CHECK(ZI[X87FLAG_ES_LOC] == 0);
    auto ZN = Run(0x037BU, WasmSoftFloatBinary::Fyl2x, Zero, NegInf);
    CHECK(ZN[X87FLAG_ZE_LOC] == 0);
    CHECK(ZN[X87FLAG_ES_LOC] == 0);
    auto P1I = Run(0x037BU, WasmSoftFloatBinary::Fyl2xp1, NegOne, PosInf);
    CHECK(P1I[X87FLAG_ZE_LOC] == 0);
    CHECK(P1I[X87FLAG_ES_LOC] == 0);
    auto ZF = Run(0x037BU, WasmSoftFloatBinary::Fyl2x, Zero, One);
    CHECK(ZF[X87FLAG_ZE_LOC] == 1);
    CHECK(ZF[X87FLAG_ES_LOC] == 1);
  }
  // FYL2XP1: SNaN unmasked IM sets IE/ES/B; inexact finite with unmasked PM sets PE/ES/B.
  {
    auto F = Run(0x037EU, WasmSoftFloatBinary::Fyl2xp1, SNaN, One);
    CHECK(F[X87FLAG_IE_LOC] == 1);
    CHECK(F[X87FLAG_ES_LOC] == 1);
    CHECK(F[X87FLAG_B_LOC] == 1);
    auto P = Run(0x035FU, WasmSoftFloatBinary::Fyl2xp1, Half, One);
    CHECK(P[X87FLAG_PE_LOC] == 1);
    CHECK(P[X87FLAG_ES_LOC] == 1);
    CHECK(P[X87FLAG_B_LOC] == 1);
  }
  // FPATAN: SNaN unmasked IM sets IE/ES/B; denormal sets DE (+ ES/B when DM=0);
  // finite atan2(1, 1) with unmasked PM sets PE/ES/B.
  {
    auto F = Run(0x037EU, WasmSoftFloatBinary::Atan, One, SNaN);
    CHECK(F[X87FLAG_IE_LOC] == 1);
    CHECK(F[X87FLAG_ES_LOC] == 1);
    CHECK(F[X87FLAG_B_LOC] == 1);
    auto DU = Run(0x037DU, WasmSoftFloatBinary::Atan, Zero, Denorm);
    CHECK(DU[X87FLAG_DE_LOC] == 1);
    CHECK(DU[X87FLAG_ES_LOC] == 1);
    CHECK(DU[X87FLAG_B_LOC] == 1);
    auto DM = Run(0x037FU, WasmSoftFloatBinary::Atan, Zero, Denorm);
    CHECK(DM[X87FLAG_DE_LOC] == 1);
    CHECK(DM[X87FLAG_ES_LOC] == 0);
    CHECK(DM[X87FLAG_B_LOC] == 0);
    auto P = Run(0x035FU, WasmSoftFloatBinary::Atan, One, One);
    CHECK(P[X87FLAG_PE_LOC] == 1);
    CHECK(P[X87FLAG_ES_LOC] == 1);
    CHECK(P[X87FLAG_B_LOC] == 1);
  }
  // FSCALE: SNaN unmasked IM sets IE/ES/B; overflow unmasked OM sets OE/ES/B;
  // underflow unmasked UM sets UE/ES/B.
  {
    auto I = Run(0x037EU, WasmSoftFloatBinary::Scale, SNaN, Two);
    CHECK(I[X87FLAG_IE_LOC] == 1);
    CHECK(I[X87FLAG_ES_LOC] == 1);
    CHECK(I[X87FLAG_B_LOC] == 1);
    auto O = Run(0x0377U, WasmSoftFloatBinary::Scale, MaxPow2, Scale32768);
    CHECK(O[X87FLAG_OE_LOC] == 1);
    CHECK(O[X87FLAG_ES_LOC] == 1);
    CHECK(O[X87FLAG_B_LOC] == 1);
    auto U = Run(0x036FU, WasmSoftFloatBinary::Scale, MinNormal, ScaleNeg32768);
    CHECK(U[X87FLAG_UE_LOC] == 1);
    CHECK(U[X87FLAG_ES_LOC] == 1);
    CHECK(U[X87FLAG_B_LOC] == 1);
  }
}

} // namespace

void TestX87Fyl2xp1SmallInputs() {
  using namespace FEXCore::X86State;
  using FEXCore::CPU::WasmSoftFloatBinary;

  struct Case {
    FEXCore::CPU::WasmSoftFloatVector X;
    FEXCore::CPU::WasmSoftFloatVector Y;
    uint64_t ExpectedSig;
    uint16_t ExpectedSignExp;
    bool ExpectUE;
    bool ExpectDE;
  };
  const auto One = MakeExt80(UINT64_C(0x8000000000000000), 0x3FFFU);
  const auto Hundred = MakeExt80(UINT64_C(0xC800000000000000), 0x4005U);
  const Case Cases[] = {
    // Verified bit-for-bit on x86-64 hardware (FYL2XP1).
    {MakeExt80(UINT64_C(0x8000000000000000), 0x3FFFU - 64U), One,
     UINT64_C(0xB8AA3B295C17F0BB), 0x3FBFU, false, false},
    {MakeExt80(UINT64_C(0x8000000000000000), 0xBFFFU - 64U), One,
     UINT64_C(0xB8AA3B295C17F0BC), 0xBFBFU, false, false},
    {MakeExt80(UINT64_C(0x8000000000000000), 0x3FFFU - 25U), One,
     UINT64_C(0xB8AA3AFB318935C8), 0x3FE6U, false, false},
    {MakeExt80(UINT64_C(0x8000000000000000), 0xBFFFU - 25U), One,
     UINT64_C(0xB8AA3B5786A6CA76), 0xBFE6U, false, false},
    {MakeExt80(1U, 0x0000U), One, 1U, 0x0000U, true, true},
    {MakeExt80(1U, 0x0000U), Hundred, 0x90U, 0x0000U, true, true},
    {MakeExt80(1U, 0x0000U), MakeExt80(UINT64_C(0x8000000000000000), 0x3FFFU + 100U),
     UINT64_C(0xB8AA3B295C17F0BC), 0x0026U, false, true},
  };
  for (const auto& C : Cases) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = 0x037FU;
    const auto Out = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2xp1), C.X, C.Y);
    const uint64_t Sig = uint64_t {Out[0]} | (uint64_t {Out[1]} << 32);
    const uint16_t SignExp = static_cast<uint16_t>(Out[2]);
    CHECK(Sig == C.ExpectedSig);
    CHECK(SignExp == C.ExpectedSignExp);
    CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_UE_LOC] == (C.ExpectUE ? 1 : 0));
    CHECK(Frame.State.flags[X87FLAG_DE_LOC] == (C.ExpectDE ? 1 : 0));
  }
}

void TestX87Pc24FaddFsubTwoSum() {
  using namespace FEXCore::X86State;
  using FEXCore::CPU::WasmSoftFloatUnaryOperation;

  auto RunPc24 = [](uint8_t OpKind, uint64_t SigA, uint16_t SignExpA, uint64_t SigB, uint16_t SignExpB,
                    uint64_t ExpSig, uint16_t ExpSignExp, uint8_t ExpPE, uint8_t ExpC1) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = 0x003FU; // PC=24 (00), RNE (00), all 6 exceptions masked
    Frame.State.AbridgedFTW = 0x03U;
    Frame.State.flags[X87FLAG_TOP_LOC] = 0U;
    Frame.State.mm[0][0] = SigA;
    Frame.State.mm[0][1] = SignExpA;
    Frame.State.mm[1][0] = SigB;
    Frame.State.mm[1][1] = SignExpB;
    const uint64_t Packed = static_cast<uint64_t>(OpKind) | (uint64_t {0} << 8) |
                            (uint64_t {0} << 16) | (uint64_t {1} << 24);
    const std::array<uint64_t, 2> Words {Packed, 0U};
    (void)WafexSoftFloatUnary(&Frame, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::BinaryStack),
                              std::bit_cast<FEXCore::CPU::WasmSoftFloatVector>(Words));
    CHECK(Frame.State.mm[0][0] == ExpSig);
    CHECK(static_cast<uint16_t>(Frame.State.mm[0][1]) == ExpSignExp);
    CHECK(Frame.State.flags[X87FLAG_PE_LOC] == ExpPE);
    CHECK(Frame.State.flags[X87FLAG_C1_LOC] == ExpC1);
  };

  constexpr uint64_t OneSig = UINT64_C(0x8000000000000000);
  constexpr uint16_t TinyExp = static_cast<uint16_t>(0x3FFFU - 55U); // 2^-55 (in [2^-60, 2^60], lost in binary64 add to 1.0)
  constexpr uint16_t NegTinyExp = static_cast<uint16_t>(0x8000U | TinyExp);

  // Tiny-operand PC=24 FADD/FSUB cases exercising the TwoSum residual path (da +- db == da in binary64):
  RunPc24(0U, OneSig, 0x3FFFU, OneSig, TinyExp, OneSig, 0x3FFFU, 1U, 0U);      // +1.0 + 2^-55 -> +1.0, PE=1, C1=0
  RunPc24(1U, OneSig, 0x3FFFU, OneSig, TinyExp, OneSig, 0x3FFFU, 1U, 1U);      // +1.0 - 2^-55 -> +1.0, PE=1, C1=1
  RunPc24(0U, OneSig, 0xBFFFU, OneSig, NegTinyExp, OneSig, 0xBFFFU, 1U, 0U);   // -1.0 + (-2^-55) -> -1.0, PE=1, C1=0
  RunPc24(1U, OneSig, 0xBFFFU, OneSig, NegTinyExp, OneSig, 0xBFFFU, 1U, 1U);   // -1.0 - (-2^-55) -> -1.0, PE=1, C1=1
  // Exact control: +1.0 + 0.5 -> +1.5, PE=0, C1=0
  RunPc24(0U, OneSig, 0x3FFFU, OneSig, 0x3FFEU, UINT64_C(0xC000000000000000), 0x3FFFU, 0U, 0U);
}

void TestSSEFloatUnmaskedExactInexactPEAndDEPrecedence() {
  using FEXCore::CPU::WasmSSEOperation;
  using FEXCore::CPU::WasmSoftFloatBinary;
  using namespace FEXCore::X86State;
  constexpr uint32_t kMXCSRIE = 1U << 0;
  constexpr uint32_t kMXCSRDE = 1U << 1;
  constexpr uint32_t kMXCSRZE = 1U << 2;
  constexpr uint32_t kMXCSROE = 1U << 3;
  constexpr uint32_t kMXCSRUnmaskedOE = 0x1B80U; // FTZ=0, OM=0, PM=1, RNE
  constexpr uint32_t kMXCSRUnmaskedDE = 0x1E80U; // FTZ=0, DM=0, ZM=1, IM=1, RNE

  auto Run32 = [&](uint32_t MXCSR, WasmSSEOperation Op, uint32_t A, uint32_t B) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = MXCSR;
    auto Res = Unpack(WafexSSEFloat32(&Frame, static_cast<uint32_t>(Op), A, B));
    CHECK((Frame.State.mxcsr & 0x3FU) == Res.Flags);
    return Res.Flags;
  };
  auto Run64 = [&](uint32_t MXCSR, WasmSSEOperation Op, uint64_t A, uint64_t B) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.mxcsr = MXCSR;
    auto Res = Unpack(WafexSSEFloat64(&Frame, static_cast<uint32_t>(Op), A, B));
    CHECK((Frame.State.mxcsr & 0x3FU) == Res.Flags);
    return Res.Flags;
  };

  // Unmasked OE/UE preserve exact/inexact PE on SSE f32 (verified on x86-64 hardware).
  CHECK(Run32(kMXCSRUnmaskedOE, WasmSSEOperation::Multiply, 0x7F7FFFFFU, 0x40000000U) == kMXCSROE);
  CHECK(Run32(kMXCSRUnmaskedOE, WasmSSEOperation::Multiply, 0x7F7FFFFFU, 0x3FC00001U) == (kMXCSROE | kMXCSRPE));
  CHECK(Run32(kMXCSRUnmaskedOE, WasmSSEOperation::Add, 0x7F7FFFFFU, 0x7F7FFFFFU) == kMXCSROE);
  CHECK(Run32(kMXCSRUnmaskedOE, WasmSSEOperation::Add, 0x7F7FFFFFU, 0x7F7FFFFEU) == (kMXCSROE | kMXCSRPE));
  CHECK(Run32(kMXCSRUnmaskedOE, WasmSSEOperation::Divide, 0x7F7FFFFFU, 0x3F000000U) == kMXCSROE);
  CHECK(Run32(kMXCSRUnmaskedOE, WasmSSEOperation::Divide, 0x7F7FFFFFU, 0x3F000001U) == (kMXCSROE | kMXCSRPE));
  CHECK(Run32(kMXCSRUnmaskedUE, WasmSSEOperation::Multiply, 0x00800000U, 0x3F000000U) == kMXCSRUE);
  CHECK(Run32(kMXCSRUnmaskedUE, WasmSSEOperation::Multiply, 0x00800001U, 0x3F400001U) == (kMXCSRUE | kMXCSRPE));
  CHECK(Run32(kMXCSRUnmaskedUE, WasmSSEOperation::Divide, 0x00800000U, 0x40000000U) == kMXCSRUE);
  CHECK(Run32(kMXCSRUnmaskedUE, WasmSSEOperation::Divide, 0x00800001U, 0x40A00000U) == (kMXCSRUE | kMXCSRPE));

  // Unmasked OE/UE preserve exact/inexact PE on SSE2 f64 (verified on x86-64 hardware).
  CHECK(Run64(kMXCSRUnmaskedOE, WasmSSEOperation::Multiply, UINT64_C(0x7FEFFFFFFFFFFFFF), UINT64_C(0x4000000000000000)) == kMXCSROE);
  CHECK(Run64(kMXCSRUnmaskedOE, WasmSSEOperation::Multiply, UINT64_C(0x7FEFFFFFFFFFFFFF), UINT64_C(0x3FF8000000000001)) == (kMXCSROE | kMXCSRPE));
  CHECK(Run64(kMXCSRUnmaskedOE, WasmSSEOperation::Add, UINT64_C(0x7FEFFFFFFFFFFFFF), UINT64_C(0x7FEFFFFFFFFFFFFF)) == kMXCSROE);
  CHECK(Run64(kMXCSRUnmaskedOE, WasmSSEOperation::Add, UINT64_C(0x7FEFFFFFFFFFFFFF), UINT64_C(0x7FEFFFFFFFFFFFFE)) == (kMXCSROE | kMXCSRPE));
  CHECK(Run64(kMXCSRUnmaskedUE, WasmSSEOperation::Multiply, UINT64_C(0x0010000000000000), UINT64_C(0x3FE0000000000000)) == kMXCSRUE);
  CHECK(Run64(kMXCSRUnmaskedUE, WasmSSEOperation::Multiply, UINT64_C(0x0010000000000001), UINT64_C(0x3FE8000000000001)) == (kMXCSRUE | kMXCSRPE));
  CHECK(Run64(kMXCSRUnmaskedUE, WasmSSEOperation::Divide, UINT64_C(0x0010000000000001), UINT64_C(0x4014000000000000)) == (kMXCSRUE | kMXCSRPE));

  // DIV(subnormal, 0.0) and SQRT(-subnormal) report ZE/IE without DE on SSE/SSE2.
  CHECK(Run32(kMXCSRDefault, WasmSSEOperation::Divide, 0x00000001U, 0x00000000U) == kMXCSRZE);
  CHECK(Run32(kMXCSRUnmaskedDE, WasmSSEOperation::Divide, 0x00000001U, 0x00000000U) == kMXCSRZE);
  CHECK(Run32(kMXCSRDefault, WasmSSEOperation::SquareRoot, 0x80000001U, 0x00000000U) == kMXCSRIE);
  CHECK(Run32(kMXCSRUnmaskedDE, WasmSSEOperation::SquareRoot, 0x80000001U, 0x00000000U) == kMXCSRIE);
  CHECK(Run32(kMXCSRDefault, WasmSSEOperation::Multiply, 0x00000001U, 0x7F800000U) == kMXCSRDE);
  CHECK(Run64(kMXCSRDefault, WasmSSEOperation::Divide, 1ULL, 0ULL) == kMXCSRZE);
  CHECK(Run64(kMXCSRUnmaskedDE, WasmSSEOperation::Divide, 1ULL, 0ULL) == kMXCSRZE);
  CHECK(Run64(kMXCSRDefault, WasmSSEOperation::SquareRoot, UINT64_C(0x8000000000000001), 0ULL) == kMXCSRIE);
  CHECK(Run64(kMXCSRUnmaskedDE, WasmSSEOperation::SquareRoot, UINT64_C(0x8000000000000001), 0ULL) == kMXCSRIE);
  CHECK(Run64(kMXCSRDefault, WasmSSEOperation::Multiply, 1ULL, UINT64_C(0x7FF0000000000000)) == kMXCSRDE);

  // FYL2X(x=0, y=denormal) raises ZE only (no DE, no ES/B when DM=0, ZM=1).
  const auto Zero = MakeExt80(0U, 0x0000U);
  const auto Denorm = MakeExt80(1U, 0x0000U);
  for (uint16_t FCW : {uint16_t {0x037FU}, uint16_t {0x037DU}}) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = FCW;
    const auto Out = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2x), Zero, Denorm);
    CHECK((uint64_t {Out[0]} | (uint64_t {Out[1]} << 32)) == UINT64_C(0x8000000000000000));
    CHECK(static_cast<uint16_t>(Out[2]) == 0xFFFFU);
    CHECK(Frame.State.flags[X87FLAG_ZE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_DE_LOC] == 0);
    CHECK(Frame.State.flags[X87FLAG_ES_LOC] == 0);
    CHECK(Frame.State.flags[X87FLAG_B_LOC] == 0);
  }
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = 0x037FU;
    const auto Out = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2x), Denorm, Zero);
    CHECK((uint64_t {Out[0]} | (uint64_t {Out[1]} << 32)) == 0U);
    CHECK(static_cast<uint16_t>(Out[2]) == 0x8000U);
    CHECK(Frame.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_ZE_LOC] == 0);
  }
}

void TestX87SpecialValueFlagsAndPrecedence() {
  using namespace FEXCore::X86State;
  using FEXCore::CPU::WasmSoftFloatBinary;
  using FEXCore::CPU::WasmSoftFloatUnaryOperation;

  const auto One = MakeExt80(UINT64_C(0x8000000000000000), 0x3FFFU);
  const auto NegOne = MakeExt80(UINT64_C(0x8000000000000000), 0xBFFFU);
  const auto Denorm = MakeExt80(1U, 0x0000U);
  const auto PseudoDenorm = MakeExt80(UINT64_C(0x8000000000000000), 0x0000U);
  const auto PseudoDenormHalf = MakeExt80(UINT64_C(0xC000000000000000), 0x0000U);

  // F2XM1(+/-1.0) raises PE (and ES/B when PM=0) on Intel x87 hardware.
  for (const auto Input : {One, NegOne}) {
    for (uint16_t FCW : {uint16_t {0x037FU}, uint16_t {0x035FU}}) {
      FEXCore::Core::CpuStateFrame Frame {};
      Frame.State.FCW = FCW;
      const auto Out = WafexSoftFloatUnary(&Frame, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::F2XM1), Input);
      const uint16_t ExpSignExp = (Input[2] & 0x8000U) ? 0xBFFEU : 0x3FFFU;
      CHECK((uint64_t {Out[0]} | (uint64_t {Out[1]} << 32)) == UINT64_C(0x8000000000000000));
      CHECK(static_cast<uint16_t>(Out[2]) == ExpSignExp);
      CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
      CHECK(Frame.State.flags[X87FLAG_C1_LOC] == 0);
      const int ExpectTrap = (FCW & 0x0020U) == 0 ? 1 : 0;
      CHECK(Frame.State.flags[X87FLAG_ES_LOC] == ExpectTrap);
      CHECK(Frame.State.flags[X87FLAG_B_LOC] == ExpectTrap);
    }
  }

  // F2XM1 pseudo-denormals normalize to exp=1 after recording DE; 2^-16382*ln(2)
  // underflows (UE=1), while 1.5*2^-16382*ln(2) stays normal (UE=0 even on UM=0).
  for (uint16_t FCW : {uint16_t {0x037FU}, uint16_t {0x036FU}}) {
    FEXCore::Core::CpuStateFrame SubFrame {};
    SubFrame.State.FCW = FCW;
    const auto SubOut = WafexSoftFloatUnary(&SubFrame, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::F2XM1), PseudoDenorm);
    CHECK(SubFrame.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(SubFrame.State.flags[X87FLAG_UE_LOC] == 1);
    CHECK(SubFrame.State.flags[X87FLAG_PE_LOC] == 1);
    const int ExpectTrap = (FCW & 0x0010U) == 0 ? 1 : 0;
    CHECK(SubFrame.State.flags[X87FLAG_ES_LOC] == ExpectTrap);
    CHECK(SubFrame.State.flags[X87FLAG_B_LOC] == ExpectTrap);
    if (FCW == 0x037FU) {
      CHECK((uint64_t {SubOut[0]} | (uint64_t {SubOut[1]} << 32)) == UINT64_C(0x58B90BFBE8E7BCD6));
      CHECK(static_cast<uint16_t>(SubOut[2]) == 0x0000U);
    }

    FEXCore::Core::CpuStateFrame NormFrame {};
    NormFrame.State.FCW = FCW;
    const auto NormOut = WafexSoftFloatUnary(&NormFrame, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::F2XM1), PseudoDenormHalf);
    CHECK((uint64_t {NormOut[0]} | (uint64_t {NormOut[1]} << 32)) == UINT64_C(0x851591F9DD5B9B41));
    CHECK(static_cast<uint16_t>(NormOut[2]) == 0x0001U);
    CHECK(NormFrame.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(NormFrame.State.flags[X87FLAG_UE_LOC] == 0);
    CHECK(NormFrame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(NormFrame.State.flags[X87FLAG_ES_LOC] == 0);
    CHECK(NormFrame.State.flags[X87FLAG_B_LOC] == 0);
  }

  // FSIN/FTAN of +denormal raise DE|UE|PE (masked) and trap ES/B on UM=0;
  // pseudo-denormals normalize to exp=1 (no UE, no ES/B even on UM=0).
  for (const auto Op : {WasmSoftFloatUnaryOperation::Sin, WasmSoftFloatUnaryOperation::Tan}) {
    for (uint16_t FCW : {uint16_t {0x037FU}, uint16_t {0x036FU}}) {
      FEXCore::Core::CpuStateFrame Frame {};
      Frame.State.FCW = FCW;
      const auto Out = WafexSoftFloatUnary(&Frame, static_cast<uint32_t>(Op), Denorm);
      CHECK((uint64_t {Out[0]} | (uint64_t {Out[1]} << 32)) == 1U);
      CHECK(static_cast<uint16_t>(Out[2]) == 0x0000U);
      CHECK(Frame.State.flags[X87FLAG_DE_LOC] == 1);
      CHECK(Frame.State.flags[X87FLAG_UE_LOC] == 1);
      CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
      const int ExpectTrap = (FCW & 0x0010U) == 0 ? 1 : 0;
      CHECK(Frame.State.flags[X87FLAG_ES_LOC] == ExpectTrap);
      CHECK(Frame.State.flags[X87FLAG_B_LOC] == ExpectTrap);
    }
    for (const auto PInput : {PseudoDenorm, PseudoDenormHalf}) {
      FEXCore::Core::CpuStateFrame PFrame {};
      PFrame.State.FCW = 0x036FU;
      const auto POut = WafexSoftFloatUnary(&PFrame, static_cast<uint32_t>(Op), PInput);
      CHECK((uint64_t {POut[0]} | (uint64_t {POut[1]} << 32)) == (uint64_t {PInput[0]} | (uint64_t {PInput[1]} << 32)));
      CHECK(static_cast<uint16_t>(POut[2]) == 0x0001U);
      CHECK(PFrame.State.flags[X87FLAG_DE_LOC] == 1);
      CHECK(PFrame.State.flags[X87FLAG_UE_LOC] == 0);
      CHECK(PFrame.State.flags[X87FLAG_PE_LOC] == 1);
      CHECK(PFrame.State.flags[X87FLAG_ES_LOC] == 0);
    }
  }

  // Binary x87 transcendentals normalize pseudo-denormals after recording DE.
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = 0x037FU;
    const auto LogOut = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2x), PseudoDenorm, One);
    CHECK((uint64_t {LogOut[0]} | (uint64_t {LogOut[1]} << 32)) == UINT64_C(0xFFF8000000000000));
    CHECK(static_cast<uint16_t>(LogOut[2]) == 0xC00CU);
    CHECK(Frame.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_UE_LOC] == 0);
  }
  {
    // Intel x87 FYL2X raises PE on PseudoDenormHalf (inexact) and exact 2.0,
    // traps ES/B when PM=0, and keeps PE=0 when x == 1.0 or y == 0.0.
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = 0x035FU; // PM=0
    const auto LogOut = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2x), PseudoDenormHalf, One);
    CHECK((uint64_t {LogOut[0]} | (uint64_t {LogOut[1]} << 32)) == UINT64_C(0xFFF5A8FF971810A6));
    CHECK(static_cast<uint16_t>(LogOut[2]) == 0xC00CU);
    CHECK(Frame.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_UE_LOC] == 0);
    CHECK(Frame.State.flags[X87FLAG_ES_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_B_LOC] == 1);

    FEXCore::Core::CpuStateFrame TwoFrame {};
    TwoFrame.State.FCW = 0x037FU;
    const auto Two = MakeExt80(UINT64_C(0x8000000000000000), 0x4000U);
    const auto TwoOut = WafexSoftFloatBinary(&TwoFrame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2x), Two, One);
    CHECK((uint64_t {TwoOut[0]} | (uint64_t {TwoOut[1]} << 32)) == UINT64_C(0x8000000000000000));
    CHECK(static_cast<uint16_t>(TwoOut[2]) == 0x3FFFU);
    CHECK(TwoFrame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(TwoFrame.State.flags[X87FLAG_DE_LOC] == 0);

    FEXCore::Core::CpuStateFrame OneFrame {};
    OneFrame.State.FCW = 0x035FU;
    const auto Zero = MakeExt80(0U, 0x0000U);
    (void)WafexSoftFloatBinary(&OneFrame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2x), One, One);
    CHECK(OneFrame.State.flags[X87FLAG_PE_LOC] == 0);
    CHECK(OneFrame.State.flags[X87FLAG_ES_LOC] == 0);
    (void)WafexSoftFloatBinary(&OneFrame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2x), Two, Zero);
    CHECK(OneFrame.State.flags[X87FLAG_PE_LOC] == 0);
    CHECK(OneFrame.State.flags[X87FLAG_ES_LOC] == 0);
  }
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = 0x037FU;
    const auto Log1Out = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Fyl2xp1), PseudoDenorm, One);
    CHECK((uint64_t {Log1Out[0]} | (uint64_t {Log1Out[1]} << 32)) == UINT64_C(0xB8AA3B295C17F0BC));
    CHECK(static_cast<uint16_t>(Log1Out[2]) == 0x0001U);
    CHECK(Frame.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_UE_LOC] == 0);
  }
  {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = 0x037FU;
    const auto AtanOut = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Atan), PseudoDenorm, One);
    CHECK((uint64_t {AtanOut[0]} | (uint64_t {AtanOut[1]} << 32)) == UINT64_C(0x8000000000000000));
    CHECK(static_cast<uint16_t>(AtanOut[2]) == 0x0001U);
    CHECK(Frame.State.flags[X87FLAG_DE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_PE_LOC] == 1);
    CHECK(Frame.State.flags[X87FLAG_UE_LOC] == 0);
  }
}

void TestX87RoundingModesAndC1() {
  using namespace FEXCore::X86State;
  using FEXCore::CPU::WasmSoftFloatBinary;
  using FEXCore::CPU::WasmSoftFloatUnaryOperation;

  const auto Zero = MakeExt80(0U, 0x0000U);
  const auto NegZero = MakeExt80(0U, 0x8000U);
  const auto One = MakeExt80(UINT64_C(0x8000000000000000), 0x3FFFU);
  const auto NegOne = MakeExt80(UINT64_C(0x8000000000000000), 0xBFFFU);
  const auto Denorm = MakeExt80(1U, 0x0000U);
  const auto NegDenorm = MakeExt80(1U, 0x8000U);
  const auto MaxNorm = MakeExt80(UINT64_C(0xFFFFFFFFFFFFFFFF), 0x7FFEU);
  const auto NegMaxNorm = MakeExt80(UINT64_C(0xFFFFFFFFFFFFFFFF), 0xFFFEU);
  const auto PInf = MakeExt80(UINT64_C(0x8000000000000000), 0x7FFFU);
  const auto NInf = MakeExt80(UINT64_C(0x8000000000000000), 0xFFFFU);
  const auto Half = MakeExt80(UINT64_C(0x8000000000000000), 0x3FFEU);
  const auto NegHalf = MakeExt80(UINT64_C(0x8000000000000000), 0xBFFEU);
  const auto OneHalf = MakeExt80(UINT64_C(0xC000000000000000), 0x3FFFU);
  const auto NegOneHalf = MakeExt80(UINT64_C(0xC000000000000000), 0xBFFFU);

  uint32_t Failures = 0;

  // FPATAN special constants (pi, pi/2, pi/4, 3*pi/4) across RC=0..3 + C1.
  struct AtanSpec {
    const char* Name;
    FEXCore::CPU::WasmSoftFloatVector Y, X;
    uint16_t Exp;
    uint64_t LowSig, HighSig;
  };
  const AtanSpec AtanSpecs[] = {
    {"(+0,-0)", Zero, NegZero, 0x4000U, UINT64_C(0xC90FDAA22168C234), UINT64_C(0xC90FDAA22168C235)},
    {"(-0,-0)", NegZero, NegZero, 0xC000U, UINT64_C(0xC90FDAA22168C234), UINT64_C(0xC90FDAA22168C235)},
    {"(+0,-Inf)", Zero, NInf, 0x4000U, UINT64_C(0xC90FDAA22168C234), UINT64_C(0xC90FDAA22168C235)},
    {"(+Inf,+Inf)", PInf, PInf, 0x3FFEU, UINT64_C(0xC90FDAA22168C234), UINT64_C(0xC90FDAA22168C235)},
    {"(+Inf,-Inf)", PInf, NInf, 0x4000U, UINT64_C(0x96CBE3F9990E91A7), UINT64_C(0x96CBE3F9990E91A8)},
    {"(+1,+0)", One, Zero, 0x3FFFU, UINT64_C(0xC90FDAA22168C234), UINT64_C(0xC90FDAA22168C235)},
    {"(-1,+0)", NegOne, Zero, 0xBFFFU, UINT64_C(0xC90FDAA22168C234), UINT64_C(0xC90FDAA22168C235)},
  };
  for (const auto& S : AtanSpecs) {
    const bool Neg = (S.Exp & 0x8000U) != 0;
    for (uint16_t RC = 0; RC < 4; ++RC) {
      FEXCore::Core::CpuStateFrame Frame {};
      Frame.State.FCW = static_cast<uint16_t>(0x037FU | (RC << 10));
      const bool RoundAway = RC == 0 || (RC == 1 && Neg) || (RC == 2 && !Neg);
      const auto Out = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Atan), S.Y, S.X);
      const uint64_t GotSig = uint64_t {Out[0]} | (uint64_t {Out[1]} << 32);
      const uint16_t GotExp = static_cast<uint16_t>(Out[2]);
      const uint64_t ExpSig = RoundAway ? S.HighSig : S.LowSig;
      const uint8_t GotPE = Frame.State.flags[X87FLAG_PE_LOC];
      const uint8_t GotC1 = Frame.State.flags[X87FLAG_C1_LOC];
      const uint8_t ExpC1 = RoundAway ? 1 : 0;
      ++g_checks;
      if (GotSig != ExpSig || GotExp != S.Exp || GotPE != 1 || GotC1 != ExpC1) {
        ++Failures;
        std::fprintf(stderr, "FAIL FPATAN %s rc=%u got=(%04x:%016llx PE=%u C1=%u) exp=(%04x:%016llx PE=1 C1=%u)\n",
                     S.Name, RC, GotExp, static_cast<unsigned long long>(GotSig), GotPE, GotC1,
                     S.Exp, static_cast<unsigned long long>(ExpSig), ExpC1);
      }
    }
  }

  // FSCALE overflow/underflow C1 across RC=0..3.
  auto CheckScale = [&](const char* Name, FEXCore::CPU::WasmSoftFloatVector Val, FEXCore::CPU::WasmSoftFloatVector Scale,
                        uint16_t RC, uint64_t ExpSig, uint16_t ExpSignExp, uint8_t ExpC1) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = static_cast<uint16_t>(0x037FU | (RC << 10));
    const auto Out = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(WasmSoftFloatBinary::Scale), Val, Scale);
    const uint64_t GotSig = uint64_t {Out[0]} | (uint64_t {Out[1]} << 32);
    const uint16_t GotExp = static_cast<uint16_t>(Out[2]);
    const uint8_t GotC1 = Frame.State.flags[X87FLAG_C1_LOC];
    ++g_checks;
    if (GotSig != ExpSig || GotExp != ExpSignExp || GotC1 != ExpC1) {
      ++Failures;
      std::fprintf(stderr, "FAIL FSCALE %s rc=%u got=(%04x:%016llx C1=%u) exp=(%04x:%016llx C1=%u)\n",
                   Name, RC, GotExp, static_cast<unsigned long long>(GotSig), GotC1,
                   ExpSignExp, static_cast<unsigned long long>(ExpSig), ExpC1);
    }
  };
  constexpr uint64_t InfSig = UINT64_C(0x8000000000000000);
  constexpr uint64_t MaxSig = UINT64_C(0xFFFFFFFFFFFFFFFF);
  CheckScale("MaxNorm,+1", MaxNorm, One, 0, InfSig, 0x7FFFU, 1);
  CheckScale("MaxNorm,+1", MaxNorm, One, 1, MaxSig, 0x7FFEU, 0);
  CheckScale("MaxNorm,+1", MaxNorm, One, 2, InfSig, 0x7FFFU, 1);
  CheckScale("MaxNorm,+1", MaxNorm, One, 3, MaxSig, 0x7FFEU, 0);
  CheckScale("NegMaxNorm,+1", NegMaxNorm, One, 0, InfSig, 0xFFFFU, 1);
  CheckScale("NegMaxNorm,+1", NegMaxNorm, One, 1, InfSig, 0xFFFFU, 1);
  CheckScale("NegMaxNorm,+1", NegMaxNorm, One, 2, MaxSig, 0xFFFEU, 0);
  CheckScale("NegMaxNorm,+1", NegMaxNorm, One, 3, MaxSig, 0xFFFEU, 0);
  CheckScale("Denorm,-1", Denorm, NegOne, 0, 0U, 0x0000U, 0);
  CheckScale("Denorm,-1", Denorm, NegOne, 2, 1U, 0x0000U, 1);
  CheckScale("NegDenorm,-1", NegDenorm, NegOne, 1, 1U, 0x8000U, 1);
  CheckScale("NegDenorm,-1", NegDenorm, NegOne, 2, 0U, 0x8000U, 0);

  // FBSTP C1 and rounding across RC=0..3 (plus out-of-range #IA -> C1=0, PE=0).
  auto CheckBCD = [&](const char* Name, FEXCore::CPU::WasmSoftFloatVector Val, uint16_t RC, uint8_t ExpB0,
                      uint8_t ExpB9, uint8_t ExpIE, uint8_t ExpPE, uint8_t ExpC1) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = static_cast<uint16_t>(0x037FU | (RC << 10));
    const auto Out = WafexSoftFloatUnary(&Frame, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::BCDStore), Val);
    const auto Bytes = std::bit_cast<std::array<uint8_t, 16>>(Out);
    const uint64_t InSig = uint64_t {Val[0]} | (uint64_t {Val[1]} << 32);
    const uint16_t InExp = static_cast<uint16_t>(Val[2]);
    const uint8_t GotIE = Frame.State.flags[X87FLAG_IE_LOC];
    const uint8_t GotPE = Frame.State.flags[X87FLAG_PE_LOC];
    const uint8_t GotC1 = Frame.State.flags[X87FLAG_C1_LOC];
    ++g_checks;
    if (Bytes[0] != ExpB0 || Bytes[9] != ExpB9 || GotIE != ExpIE || GotPE != ExpPE || GotC1 != ExpC1) {
      ++Failures;
      std::fprintf(stderr,
                   "FAIL FBSTP %s rc=%u in=%04x:%016llx got=(b0=%02x b9=%02x IE=%u PE=%u C1=%u) "
                   "exp=(b0=%02x b9=%02x IE=%u PE=%u C1=%u)\n",
                   Name, RC, InExp, static_cast<unsigned long long>(InSig),
                   Bytes[0], Bytes[9], GotIE, GotPE, GotC1, ExpB0, ExpB9, ExpIE, ExpPE, ExpC1);
    }
  };
  CheckBCD("Half", Half, 0, 0x00U, 0x00U, 0, 1, 0);
  CheckBCD("Half", Half, 2, 0x01U, 0x00U, 0, 1, 1);
  CheckBCD("NegHalf", NegHalf, 1, 0x01U, 0x80U, 0, 1, 1);
  CheckBCD("NegHalf", NegHalf, 2, 0x00U, 0x80U, 0, 1, 0);
  CheckBCD("OneHalf", OneHalf, 0, 0x02U, 0x00U, 0, 1, 1);
  CheckBCD("OneHalf", OneHalf, 1, 0x01U, 0x00U, 0, 1, 0);
  CheckBCD("NegOneHalf", NegOneHalf, 1, 0x02U, 0x80U, 0, 1, 1);
  CheckBCD("NegOneHalf", NegOneHalf, 2, 0x01U, 0x80U, 0, 1, 0);
  CheckBCD("Denorm", Denorm, 2, 0x01U, 0x00U, 0, 1, 1);
  CheckBCD("NegDenorm", NegDenorm, 1, 0x01U, 0x80U, 0, 1, 1);
  const auto EdgeBCD = MakeExt80(UINT64_C(0xDE0B6B3A763FFFF8), 0x403AU); // 10^18 - 0.5
  CheckBCD("EdgeBCD", EdgeBCD, 0, 0x00U, 0xFFU, 1, 0, 0);
  CheckBCD("EdgeBCD", EdgeBCD, 1, 0x99U, 0x00U, 0, 1, 0);
  CheckBCD("EdgeBCD", EdgeBCD, 2, 0x00U, 0xFFU, 1, 0, 0);
  CheckBCD("EdgeBCD", EdgeBCD, 3, 0x99U, 0x00U, 0, 1, 0);

  // Transcendental C1 (round-up bit) and directed RC=0..3 across FYL2X, FYL2XP1,
  // F2XM1, FSIN, FCOS, FPTAN, and FSINCOS (measured on Intel x87 hardware).
  auto CheckBinTrans = [&](const char* Name, WasmSoftFloatBinary Op, FEXCore::CPU::WasmSoftFloatVector Left,
                           FEXCore::CPU::WasmSoftFloatVector Right, uint16_t RC, uint16_t ExpSE, uint64_t ExpSig,
                           uint8_t ExpPE, uint8_t ExpC1) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = static_cast<uint16_t>(0x037FU | (RC << 10));
    Frame.State.flags[X87FLAG_C1_LOC] = static_cast<uint8_t>(ExpC1 ^ 1u);
    const auto Out = WafexSoftFloatBinary(&Frame, static_cast<uint32_t>(Op), Left, Right);
    const uint64_t GotSig = uint64_t {Out[0]} | (uint64_t {Out[1]} << 32);
    const uint16_t GotSE = static_cast<uint16_t>(Out[2]);
    const uint8_t GotPE = Frame.State.flags[X87FLAG_PE_LOC];
    const uint8_t GotC1 = Frame.State.flags[X87FLAG_C1_LOC];
    ++g_checks;
    if (GotSE != ExpSE || GotSig != ExpSig || GotPE != ExpPE || GotC1 != ExpC1) {
      ++Failures;
      std::fprintf(stderr,
                   "FAIL %s rc=%u in=(%04x:%016llx,%04x:%016llx) got=(%04x:%016llx PE=%u C1=%u) "
                   "exp=(%04x:%016llx PE=%u C1=%u)\n",
                   Name, RC,
                   static_cast<uint16_t>(Left[2]), static_cast<unsigned long long>(uint64_t {Left[0]} | (uint64_t {Left[1]} << 32)),
                   static_cast<uint16_t>(Right[2]), static_cast<unsigned long long>(uint64_t {Right[0]} | (uint64_t {Right[1]} << 32)),
                   GotSE, static_cast<unsigned long long>(GotSig), GotPE, GotC1,
                   ExpSE, static_cast<unsigned long long>(ExpSig), ExpPE, ExpC1);
    }
  };
  auto CheckUnaryTrans = [&](const char* Name, WasmSoftFloatUnaryOperation Op, FEXCore::CPU::WasmSoftFloatVector Val,
                             uint16_t RC, uint16_t ExpSE, uint64_t ExpSig, uint8_t ExpPE, uint8_t ExpC1) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = static_cast<uint16_t>(0x037FU | (RC << 10));
    Frame.State.flags[X87FLAG_C1_LOC] = static_cast<uint8_t>(ExpC1 ^ 1u);
    const auto Out = WafexSoftFloatUnary(&Frame, static_cast<uint32_t>(Op), Val);
    const uint64_t GotSig = uint64_t {Out[0]} | (uint64_t {Out[1]} << 32);
    const uint16_t GotSE = static_cast<uint16_t>(Out[2]);
    const uint8_t GotPE = Frame.State.flags[X87FLAG_PE_LOC];
    const uint8_t GotC1 = Frame.State.flags[X87FLAG_C1_LOC];
    ++g_checks;
    if (GotSE != ExpSE || GotSig != ExpSig || GotPE != ExpPE || GotC1 != ExpC1) {
      ++Failures;
      std::fprintf(stderr,
                   "FAIL %s rc=%u in=%04x:%016llx got=(%04x:%016llx PE=%u C1=%u) exp=(%04x:%016llx PE=%u C1=%u)\n",
                   Name, RC,
                   static_cast<uint16_t>(Val[2]), static_cast<unsigned long long>(uint64_t {Val[0]} | (uint64_t {Val[1]} << 32)),
                   GotSE, static_cast<unsigned long long>(GotSig), GotPE, GotC1,
                   ExpSE, static_cast<unsigned long long>(ExpSig), ExpPE, ExpC1);
    }
  };
  auto CheckSinCosC1 = [&](const char* Name, FEXCore::CPU::WasmSoftFloatVector Val, uint16_t RC,
                           uint16_t ExpCosSE, uint64_t ExpCosSig, uint8_t ExpC1) {
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.State.FCW = static_cast<uint16_t>(0x037FU | (RC << 10));
    Frame.State.flags[X87FLAG_TOP_LOC] = 1;
    Frame.State.AbridgedFTW = 0x02U;
    Frame.State.mm[1][0] = uint64_t {Val[0]} | (uint64_t {Val[1]} << 32);
    Frame.State.mm[1][1] = static_cast<uint16_t>(Val[2]);
    Frame.State.flags[X87FLAG_C1_LOC] = static_cast<uint8_t>(ExpC1 ^ 1u);
    const uint64_t Packed = 3U; // Kind=3 (SinCos)
    (void)WafexSoftFloatUnary(&Frame, static_cast<uint32_t>(WasmSoftFloatUnaryOperation::TrigStack),
                              MakeExt80(Packed, 0));
    const unsigned Top = Frame.State.flags[X87FLAG_TOP_LOC] & 7U;
    const uint64_t GotCosSig = Frame.State.mm[Top][0];
    const uint16_t GotCosSE = static_cast<uint16_t>(Frame.State.mm[Top][1]);
    const uint8_t GotC1 = Frame.State.flags[X87FLAG_C1_LOC];
    ++g_checks;
    if (GotCosSE != ExpCosSE || GotCosSig != ExpCosSig || GotC1 != ExpC1) {
      ++Failures;
      std::fprintf(stderr,
                   "FAIL FSINCOS %s rc=%u in=%04x:%016llx got=(cos=%04x:%016llx C1=%u) exp=(cos=%04x:%016llx C1=%u)\n",
                   Name, RC,
                   static_cast<uint16_t>(Val[2]), static_cast<unsigned long long>(uint64_t {Val[0]} | (uint64_t {Val[1]} << 32)),
                   GotCosSE, static_cast<unsigned long long>(GotCosSig), GotC1,
                   ExpCosSE, static_cast<unsigned long long>(ExpCosSig), ExpC1);
    }
  };

  const auto Two = MakeExt80(UINT64_C(0x8000000000000000), 0x4000U);
  const auto Three = MakeExt80(UINT64_C(0xC000000000000000), 0x4000U);
  const auto Quarter = MakeExt80(UINT64_C(0x8000000000000000), 0x3FFDU);
  const auto NegQuarter = MakeExt80(UINT64_C(0x8000000000000000), 0xBFFDU);
  const auto PseudoDenorm = MakeExt80(UINT64_C(0x8000000000000000), 0x0000U);
  const auto MinNorm = MakeExt80(UINT64_C(0x8000000000000000), 0x0001U);

  // FYL2X (RC=0..3 + C1): exact 2.0 -> C1=0; 0.5 & pden8/minN (k < 0) -> RN/RD C1=1, RU/RTZ step toward 0 C1=0.
  CheckBinTrans("FYL2X(3,1)", WasmSoftFloatBinary::Fyl2x, Three, One, 0, 0x3FFFU, UINT64_C(0xCAE00D1CFDEB43D0), 1, 1);
  CheckBinTrans("FYL2X(3,1)", WasmSoftFloatBinary::Fyl2x, Three, One, 1, 0x3FFFU, UINT64_C(0xCAE00D1CFDEB43CF), 1, 0);
  CheckBinTrans("FYL2X(3,1)", WasmSoftFloatBinary::Fyl2x, Three, One, 2, 0x3FFFU, UINT64_C(0xCAE00D1CFDEB43D0), 1, 1);
  CheckBinTrans("FYL2X(3,1)", WasmSoftFloatBinary::Fyl2x, Three, One, 3, 0x3FFFU, UINT64_C(0xCAE00D1CFDEB43CF), 1, 0);
  CheckBinTrans("FYL2X(3,-1)", WasmSoftFloatBinary::Fyl2x, Three, NegOne, 0, 0xBFFFU, UINT64_C(0xCAE00D1CFDEB43D0), 1, 1);
  CheckBinTrans("FYL2X(3,-1)", WasmSoftFloatBinary::Fyl2x, Three, NegOne, 1, 0xBFFFU, UINT64_C(0xCAE00D1CFDEB43D0), 1, 1);
  CheckBinTrans("FYL2X(3,-1)", WasmSoftFloatBinary::Fyl2x, Three, NegOne, 2, 0xBFFFU, UINT64_C(0xCAE00D1CFDEB43CF), 1, 0);
  CheckBinTrans("FYL2X(3,-1)", WasmSoftFloatBinary::Fyl2x, Three, NegOne, 3, 0xBFFFU, UINT64_C(0xCAE00D1CFDEB43CF), 1, 0);
  CheckBinTrans("FYL2X(0.5,1)", WasmSoftFloatBinary::Fyl2x, Half, One, 0, 0xBFFFU, UINT64_C(0x8000000000000000), 1, 1);
  CheckBinTrans("FYL2X(0.5,1)", WasmSoftFloatBinary::Fyl2x, Half, One, 1, 0xBFFFU, UINT64_C(0x8000000000000000), 1, 1);
  CheckBinTrans("FYL2X(0.5,1)", WasmSoftFloatBinary::Fyl2x, Half, One, 2, 0xBFFEU, UINT64_C(0xFFFFFFFFFFFFFFFF), 1, 0);
  CheckBinTrans("FYL2X(0.5,1)", WasmSoftFloatBinary::Fyl2x, Half, One, 3, 0xBFFEU, UINT64_C(0xFFFFFFFFFFFFFFFF), 1, 0);
  CheckBinTrans("FYL2X(0.5,-1)", WasmSoftFloatBinary::Fyl2x, Half, NegOne, 0, 0x3FFFU, UINT64_C(0x8000000000000000), 1, 1);
  CheckBinTrans("FYL2X(0.5,-1)", WasmSoftFloatBinary::Fyl2x, Half, NegOne, 1, 0x3FFEU, UINT64_C(0xFFFFFFFFFFFFFFFF), 1, 0);
  CheckBinTrans("FYL2X(0.5,-1)", WasmSoftFloatBinary::Fyl2x, Half, NegOne, 2, 0x3FFFU, UINT64_C(0x8000000000000000), 1, 1);
  CheckBinTrans("FYL2X(0.5,-1)", WasmSoftFloatBinary::Fyl2x, Half, NegOne, 3, 0x3FFEU, UINT64_C(0xFFFFFFFFFFFFFFFF), 1, 0);
  CheckBinTrans("FYL2X(2,1)", WasmSoftFloatBinary::Fyl2x, Two, One, 0, 0x3FFFU, UINT64_C(0x8000000000000000), 1, 0);
  CheckBinTrans("FYL2X(2,1)", WasmSoftFloatBinary::Fyl2x, Two, One, 2, 0x3FFFU, UINT64_C(0x8000000000000000), 1, 0);
  CheckBinTrans("FYL2X(pden8,1)", WasmSoftFloatBinary::Fyl2x, PseudoDenorm, One, 0, 0xC00CU, UINT64_C(0xFFF8000000000000), 1, 1);
  CheckBinTrans("FYL2X(pden8,1)", WasmSoftFloatBinary::Fyl2x, PseudoDenorm, One, 2, 0xC00CU, UINT64_C(0xFFF7FFFFFFFFFFFF), 1, 0);
  CheckBinTrans("FYL2X(minN,1)", WasmSoftFloatBinary::Fyl2x, MinNorm, One, 0, 0xC00CU, UINT64_C(0xFFF8000000000000), 1, 1);
  CheckBinTrans("FYL2X(minN,1)", WasmSoftFloatBinary::Fyl2x, MinNorm, One, 3, 0xC00CU, UINT64_C(0xFFF7FFFFFFFFFFFF), 1, 0);
  CheckBinTrans("FYL2X(1,1)", WasmSoftFloatBinary::Fyl2x, One, One, 0, 0x0000U, 0U, 0, 0);

  // FYL2XP1 (RC=0..3 + C1).
  CheckBinTrans("FYL2XP1(0.25,1)", WasmSoftFloatBinary::Fyl2xp1, Quarter, One, 0, 0x3FFDU, UINT64_C(0xA4D3C25E68DC57F2), 1, 0);
  CheckBinTrans("FYL2XP1(0.25,1)", WasmSoftFloatBinary::Fyl2xp1, Quarter, One, 2, 0x3FFDU, UINT64_C(0xA4D3C25E68DC57F3), 1, 1);
  CheckBinTrans("FYL2XP1(-0.25,1)", WasmSoftFloatBinary::Fyl2xp1, NegQuarter, One, 0, 0xBFFDU, UINT64_C(0xD47FCB8C0852F0C1), 1, 1);
  CheckBinTrans("FYL2XP1(-0.25,1)", WasmSoftFloatBinary::Fyl2xp1, NegQuarter, One, 1, 0xBFFDU, UINT64_C(0xD47FCB8C0852F0C1), 1, 1);
  CheckBinTrans("FYL2XP1(-0.25,1)", WasmSoftFloatBinary::Fyl2xp1, NegQuarter, One, 2, 0xBFFDU, UINT64_C(0xD47FCB8C0852F0C0), 1, 0);
  CheckBinTrans("FYL2XP1(-0.25,1)", WasmSoftFloatBinary::Fyl2xp1, NegQuarter, One, 3, 0xBFFDU, UINT64_C(0xD47FCB8C0852F0C0), 1, 0);
  CheckBinTrans("FYL2XP1(pden8,1)", WasmSoftFloatBinary::Fyl2xp1, PseudoDenorm, One, 0, 0x0001U, UINT64_C(0xB8AA3B295C17F0BC), 1, 1);
  CheckBinTrans("FYL2XP1(pden8,1)", WasmSoftFloatBinary::Fyl2xp1, PseudoDenorm, One, 1, 0x0001U, UINT64_C(0xB8AA3B295C17F0BB), 1, 0);
  CheckBinTrans("FYL2XP1(den1,1)", WasmSoftFloatBinary::Fyl2xp1, Denorm, One, 0, 0x0000U, 1U, 1, 0);
  CheckBinTrans("FYL2XP1(den1,1)", WasmSoftFloatBinary::Fyl2xp1, Denorm, One, 2, 0x0000U, 2U, 1, 1);

  // F2XM1 (RC=0..3 + C1).
  CheckUnaryTrans("F2XM1(0.5)", WasmSoftFloatUnaryOperation::F2XM1, Half, 0, 0x3FFDU, UINT64_C(0xD413CCCFE7799211), 1, 0);
  CheckUnaryTrans("F2XM1(0.5)", WasmSoftFloatUnaryOperation::F2XM1, Half, 2, 0x3FFDU, UINT64_C(0xD413CCCFE7799212), 1, 1);
  CheckUnaryTrans("F2XM1(-0.5)", WasmSoftFloatUnaryOperation::F2XM1, NegHalf, 0, 0xBFFDU, UINT64_C(0x95F619980C4336F7), 1, 0);
  CheckUnaryTrans("F2XM1(-0.5)", WasmSoftFloatUnaryOperation::F2XM1, NegHalf, 1, 0xBFFDU, UINT64_C(0x95F619980C4336F8), 1, 1);
  CheckUnaryTrans("F2XM1(pden8)", WasmSoftFloatUnaryOperation::F2XM1, PseudoDenorm, 0, 0x0000U, UINT64_C(0x58B90BFBE8E7BCD6), 1, 1);
  CheckUnaryTrans("F2XM1(pden8)", WasmSoftFloatUnaryOperation::F2XM1, PseudoDenorm, 1, 0x0000U, UINT64_C(0x58B90BFBE8E7BCD5), 1, 0);
  CheckUnaryTrans("F2XM1(den1)", WasmSoftFloatUnaryOperation::F2XM1, Denorm, 0, 0x0000U, 1U, 1, 1);
  CheckUnaryTrans("F2XM1(den1)", WasmSoftFloatUnaryOperation::F2XM1, Denorm, 1, 0x0000U, 0U, 1, 0);
  CheckUnaryTrans("F2XM1(0)", WasmSoftFloatUnaryOperation::F2XM1, Zero, 0, 0x0000U, 0U, 0, 0);

  // FSIN, FCOS, FPTAN, FSINCOS (RC=0..3 + C1; FSINCOS sets C1 from cos).
  CheckUnaryTrans("FSIN(0.5)", WasmSoftFloatUnaryOperation::Sin, Half, 0, 0x3FFDU, UINT64_C(0xF57743A2582F7F44), 1, 1);
  CheckUnaryTrans("FSIN(0.5)", WasmSoftFloatUnaryOperation::Sin, Half, 1, 0x3FFDU, UINT64_C(0xF57743A2582F7F43), 1, 0);
  CheckUnaryTrans("FSIN(-0.5)", WasmSoftFloatUnaryOperation::Sin, NegHalf, 1, 0xBFFDU, UINT64_C(0xF57743A2582F7F44), 1, 1);
  CheckUnaryTrans("FSIN(-0.5)", WasmSoftFloatUnaryOperation::Sin, NegHalf, 2, 0xBFFDU, UINT64_C(0xF57743A2582F7F43), 1, 0);
  CheckUnaryTrans("FCOS(0.5)", WasmSoftFloatUnaryOperation::Cos, Half, 0, 0x3FFEU, UINT64_C(0xE0A94032DBEA7CEE), 1, 1);
  CheckUnaryTrans("FCOS(0.5)", WasmSoftFloatUnaryOperation::Cos, Half, 1, 0x3FFEU, UINT64_C(0xE0A94032DBEA7CED), 1, 0);
  CheckUnaryTrans("FPTAN(-0.5)", WasmSoftFloatUnaryOperation::Tan, NegHalf, 1, 0xBFFEU, UINT64_C(0x8BDA7ADF9A3A5219), 1, 1);
  CheckUnaryTrans("FPTAN(-0.5)", WasmSoftFloatUnaryOperation::Tan, NegHalf, 2, 0xBFFEU, UINT64_C(0x8BDA7ADF9A3A5218), 1, 0);
  CheckSinCosC1("(-0.5)", NegHalf, 0, 0x3FFEU, UINT64_C(0xE0A94032DBEA7CEE), 1);
  CheckSinCosC1("(-0.5)", NegHalf, 1, 0x3FFEU, UINT64_C(0xE0A94032DBEA7CED), 0);
  CheckSinCosC1("(-0.5)", NegHalf, 2, 0x3FFEU, UINT64_C(0xE0A94032DBEA7CEE), 1);
  CheckSinCosC1("(-0.5)", NegHalf, 3, 0x3FFEU, UINT64_C(0xE0A94032DBEA7CED), 0);
  CheckSinCosC1("(0.0)", Zero, 0, 0x3FFFU, UINT64_C(0x8000000000000000), 0);
  CHECK(Failures == 0);
}

void TestX87FldFromFloat32And64() {
  using FEXCore::CPU::WasmSoftFloatConversion;
  using FEXCore::CPU::WasmSoftFloatVector;
  using namespace FEXCore::X86State;

  auto UnpackSig = [](WasmSoftFloatVector V) -> uint64_t {
    return uint64_t {V[0]} | (uint64_t {V[1]} << 32);
  };
  auto UnpackSe = [](WasmSoftFloatVector V) -> uint16_t {
    return static_cast<uint16_t>(V[2]);
  };
  struct FldFrameSnapshot {
    struct {
      uint8_t flags[sizeof(FEXCore::Core::CPUState::flags)] {};
    } State;
  };
  struct FldResult {
    WasmSoftFloatVector Out;
    FldFrameSnapshot Frame;
  };
  auto CaptureFlags = [](const FEXCore::Core::CpuStateFrame& Frame) -> FldFrameSnapshot {
    FldFrameSnapshot Res {};
    for (size_t i = 0; i < sizeof(FEXCore::Core::CPUState::flags); ++i) {
      Res.State.flags[i] = Frame.State.flags[i];
    }
    return Res;
  };
  auto RunFld32 = [&](uint16_t FCW, uint32_t Bits, WasmSoftFloatConversion Op) -> FldResult {
    FEXCore::Core::InternalThreadState Thread {};
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.Thread = &Thread;
    Frame.State.FCW = FCW;
    Frame.State.flags[X87FLAG_C1_LOC] = 1; // stale C1=1
    const auto Input = std::bit_cast<WasmSoftFloatVector>(std::array<uint32_t, 4> {Bits, 0U, 0U, 0U});
    const WasmSoftFloatVector Out = WafexSoftFloatConvert(&Frame, static_cast<uint32_t>(Op), Input);
    return {Out, CaptureFlags(Frame)};
  };
  auto RunFld64 = [&](uint16_t FCW, uint64_t Bits, WasmSoftFloatConversion Op) -> FldResult {
    FEXCore::Core::InternalThreadState Thread {};
    FEXCore::Core::CpuStateFrame Frame {};
    Frame.Thread = &Thread;
    Frame.State.FCW = FCW;
    Frame.State.flags[X87FLAG_C1_LOC] = 1; // stale C1=1
    const auto Input = std::bit_cast<WasmSoftFloatVector>(
      std::array<uint32_t, 4> {static_cast<uint32_t>(Bits), static_cast<uint32_t>(Bits >> 32), 0U, 0U});
    const WasmSoftFloatVector Out = WafexSoftFloatConvert(&Frame, static_cast<uint32_t>(Op), Input);
    return {Out, CaptureFlags(Frame)};
  };

  constexpr uint64_t IntBit = UINT64_C(0x8000000000000000);
  constexpr uint64_t QNaNBit = UINT64_C(0x4000000000000000);

  // FLDFromFloat32: normal, negative, +-0, +-Inf, qNaN.
  {
    auto [Out, F] = RunFld32(0x037FU, 0x3F800000U, WasmSoftFloatConversion::FLDFromFloat32);
    CHECK(UnpackSig(Out) == IntBit && UnpackSe(Out) == 0x3FFFU);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 &&
          F.State.flags[X87FLAG_IE_LOC] == 0 && F.State.flags[X87FLAG_ES_LOC] == 0 && F.State.flags[X87FLAG_B_LOC] == 0);
  }
  {
    auto [Out, F] = RunFld32(0x037FU, 0xC0200000U, WasmSoftFloatConversion::FLDFromFloat32); // -2.5f
    CHECK(UnpackSig(Out) == UINT64_C(0xA000000000000000) && UnpackSe(Out) == 0xC000U);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 0);
  }
  for (auto [Bits, ExpSe] : std::array<std::pair<uint32_t, uint16_t>, 2> {{{0x00000000U, 0x0000U}, {0x80000000U, 0x8000U}}}) {
    auto [Out, F] = RunFld32(0x037FU, Bits, WasmSoftFloatConversion::FLDFromFloat32);
    CHECK(UnpackSig(Out) == 0U && UnpackSe(Out) == ExpSe);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 0);
  }
  for (auto [Bits, ExpSe] : std::array<std::pair<uint32_t, uint16_t>, 2> {{{0x7F800000U, 0x7FFFU}, {0xFF800000U, 0xFFFFU}}}) {
    auto [Out, F] = RunFld32(0x037FU, Bits, WasmSoftFloatConversion::FLDFromFloat32);
    CHECK(UnpackSig(Out) == IntBit && UnpackSe(Out) == ExpSe);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 0);
  }
  {
    auto [Out, F] = RunFld32(0x037FU, 0x7FC00001U, WasmSoftFloatConversion::FLDFromFloat32);
    CHECK(UnpackSe(Out) == 0x7FFFU && (UnpackSig(Out) & QNaNBit) != 0);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 0);
  }
  // FLDFromFloat32: denormal (masked DM=1 & unmasked DM=0) and sNaN (masked IM=1 & unmasked IM=0).
  for (auto [FCW, ExpES] : std::array<std::pair<uint16_t, uint8_t>, 2> {{{0x037FU, 0U}, {0x037DU, 1U}}}) {
    auto [Out, F] = RunFld32(FCW, 0x00400000U, WasmSoftFloatConversion::FLDFromFloat32);
    CHECK(UnpackSig(Out) == IntBit && UnpackSe(Out) == 0x3F80U);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 1 && F.State.flags[X87FLAG_IE_LOC] == 0 &&
          F.State.flags[X87FLAG_ES_LOC] == ExpES && F.State.flags[X87FLAG_B_LOC] == ExpES);
  }
  for (auto [FCW, ExpES] : std::array<std::pair<uint16_t, uint8_t>, 2> {{{0x037FU, 0U}, {0x037EU, 1U}}}) {
    auto [Out, F] = RunFld32(FCW, 0x7F800001U, WasmSoftFloatConversion::FLDFromFloat32);
    CHECK(UnpackSe(Out) == 0x7FFFU && (UnpackSig(Out) & QNaNBit) != 0);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 1 && F.State.flags[X87FLAG_DE_LOC] == 0 &&
          F.State.flags[X87FLAG_ES_LOC] == ExpES && F.State.flags[X87FLAG_B_LOC] == ExpES);
  }
  // Generic FromFloat32 must preserve stale C1=1.
  {
    auto [Out, F] = RunFld32(0x037FU, 0x3F800000U, WasmSoftFloatConversion::FromFloat32);
    CHECK(UnpackSig(Out) == IntBit && UnpackSe(Out) == 0x3FFFU);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 1);
  }

  // FLDFromFloat64: normal, negative, +-0, +-Inf, qNaN.
  {
    auto [Out, F] = RunFld64(0x037FU, UINT64_C(0x3FF0000000000000), WasmSoftFloatConversion::FLDFromFloat64);
    CHECK(UnpackSig(Out) == IntBit && UnpackSe(Out) == 0x3FFFU);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 &&
          F.State.flags[X87FLAG_IE_LOC] == 0 && F.State.flags[X87FLAG_ES_LOC] == 0 && F.State.flags[X87FLAG_B_LOC] == 0);
  }
  {
    auto [Out, F] = RunFld64(0x037FU, UINT64_C(0xC004000000000000), WasmSoftFloatConversion::FLDFromFloat64); // -2.5
    CHECK(UnpackSig(Out) == UINT64_C(0xA000000000000000) && UnpackSe(Out) == 0xC000U);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 0);
  }
  for (auto [Bits, ExpSe] : std::array<std::pair<uint64_t, uint16_t>, 2> {
         {{UINT64_C(0x0000000000000000), 0x0000U}, {UINT64_C(0x8000000000000000), 0x8000U}}}) {
    auto [Out, F] = RunFld64(0x037FU, Bits, WasmSoftFloatConversion::FLDFromFloat64);
    CHECK(UnpackSig(Out) == 0U && UnpackSe(Out) == ExpSe);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 0);
  }
  for (auto [Bits, ExpSe] : std::array<std::pair<uint64_t, uint16_t>, 2> {
         {{UINT64_C(0x7FF0000000000000), 0x7FFFU}, {UINT64_C(0xFFF0000000000000), 0xFFFFU}}}) {
    auto [Out, F] = RunFld64(0x037FU, Bits, WasmSoftFloatConversion::FLDFromFloat64);
    CHECK(UnpackSig(Out) == IntBit && UnpackSe(Out) == ExpSe);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 0);
  }
  {
    auto [Out, F] = RunFld64(0x037FU, UINT64_C(0x7FF8000000000001), WasmSoftFloatConversion::FLDFromFloat64);
    CHECK(UnpackSe(Out) == 0x7FFFU && (UnpackSig(Out) & QNaNBit) != 0);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 0);
  }
  // FLDFromFloat64: denormal (masked DM=1 & unmasked DM=0) and sNaN (masked IM=1 & unmasked IM=0).
  for (auto [FCW, ExpES] : std::array<std::pair<uint16_t, uint8_t>, 2> {{{0x037FU, 0U}, {0x037DU, 1U}}}) {
    auto [Out, F] = RunFld64(FCW, UINT64_C(0x0008000000000000), WasmSoftFloatConversion::FLDFromFloat64);
    CHECK(UnpackSig(Out) == IntBit && UnpackSe(Out) == 0x3C00U);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_DE_LOC] == 1 && F.State.flags[X87FLAG_IE_LOC] == 0 &&
          F.State.flags[X87FLAG_ES_LOC] == ExpES && F.State.flags[X87FLAG_B_LOC] == ExpES);
  }
  for (auto [FCW, ExpES] : std::array<std::pair<uint16_t, uint8_t>, 2> {{{0x037FU, 0U}, {0x037EU, 1U}}}) {
    auto [Out, F] = RunFld64(FCW, UINT64_C(0x7FF0000000000001), WasmSoftFloatConversion::FLDFromFloat64);
    CHECK(UnpackSe(Out) == 0x7FFFU && (UnpackSig(Out) & QNaNBit) != 0);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 0 && F.State.flags[X87FLAG_IE_LOC] == 1 && F.State.flags[X87FLAG_DE_LOC] == 0 &&
          F.State.flags[X87FLAG_ES_LOC] == ExpES && F.State.flags[X87FLAG_B_LOC] == ExpES);
  }
  // Generic FromFloat64 must preserve stale C1=1.
  {
    auto [Out, F] = RunFld64(0x037FU, UINT64_C(0x3FF0000000000000), WasmSoftFloatConversion::FromFloat64);
    CHECK(UnpackSig(Out) == IntBit && UnpackSe(Out) == 0x3FFFU);
    CHECK(F.State.flags[X87FLAG_C1_LOC] == 1);
  }
}

int main() {
  TestSSEFloat32BeforeRoundingFTZ();
  TestSSEFMA32BeforeRoundingFTZ();
  TestSSEFMAUnmaskedExactInexactPE();
  TestSSEFloatUnmaskedExactInexactPEAndDEPrecedence();
  TestX87TrigUnmaskedExceptions();
  TestX87BinaryUnmaskedExceptions();
  TestX87Fyl2xp1SmallInputs();
  TestX87Pc24FaddFsubTwoSum();
  TestX87SpecialValueFlagsAndPrecedence();
  TestX87RoundingModesAndC1();
  TestX87FldFromFloat32And64();
  std::printf("PASS [Z3_W321_SCALAR_FP_HELPERS_PROD] checks=%u\n", g_checks);
  return 0;
}
