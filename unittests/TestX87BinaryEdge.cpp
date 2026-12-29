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

  return 0;
}
