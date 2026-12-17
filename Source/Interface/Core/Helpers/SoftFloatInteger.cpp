// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/SoftFloatInteger.h"
#include "X87IntegerEdgeState.h"

#include "Interface/Core/Interpreter/Fallbacks/F80Fallbacks.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <cstdint>
#include <cstring>

namespace {
WafexSoftFloatIntegerVector ToWasmVector(FEXCore::VectorRegType Value) {
  WafexSoftFloatIntegerVector Result {};
  std::memcpy(&Result, &Value, sizeof(Result));
  // ext80 occupies only 80 bits of the source vector; its remaining 48 bits
  // are ABI padding and must not leak uninitialized data across the Wasm call.
  Result[2] &= 0xffff;
  Result[3] = 0;
  return Result;
}

void ValidateFrame(FEXCore::Core::CpuStateFrame* Frame, const char* Operation) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("{} called without a CPU state frame", Operation);
  }
  if (Frame->Thread == nullptr) {
    ERROR_AND_DIE_FMT("{} called without an internal thread state", Operation);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WafexSoftFloatIntegerVector WafexSoftFloatFromInteger(FEXCore::Core::CpuStateFrame* Frame,
                                                                                            uint32_t Width, int64_t Value) {
  ValidateFrame(Frame, "Wasm x87 integer-to-float bridge");

  switch (Width) {
  case 16:
    return ToWasmVector(FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CVTTOINT>::handle2(Frame->State.FCW, static_cast<int16_t>(Value), Frame));
  case 32:
    return ToWasmVector(FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CVTTOINT>::handle4(Frame->State.FCW, static_cast<int32_t>(Value), Frame));
  case 64: {
    // The current interpreter fallback table has no i64 F80CVTToInt entry.
    // The vendored SoftFloat build provides ui64_to_extF80 but not its signed
    // counterpart. Convert the unsigned magnitude exactly, then apply the
    // sign bit. Unsigned subtraction also handles INT64_MIN without overflow.
    FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
    const uint64_t UnsignedValue = static_cast<uint64_t>(Value);
    const uint64_t Magnitude = Value < 0 ? uint64_t {0} - UnsignedValue : UnsignedValue;
    ::extFloat80_t Extended = ui64_to_extF80(Magnitude);
    if (Value < 0) {
      Extended.signExp |= 0x8000;
    }
    const ::X80SoftFloat Converted {Extended};
    return ToWasmVector(static_cast<FEXCore::VectorRegType>(Converted));
  }
  default: ERROR_AND_DIE_FMT("Wasm x87 integer-to-float bridge does not support width {}", Width);
  }
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexSoftFloatToInteger(FEXCore::Core::CpuStateFrame* Frame, uint32_t Width, uint32_t Truncate,
                                                                     WafexSoftFloatIntegerVector Value) {
  ValidateFrame(Frame, "Wasm x87 float-to-integer bridge");
  if (Truncate > 1) {
    ERROR_AND_DIE_FMT("Wasm x87 float-to-integer bridge received invalid truncate value {}", Truncate);
  }

  const uint16_t ControlWord = Frame->State.FCW;
  FEXCore::CPU::X87IntegerStoreSize StoreSize {};
  switch (Width) {
  case 16: StoreSize = FEXCore::CPU::X87IntegerStoreSize::Bits16; break;
  case 32: StoreSize = FEXCore::CPU::X87IntegerStoreSize::Bits32; break;
  case 64: StoreSize = FEXCore::CPU::X87IntegerStoreSize::Bits64; break;
  default: ERROR_AND_DIE_FMT("Wasm x87 float-to-integer bridge does not support width {}", Width);
  }

  FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
  const uint64_t Significand = uint64_t {Value[0]} | (uint64_t {Value[1]} << 32);
  const uint16_t SignExp = static_cast<uint16_t>(Value[2]);
  const auto Result = FEXCore::CPU::EvaluateX87IntegerStore({Significand, SignExp}, StoreSize, ControlWord, Truncate != 0);
  return FEXCore::CPU::X87IntegerEdge::CommitScalarIntegerConversion(Frame, ControlWord, StoreSize, Result);
}
