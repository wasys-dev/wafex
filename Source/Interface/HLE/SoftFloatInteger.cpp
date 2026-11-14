// SPDX-License-Identifier: MIT
#include "FEXWasm/SoftFloatInteger.h"

#include "Interface/Core/Interpreter/Fallbacks/F80Fallbacks.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <cstdint>
#include <cstring>

namespace {
FEXWasmSoftFloatIntegerVector ToWasmVector(FEXCore::VectorRegType Value) {
  FEXWasmSoftFloatIntegerVector Result {};
  std::memcpy(&Result, &Value, sizeof(Result));
  // ext80 occupies only 80 bits of the source vector; its remaining 48 bits
  // are ABI padding and must not leak uninitialized data across the Wasm call.
  Result[2] &= 0xffff;
  Result[3] = 0;
  return Result;
}

FEXCore::VectorRegType FromWasmVector(FEXWasmSoftFloatIntegerVector Value) {
  FEXCore::VectorRegType Result {};
  std::memcpy(&Result, &Value, sizeof(Result));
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

extern "C" FEX_DEFAULT_VISIBILITY FEXWasmSoftFloatIntegerVector FEXWasmSoftFloatFromInteger(FEXCore::Core::CpuStateFrame* Frame,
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

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmSoftFloatToInteger(FEXCore::Core::CpuStateFrame* Frame, uint32_t Width, uint32_t Truncate,
                                                                     FEXWasmSoftFloatIntegerVector Value) {
  ValidateFrame(Frame, "Wasm x87 float-to-integer bridge");
  if (Truncate > 1) {
    ERROR_AND_DIE_FMT("Wasm x87 float-to-integer bridge received invalid truncate value {}", Truncate);
  }

  const FEXCore::VectorRegType Source = FromWasmVector(Value);
  const uint16_t ControlWord = Frame->State.FCW;
  switch (Width) {
  case 16: {
    FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
    FEXCore::CPU::ScopedSoftFloatState State {ControlWord, Frame};
    const X80SoftFloat Extended {Source};
    int32_t Converted;
    if (Truncate != 0) {
      Converted = extF80_to_i32(&State.State, Extended, softfloat_round_minMag, false);
    } else {
      Converted = Extended.ToI32(&State.State);
    }

    if ((State.State.exceptionFlags & softfloat_flag_invalid) || Converted < INT16_MIN || Converted > INT16_MAX) {
      State.State.exceptionFlags |= softfloat_flag_invalid;
      return static_cast<uint64_t>(static_cast<int64_t>(INT16_MIN));
    }
    return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(Converted)));
  }
  case 32:
    if (Truncate != 0) {
      return static_cast<uint64_t>(FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CVTINT>::handle4t(ControlWord, Source, Frame));
    }
    return static_cast<uint64_t>(FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CVTINT>::handle4(ControlWord, Source, Frame));
  case 64:
    if (Truncate != 0) {
      return static_cast<uint64_t>(FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CVTINT>::handle8t(ControlWord, Source, Frame));
    }
    return static_cast<uint64_t>(FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CVTINT>::handle8(ControlWord, Source, Frame));
  default: ERROR_AND_DIE_FMT("Wasm x87 float-to-integer bridge does not support width {}", Width);
  }
}
