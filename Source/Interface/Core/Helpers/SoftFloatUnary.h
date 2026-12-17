// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SoftFloat.h"

#include <cstdint>

namespace FEXCore::CPU {
enum class WasmSoftFloatUnaryOperation : uint32_t {
  Sqrt = 0,
  Round = 1,
  XtractExponent = 2,
  XtractSignificand = 3,
  F2XM1 = 4,
  Sin = 5,
  Cos = 6,
  Tan = 7,
  BCDLoad = 8,
  BCDStore = 9,
  ReducedSin = 10,
  ReducedCos,
  ReducedTan,
  ReducedF2XM1,
  ReducedSinCos,
  XtractStack,
  ExamineStack,
  ExamineReducedStack,
  WaitStack,
  IntegerStore,
  RemainderStack,
  RemainderNearestStack,
  SqrtStack,
  BinaryStack,
  TrigStack,
};
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmSoftFloatVector
WafexSoftFloatUnary(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation, FEXCore::CPU::WasmSoftFloatVector Value);
