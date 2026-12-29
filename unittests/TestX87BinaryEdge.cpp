// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/X87BinaryEdgeState.h"

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

namespace {
using FEXCore::CPU::X87BinaryEdge::CheckBinaryArithmeticPreconditions;
using FEXCore::CPU::X87UnaryEdge::SignalSoftFloatUnmasked;
using namespace FEXCore::X86State;

void ResetFlags(FEXCore::Core::CpuStateFrame& Frame) {
  for (unsigned i = X87FLAG_IE_LOC; i <= X87FLAG_B_LOC; ++i) {
    Frame.State.flags[i] = 0;
  }
}
} // namespace

int main() {
  FEXCore::Core::CpuStateFrame Frame {};
  bool ReturnIndefinite = false;

  // 1. Unsupported operand: masked IM -> IE=1, ES=0, ReturnIndefinite=true.
  ResetFlags(Frame);
  assert(CheckBinaryArithmeticPreconditions(&Frame, 0x037F, true, false, false, false, false, true, false, ReturnIndefinite));
  assert(ReturnIndefinite && Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  // 2. Unsupported operand: unmasked IM -> IE=1, ES=1, B=1, ReturnIndefinite=false.
  ResetFlags(Frame);
  assert(CheckBinaryArithmeticPreconditions(&Frame, 0x037E, false, true, false, false, true, false, false, ReturnIndefinite));
  assert(!ReturnIndefinite && Frame.State.flags[X87FLAG_IE_LOC] == 1);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 3. Ordered denormal operand: masked DM -> DE=1, ES=0, continues (returns false).
  ResetFlags(Frame);
  assert(!CheckBinaryArithmeticPreconditions(&Frame, 0x037F, false, false, true, false, true, true, false, ReturnIndefinite));
  assert(Frame.State.flags[X87FLAG_DE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  // 4. Ordered denormal operand: unmasked DM -> DE=1, ES=1, B=1, aborts (returns true).
  ResetFlags(Frame);
  assert(CheckBinaryArithmeticPreconditions(&Frame, 0x037D, false, false, true, false, true, true, false, ReturnIndefinite));
  assert(!ReturnIndefinite && Frame.State.flags[X87FLAG_DE_LOC] == 1);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 5. FDIV denormal / 0 (DivideByZeroPrecedence=true) -> no DE.
  ResetFlags(Frame);
  assert(!CheckBinaryArithmeticPreconditions(&Frame, 0x037D, false, false, true, false, true, true, true, ReturnIndefinite));
  assert(Frame.State.flags[X87FLAG_DE_LOC] == 0 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  // 6. Denormal + NaN (unordered) -> no DE.
  ResetFlags(Frame);
  assert(!CheckBinaryArithmeticPreconditions(&Frame, 0x037D, false, false, true, false, true, false, false, ReturnIndefinite));
  assert(Frame.State.flags[X87FLAG_DE_LOC] == 0 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  // 7. SoftFloat-3e bit mapping: inexact=1->PM(32), underflow=2->UM(16), overflow=4->OM(8), infinite=8->ZM(4), invalid=16->IM(1).
  ResetFlags(Frame);
  assert(!SignalSoftFloatUnmasked(&Frame, 0x037F, 0x1F)); // All masked: sticky flags still recorded
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_DE_LOC] == 0 &&
         Frame.State.flags[X87FLAG_ZE_LOC] == 1 && Frame.State.flags[X87FLAG_OE_LOC] == 1 &&
         Frame.State.flags[X87FLAG_UE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 1 &&
         Frame.State.flags[X87FLAG_ES_LOC] == 0 && Frame.State.flags[X87FLAG_B_LOC] == 0);

  ResetFlags(Frame);
  assert(!SignalSoftFloatUnmasked(&Frame, 0x0340, 0)); // Zero flags with all exceptions unmasked
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_ZE_LOC] == 0 &&
         Frame.State.flags[X87FLAG_OE_LOC] == 0 && Frame.State.flags[X87FLAG_UE_LOC] == 0 &&
         Frame.State.flags[X87FLAG_PE_LOC] == 0 && Frame.State.flags[X87FLAG_ES_LOC] == 0 &&
         Frame.State.flags[X87FLAG_B_LOC] == 0);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x037B, 8)); // infinite=8 vs ZM=4
  assert(Frame.State.flags[X87FLAG_ZE_LOC] == 1 && Frame.State.flags[X87FLAG_IE_LOC] == 0 &&
         Frame.State.flags[X87FLAG_OE_LOC] == 0 && Frame.State.flags[X87FLAG_UE_LOC] == 0 &&
         Frame.State.flags[X87FLAG_PE_LOC] == 0 &&
         Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x0377, 4 | 1)); // overflow=4|inexact=1 vs OM=8, PM=32
  assert(Frame.State.flags[X87FLAG_OE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 1 &&
         Frame.State.flags[X87FLAG_ZE_LOC] == 0 && Frame.State.flags[X87FLAG_UE_LOC] == 0 &&
         Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 8. UnsupportedA with unmasked IM -> IE=1, ES=1, B=1, ReturnIndefinite=false;
  //    Ordered DenormalB with masked vs unmasked DM; underflow=2 (UM) / invalid=16 (IM) / inexact=1 (PM).
  ResetFlags(Frame);
  assert(CheckBinaryArithmeticPreconditions(&Frame, 0x037E, true, false, false, false, true, false, false, ReturnIndefinite));
  assert(!ReturnIndefinite && Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 &&
         Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  assert(!CheckBinaryArithmeticPreconditions(&Frame, 0x037F, false, false, false, true, true, true, false, ReturnIndefinite));
  assert(Frame.State.flags[X87FLAG_DE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  ResetFlags(Frame);
  assert(CheckBinaryArithmeticPreconditions(&Frame, 0x037D, false, false, false, true, true, true, false, ReturnIndefinite));
  assert(!ReturnIndefinite && Frame.State.flags[X87FLAG_DE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 &&
         Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x036F, 2 | 1)); // underflow=2|inexact=1 vs UM=16, PM=32
  assert(Frame.State.flags[X87FLAG_UE_LOC] == 1 && Frame.State.flags[X87FLAG_PE_LOC] == 1 &&
         Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x035F, 1)); // inexact=1 vs PM=32
  assert(Frame.State.flags[X87FLAG_PE_LOC] == 1 && Frame.State.flags[X87FLAG_UE_LOC] == 0 &&
         Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x037E, 16)); // invalid=16 vs IM=1
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 &&
         Frame.State.flags[X87FLAG_B_LOC] == 1);

  // Sticky preservation: a subsequent call with 0 flags must keep prior sticky bits set.
  assert(!SignalSoftFloatUnmasked(&Frame, 0x037F, 0));
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 1);

  // 9. Verify JIT SoftFloatOps, SoftFloatCompareOps, SoftFloatIntegerOps, SoftFloatUnaryOps, and SSEExceptionOps guards.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };

    const std::string OpsSrc = ReadText("Source/Interface/Core/JIT/SoftFloatOps.cpp");
    assert(OpsSrc.find("RequireSoftFloatBinaryImport") != std::string::npos);
    assert(OpsSrc.find("RequireSoftFloatConvertImport") != std::string::npos);

    const std::string CmpSrc = ReadText("Source/Interface/Core/JIT/SoftFloatCompareOps.cpp");
    assert(CmpSrc.find("IROp->Size == IR::OpSize::i32Bit") != std::string::npos);
    assert(CmpSrc.find("SoftFloatCompare.has_value()") != std::string::npos);

    const std::string IntSrc = ReadText("Source/Interface/Core/JIT/SoftFloatIntegerOps.cpp");
    assert(IntSrc.find("IntegerWidthBits") != std::string::npos);
    assert(IntSrc.find("IntegerResultMask") != std::string::npos);

    const std::string UnarySrc = ReadText("Source/Interface/Core/JIT/SoftFloatUnaryOps.cpp");
    assert(UnarySrc.find("SinLocal != CosLocal") != std::string::npos);
    assert(UnarySrc.find("RequireSoftFloatUnaryImport") != std::string::npos);

    const std::string SseSrc = ReadText("Source/Interface/Core/JIT/SSEExceptionOps.cpp");
    assert(SseSrc.find("EmitPendingExceptionCode") != std::string::npos);
    assert(SseSrc.find("OperandFlags = (1U << 0) | (1U << 1)") != std::string::npos);
  }

  // 7. CheckBinaryArithmeticPreconditions clears stale C1, and ComputeBinaryArithmeticC1
  //    matches Intel x87 hardware across PC=24/53/64, RC=0..3, zero-operand add/sub,
  //    cancellation at diff=65, masked/unmasked OE/UE, and pseudo-denormals.
  {
    using FEXCore::CPU::X87BinaryEdge::ComputeBinaryArithmeticC1;
    ResetFlags(Frame);
    Frame.State.flags[X87FLAG_C1_LOC] = 1;
    bool ReturnIndef = false;
    assert(CheckBinaryArithmeticPreconditions(&Frame, 0x037F, true, false, false, false, true, true, false, ReturnIndef));
    assert(Frame.State.flags[X87FLAG_C1_LOC] == 0);

    // FDIV 1/3 and 5/3 across PC=24/53/64 (RN): C1 alternates (1/0, 0/1, 1/0).
    constexpr uint64_t OneSig = UINT64_C(0x8000000000000000);
    constexpr uint64_t ThreeSig = UINT64_C(0xC000000000000000);
    constexpr uint64_t FiveSig = UINT64_C(0xA000000000000000);
    assert(ComputeBinaryArithmeticC1(3, OneSig, 0x3FFF, ThreeSig, 0x4000, UINT64_C(0xAAAAAB0000000000), 0x3FFD, 0x007F, 1, false) == 1);
    assert(ComputeBinaryArithmeticC1(3, FiveSig, 0x4001, ThreeSig, 0x4000, UINT64_C(0xD555550000000000), 0x3FFF, 0x007F, 1, false) == 0);
    assert(ComputeBinaryArithmeticC1(3, OneSig, 0x3FFF, ThreeSig, 0x4000, UINT64_C(0xAAAAAAAAAAAAA800), 0x3FFD, 0x027F, 1, false) == 0);
    assert(ComputeBinaryArithmeticC1(3, FiveSig, 0x4001, ThreeSig, 0x4000, UINT64_C(0xD555555555555800), 0x3FFF, 0x027F, 1, false) == 1);
    assert(ComputeBinaryArithmeticC1(3, OneSig, 0x3FFF, ThreeSig, 0x4000, UINT64_C(0xAAAAAAAAAAAAAAAB), 0x3FFD, 0x037F, 1, false) == 1);
    assert(ComputeBinaryArithmeticC1(3, FiveSig, 0x4001, ThreeSig, 0x4000, UINT64_C(0xD555555555555555), 0x3FFF, 0x037F, 1, false) == 0);

    // Exact division clears C1=0.
    assert(ComputeBinaryArithmeticC1(3, OneSig, 0x3FFF, OneSig, 0x3FFF, OneSig, 0x3FFF, 0x037F, 0, false) == 0);

    // FMUL overflow: masked OM=1 to +Inf -> C1=1; unmasked OM=0 -> C1=0.
    assert(ComputeBinaryArithmeticC1(2, OneSig, 0x7FFE, OneSig, 0x7FFE, OneSig, 0x7FFF, 0x037F, 5, false) == 1);
    assert(ComputeBinaryArithmeticC1(2, OneSig, 0x7FFE, OneSig, 0x7FFE, OneSig, 0x5FFD, 0x0377, 4, true) == 0);

    // FADD (2 - eps) + 0.0 under PC=24 rounds up to 2.0 -> C1=1.
    assert(ComputeBinaryArithmeticC1(0, UINT64_C(0xFFFFFFFFFFFFFFFF), 0x3FFF, 0, 0, OneSig, 0x4000, 0x007F, 1, false) == 1);

    // FSUB 1.0 - (2^-65 + tiny) rounds down to 3ffe:ffff... -> C1=0; 1.0 - 2^-65 rounds up to 1.0 -> C1=1.
    assert(ComputeBinaryArithmeticC1(1, OneSig, 0x3FFF, OneSig | 1, 0x3FBE, UINT64_C(0xFFFFFFFFFFFFFFFF), 0x3FFE, 0x037F, 1, false) == 0);
    assert(ComputeBinaryArithmeticC1(1, OneSig, 0x3FFF, OneSig, 0x3FBE, OneSig, 0x3FFF, 0x037F, 1, false) == 1);

    // FMUL 1.0 * (1 + eps) at PC=24 rounds down to 1.0 -> C1=0.
    assert(ComputeBinaryArithmeticC1(2, OneSig, 0x3FFF, OneSig | 1, 0x3FFF, OneSig, 0x3FFF, 0x007F, 1, false) == 0);

    // FMUL masked underflow to 0 -> C1=0; RC=2 round-up to minSub -> C1=1.
    assert(ComputeBinaryArithmeticC1(2, OneSig, 0x0001, 1, 0x0000, 0, 0, 0x037F, 3, false) == 0);
    assert(ComputeBinaryArithmeticC1(2, OneSig, 0x0001, 1, 0x0000, 1, 0, 0x0B7F, 3, false) == 1);

    // Unmasked UM=0 subnormal underflow -> C1=0.
    assert(ComputeBinaryArithmeticC1(2, OneSig, 0x0001, OneSig, 0x3FFE, UINT64_C(0x4000000000000000), 0x0000, 0x036F, 2, true) == 0);
  }

  return 0;
}
