// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SoftFloat.h"
#include "Interface/Core/Helpers/SoftFloatCompare.h"
#include "Interface/Core/Helpers/SoftFloatInteger.h"
#include "Interface/Core/Helpers/SoftFloatUnary.h"
#include "Interface/Core/Helpers/X87Status.h"
#include "Interface/Context/Context.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/IR/PassManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <bit>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>

namespace FEXCore::CPU::Wasm64::Probe {
struct SoftFloatProbeImports {
  bool Binary {};
  bool Convert {};
  bool Unary {};
  std::optional<uint32_t> BinaryLow;
  std::optional<uint32_t> BinaryHigh;
  std::optional<uint32_t> ConvertLow;
  std::optional<uint32_t> ConvertHigh;
  std::optional<uint32_t> UnaryLow;
  std::optional<uint32_t> UnaryHigh;
};

namespace Detail {
  inline bool ParseUnsigned(std::string_view Text, uint64_t& Value) {
    int Base = 10;
    if (Text.starts_with("0x") || Text.starts_with("0X")) {
      Text.remove_prefix(2);
      Base = 16;
    }
    if (Text.empty()) {
      return false;
    }
    const auto [End, Error] = std::from_chars(Text.data(), Text.data() + Text.size(), Value, Base);
    return Error == std::errc {} && End == Text.data() + Text.size();
  }

  inline bool ParseU32(std::string_view Text, uint32_t& Value) {
    uint64_t Parsed {};
    if (!ParseUnsigned(Text, Parsed) || Parsed > std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    Value = static_cast<uint32_t>(Parsed);
    return true;
  }

  inline void PrintSoftFloatQueryUsage(const char* Program) {
    std::fprintf(stderr,
                 "usage: %s --softfloat-query binary <op-u32> <fcw-u16> <left-lo-u64> <left-hi-u64> <right-lo-u64> <right-hi-u64>\n"
                 "       %s --softfloat-query convert <op-u32> <fcw-u16> <value-lo-u64> <value-hi-u64>\n"
                 "       %s --softfloat-query unary <op-u32> <fcw-u16> <value-lo-u64> <value-hi-u64>\n"
                 "       %s --softfloat-query compare <quiet-0-or-1> <fcw-u16> <left-lo-u64> <left-hi-u64> <right-lo-u64> <right-hi-u64>\n"
                 "       %s --softfloat-query integer <width-u32> <fcw-u16> <value-lo-u64> <value-hi-u64> <truncate-0-or-1>\n",
                 Program, Program, Program, Program, Program);
  }

  static_assert(FEXCore::X86State::X87FLAG_DE_LOC - FEXCore::X86State::X87FLAG_BASE == 1);
  static_assert(FEXCore::X86State::X87FLAG_ZE_LOC - FEXCore::X86State::X87FLAG_BASE == 2);
  static_assert(FEXCore::X86State::X87FLAG_OE_LOC - FEXCore::X86State::X87FLAG_BASE == 3);
  static_assert(FEXCore::X86State::X87FLAG_UE_LOC - FEXCore::X86State::X87FLAG_BASE == 4);
  static_assert(FEXCore::X86State::X87FLAG_PE_LOC - FEXCore::X86State::X87FLAG_BASE == 5);
  static_assert(FEXCore::X86State::X87FLAG_SF_LOC - FEXCore::X86State::X87FLAG_BASE == 6);
  static_assert(FEXCore::X86State::X87FLAG_ES_LOC - FEXCore::X86State::X87FLAG_BASE == 7);
  static_assert(FEXCore::X86State::X87FLAG_B_LOC - FEXCore::X86State::X87FLAG_BASE == 15);
  static_assert(FEXCore::X86State::X87FLAG_C0_LOC - FEXCore::X86State::X87FLAG_BASE == 8);
  static_assert(FEXCore::X86State::X87FLAG_C1_LOC - FEXCore::X86State::X87FLAG_BASE == 9);
  static_assert(FEXCore::X86State::X87FLAG_C2_LOC - FEXCore::X86State::X87FLAG_BASE == 10);
  static_assert(FEXCore::X86State::X87FLAG_C3_LOC - FEXCore::X86State::X87FLAG_BASE == 14);

  inline uint32_t SaveSoftFloatCondition(const FEXCore::Core::CpuStateFrame& Frame, uint32_t CondMask) noexcept {
    using namespace FEXCore::X86State;
    unsigned Cond = 0;
    if ((CondMask & 0x0100u) != 0) Cond |= (Frame.State.flags[X87FLAG_C0_LOC] & 1u) << 8;
    if ((CondMask & 0x0200u) != 0) Cond |= (Frame.State.flags[X87FLAG_C1_LOC] & 1u) << 9;
    if ((CondMask & 0x0400u) != 0) Cond |= (Frame.State.flags[X87FLAG_C2_LOC] & 1u) << 10;
    if ((CondMask & 0x4000u) != 0) Cond |= (Frame.State.flags[X87FLAG_C3_LOC] & 1u) << 14;
    return Cond;
  }

  inline uint32_t SoftFloatConditionMask(bool Binary, bool Unary, uint32_t Operation,
                                         const FEXCore::Core::CpuStateFrame& Frame, uint16_t FCW) noexcept {
    using namespace FEXCore::X86State;
    if (Binary && (Operation == static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatBinary::Fprem) ||
                   Operation == static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatBinary::Fprem1))) {
      const bool UnmaskedIE = Frame.State.flags[X87FLAG_IE_LOC] != 0 && (FCW & 0x0001u) == 0;
      const bool UnmaskedDE = Frame.State.flags[X87FLAG_DE_LOC] != 0 && (FCW & 0x0002u) == 0;
      return (UnmaskedIE || UnmaskedDE) ? 0x0600u : 0x4700u;
    }
    if (Unary) {
      if (Operation == static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatUnaryOperation::Sin) ||
          Operation == static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatUnaryOperation::Cos) ||
          Operation == static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatUnaryOperation::Tan)) {
        return 0x0400u;
      }
      if (Operation == static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatUnaryOperation::Round)) {
        const bool UnmaskedIE = Frame.State.flags[X87FLAG_IE_LOC] != 0 && (FCW & 0x0001u) == 0;
        const bool UnmaskedDE = Frame.State.flags[X87FLAG_DE_LOC] != 0 && (FCW & 0x0002u) == 0;
        return (UnmaskedIE || UnmaskedDE) ? 0u : 0x0200u;
      }
    }
    return 0u;
  }

  inline void PrintSoftFloatResult(const FEXCore::Core::CpuStateFrame& Frame, FEXCore::CPU::WasmSoftFloatVector Result,
                                   uint32_t CondMask = 0) {
    const auto Words = std::bit_cast<std::array<uint64_t, 2>>(Result);
    const uint32_t Invalid = Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] != 0;
    const uint32_t Status = FEXCore::CPU::SaveWasmX87AdditionalStatus(Frame.State.flags);
    const uint32_t Cond = SaveSoftFloatCondition(Frame, CondMask);
    std::printf("{\"lo\":\"0x%016" PRIx64 "\",\"hi\":\"0x%016" PRIx64 "\",\"invalid\":%u,\"x87_status\":%u,\"x87_cond\":%u,\"x87_cond_mask\":%u}\n",
                Words[0], Words[1], Invalid, Status, Cond, CondMask);
  }

  inline void PrintSoftFloatIntegerResult(const FEXCore::Core::CpuStateFrame& Frame, uint64_t Result) {
    const uint32_t Invalid = Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] != 0;
    const uint32_t Status = FEXCore::CPU::SaveWasmX87AdditionalStatus(Frame.State.flags);
    std::printf("{\"value\":\"0x%016" PRIx64 "\",\"invalid\":%u,\"x87_status\":%u}\n",
                Result, Invalid, Status);
  }

  inline void PrintSoftFloatCompareResult(const FEXCore::Core::CpuStateFrame& Frame, uint64_t Result) {
    constexpr uint32_t CompareCondMask = 0x0200u; // C1 is always cleared by F80Cmp.
    const uint32_t Invalid = Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] != 0;
    const uint32_t Status = FEXCore::CPU::SaveWasmX87AdditionalStatus(Frame.State.flags);
    const uint32_t Cond = SaveSoftFloatCondition(Frame, CompareCondMask);
    std::printf("{\"value\":\"0x%016" PRIx64 "\",\"invalid\":%u,\"x87_status\":%u,\"x87_cond\":%u,\"x87_cond_mask\":%u}\n",
                Result, Invalid, Status, Cond, CompareCondMask);
  }
} // namespace Detail

inline int RunSoftFloatQuery(int argc, char** argv) {
  if (argc < 3 || std::string_view {argv[1]} != "--softfloat-query") {
    Detail::PrintSoftFloatQueryUsage(argv[0]);
    return 2;
  }

  const std::string_view Kind {argv[2]};
  const bool Binary = Kind == "binary";
  const bool Convert = Kind == "convert";
  const bool Unary = Kind == "unary";
  const bool Compare = Kind == "compare";
  const bool Integer = Kind == "integer";
  const int ExpectedArgc = (Binary || Compare) ? 9 : Integer ? 8 : 7;
  uint32_t Operation {};
  uint32_t Truncate {};
  uint64_t FCW {};
  uint64_t LeftLow {};
  uint64_t LeftHigh {};
  uint64_t RightLow {};
  uint64_t RightHigh {};
  if ((!Binary && !Convert && !Unary && !Compare && !Integer) || argc != ExpectedArgc || !Detail::ParseU32(argv[3], Operation) ||
      !Detail::ParseUnsigned(argv[4], FCW) || FCW > std::numeric_limits<uint16_t>::max() || !Detail::ParseUnsigned(argv[5], LeftLow) ||
      !Detail::ParseUnsigned(argv[6], LeftHigh) ||
      ((Binary || Compare) && (!Detail::ParseUnsigned(argv[7], RightLow) || !Detail::ParseUnsigned(argv[8], RightHigh))) ||
      (Integer && (!Detail::ParseU32(argv[7], Truncate) || Truncate > 1))) {
    Detail::PrintSoftFloatQueryUsage(argv[0]);
    return 2;
  }

  if ((Binary && Operation > static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatBinary::ReducedFyl2xp1)) ||
      (Convert && Operation > static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatConversion::ToFloat64)) ||
      (Unary && Operation > static_cast<uint32_t>(FEXCore::CPU::WasmSoftFloatUnaryOperation::ReducedSinCos)) ||
      (Compare && Operation > 1) ||
      (Integer && Operation != 16 && Operation != 32 && Operation != 64)) {
    Detail::PrintSoftFloatQueryUsage(argv[0]);
    return 2;
  }

  FEXCore::Core::InternalThreadState Thread {};
  FEXCore::Core::CpuStateFrame Frame {};
  Frame.Thread = &Thread;
  Frame.State.FCW = static_cast<uint16_t>(FCW);

  static_assert(sizeof(FEXCore::CPU::WasmSoftFloatVector) == sizeof(std::array<uint64_t, 2>));
  const std::array<uint64_t, 2> LeftWords {LeftLow, LeftHigh};
  const auto Left = std::bit_cast<FEXCore::CPU::WasmSoftFloatVector>(LeftWords);

  FEXCore::CPU::WasmSoftFloatVector Result {};
  if (Binary) {
    const std::array<uint64_t, 2> RightWords {RightLow, RightHigh};
    const auto Right = std::bit_cast<FEXCore::CPU::WasmSoftFloatVector>(RightWords);
    Result = WafexSoftFloatBinary(&Frame, Operation, Left, Right);
  } else if (Compare) {
    const std::array<uint64_t, 2> RightWords {RightLow, RightHigh};
    const auto Right = std::bit_cast<FEXCore::CPU::WasmSoftFloatVector>(RightWords);
    const uint64_t CompareResult = WafexSoftFloatCompare(&Frame, Operation, Left, Right);
    Detail::PrintSoftFloatCompareResult(Frame, CompareResult);
    return 0;
  } else if (Convert) {
    Result = WafexSoftFloatConvert(&Frame, Operation, Left);
  } else if (Unary) {
    Result = WafexSoftFloatUnary(&Frame, Operation, Left);
  } else {
    const uint64_t IntegerResult =
      WafexSoftFloatToInteger(&Frame, Operation, Truncate, std::bit_cast<WafexSoftFloatIntegerVector>(LeftWords));
    Detail::PrintSoftFloatIntegerResult(Frame, IntegerResult);
    return 0;
  }

  Detail::PrintSoftFloatResult(Frame, Result, Detail::SoftFloatConditionMask(Binary, Unary, Operation, Frame, static_cast<uint16_t>(FCW)));
  return 0;
}

inline std::optional<SoftFloatProbeImports>
ImportSoftFloatProbeScalars(CodeEmitter::ModuleBuilder& Builder, bool Binary, bool Convert, bool Unary = false) {
  using CodeEmitter::FunctionType;
  using CodeEmitter::ValType;

  SoftFloatProbeImports Imports {};
  Imports.Binary = Binary;
  Imports.Convert = Convert;
  Imports.Unary = Unary;
  if (!Binary && !Convert && !Unary) {
    return Imports;
  }
  if (Builder.NumFunctions() != Builder.FunctionImportCount()) {
    std::fprintf(stderr, "soft-float scalar imports must be added before Wasm adapters\n");
    return std::nullopt;
  }

  if (Binary) {
    const FunctionType ScalarBinaryType {
      {ValType::I64, ValType::I32, ValType::I64, ValType::I64, ValType::I64, ValType::I64},
      {ValType::I64},
    };
    const uint32_t TypeIndex = Builder.GetOrAddType(ScalarBinaryType);
    Imports.BinaryLow = Builder.TryImportFunction("env", "WafexSoftFloatBinaryLow", TypeIndex);
    Imports.BinaryHigh = Builder.TryImportFunction("env", "WafexSoftFloatBinaryHigh", TypeIndex);
    if (!Imports.BinaryLow || !Imports.BinaryHigh) {
      std::fprintf(stderr, "failed to import scalar WafexSoftFloatBinary low/high helpers\n");
      return std::nullopt;
    }
  }

  if (Convert) {
    const FunctionType ScalarConvertType {
      {ValType::I64, ValType::I32, ValType::I64, ValType::I64},
      {ValType::I64},
    };
    const uint32_t TypeIndex = Builder.GetOrAddType(ScalarConvertType);
    Imports.ConvertLow = Builder.TryImportFunction("env", "WafexSoftFloatConvertLow", TypeIndex);
    Imports.ConvertHigh = Builder.TryImportFunction("env", "WafexSoftFloatConvertHigh", TypeIndex);
    if (!Imports.ConvertLow || !Imports.ConvertHigh) {
      std::fprintf(stderr, "failed to import scalar WafexSoftFloatConvert low/high helpers\n");
      return std::nullopt;
    }
  }

  if (Unary) {
    const FunctionType ScalarUnaryType {
      {ValType::I64, ValType::I32, ValType::I64, ValType::I64},
      {ValType::I64},
    };
    const uint32_t TypeIndex = Builder.GetOrAddType(ScalarUnaryType);
    Imports.UnaryLow = Builder.TryImportFunction("env", "WafexSoftFloatUnaryLow", TypeIndex);
    Imports.UnaryHigh = Builder.TryImportFunction("env", "WafexSoftFloatUnaryHigh", TypeIndex);
    if (!Imports.UnaryLow || !Imports.UnaryHigh) {
      std::fprintf(stderr, "failed to import scalar WafexSoftFloatUnary low/high helpers\n");
      return std::nullopt;
    }
  }

  return Imports;
}

inline bool DefineSoftFloatProbeAdapters(CodeEmitter::ModuleBuilder& Builder, const SoftFloatProbeImports& ScalarImports,
                                         FEXCore::CPU::WasmSystemImports& Imports) {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::FunctionType;
  using CodeEmitter::ValType;

  if ((ScalarImports.Binary && (!ScalarImports.BinaryLow || !ScalarImports.BinaryHigh)) ||
      (ScalarImports.Convert && (!ScalarImports.ConvertLow || !ScalarImports.ConvertHigh)) ||
      (ScalarImports.Unary && (!ScalarImports.UnaryLow || !ScalarImports.UnaryHigh))) {
    std::fprintf(stderr, "soft-float scalar import set is incomplete\n");
    return false;
  }

  if (ScalarImports.Binary) {
    const FunctionType AdapterType {
      {ValType::I64, ValType::I32, ValType::V128, ValType::V128},
      {ValType::V128},
    };
    const uint32_t AdapterTypeIndex = Builder.GetOrAddType(AdapterType);
    const uint32_t Adapter = Builder.AddFunction(AdapterTypeIndex);
    FunctionEmitter Emitter {{ValType::I64, ValType::I32, ValType::V128, ValType::V128}};
    Emitter.V128Const(std::array<uint8_t, 16> {});

    auto EmitBinaryResultLane = [&](uint32_t ScalarImport, uint8_t ResultLane) {
      Emitter.LocalGet(0);
      Emitter.LocalGet(1);
      Emitter.LocalGet(2);
      if (!Emitter.I64x2ExtractLane(0)) {
        return false;
      }
      Emitter.LocalGet(2);
      if (!Emitter.I64x2ExtractLane(1)) {
        return false;
      }
      Emitter.LocalGet(3);
      if (!Emitter.I64x2ExtractLane(0)) {
        return false;
      }
      Emitter.LocalGet(3);
      if (!Emitter.I64x2ExtractLane(1)) {
        return false;
      }
      Emitter.Call(ScalarImport);
      return Emitter.I64x2ReplaceLane(ResultLane);
    };

    if (!EmitBinaryResultLane(*ScalarImports.BinaryLow, 0) || !EmitBinaryResultLane(*ScalarImports.BinaryHigh, 1)) {
      std::fprintf(stderr, "failed to emit soft-float binary v128 lane adapter\n");
      return false;
    }
    Emitter.Return();
    if (!Builder.SetCodeBody(Adapter, Emitter.Finish())) {
      std::fprintf(stderr, "failed to install soft-float binary adapter body\n");
      return false;
    }
    Imports.SoftFloatBinary = Adapter;
  }

  if (ScalarImports.Convert) {
    const FunctionType AdapterType {
      {ValType::I64, ValType::I32, ValType::V128},
      {ValType::V128},
    };
    const uint32_t AdapterTypeIndex = Builder.GetOrAddType(AdapterType);
    const uint32_t Adapter = Builder.AddFunction(AdapterTypeIndex);
    FunctionEmitter Emitter {{ValType::I64, ValType::I32, ValType::V128}};
    Emitter.V128Const(std::array<uint8_t, 16> {});

    auto EmitConvertResultLane = [&](uint32_t ScalarImport, uint8_t ResultLane) {
      Emitter.LocalGet(0);
      Emitter.LocalGet(1);
      Emitter.LocalGet(2);
      if (!Emitter.I64x2ExtractLane(0)) {
        return false;
      }
      Emitter.LocalGet(2);
      if (!Emitter.I64x2ExtractLane(1)) {
        return false;
      }
      Emitter.Call(ScalarImport);
      return Emitter.I64x2ReplaceLane(ResultLane);
    };

    if (!EmitConvertResultLane(*ScalarImports.ConvertLow, 0) || !EmitConvertResultLane(*ScalarImports.ConvertHigh, 1)) {
      std::fprintf(stderr, "failed to emit soft-float conversion v128 lane adapter\n");
      return false;
    }
    Emitter.Return();
    if (!Builder.SetCodeBody(Adapter, Emitter.Finish())) {
      std::fprintf(stderr, "failed to install soft-float conversion adapter body\n");
      return false;
    }
    Imports.SoftFloatConvert = Adapter;
  }

  if (ScalarImports.Unary) {
    const FunctionType AdapterType {
      {ValType::I64, ValType::I32, ValType::V128},
      {ValType::V128},
    };
    const uint32_t AdapterTypeIndex = Builder.GetOrAddType(AdapterType);
    const uint32_t Adapter = Builder.AddFunction(AdapterTypeIndex);
    FunctionEmitter Emitter {{ValType::I64, ValType::I32, ValType::V128}};
    Emitter.V128Const(std::array<uint8_t, 16> {});

    auto EmitUnaryResultLane = [&](uint32_t ScalarImport, uint8_t ResultLane) {
      Emitter.LocalGet(0);
      Emitter.LocalGet(1);
      Emitter.LocalGet(2);
      if (!Emitter.I64x2ExtractLane(0)) {
        return false;
      }
      Emitter.LocalGet(2);
      if (!Emitter.I64x2ExtractLane(1)) {
        return false;
      }
      Emitter.Call(ScalarImport);
      return Emitter.I64x2ReplaceLane(ResultLane);
    };

    if (!EmitUnaryResultLane(*ScalarImports.UnaryLow, 0) || !EmitUnaryResultLane(*ScalarImports.UnaryHigh, 1)) {
      std::fprintf(stderr, "failed to emit soft-float unary v128 lane adapter\n");
      return false;
    }
    Emitter.Return();
    if (!Builder.SetCodeBody(Adapter, Emitter.Finish())) {
      std::fprintf(stderr, "failed to install soft-float unary adapter body\n");
      return false;
    }
    Imports.SoftFloatUnary = Adapter;
  }

  return true;
}

struct SoftFloatCompareProbeImports {
  bool Compare {};
  std::optional<uint32_t> CompareScalar;
};

inline std::optional<SoftFloatCompareProbeImports> ImportSoftFloatCompareProbeScalars(CodeEmitter::ModuleBuilder& Builder, bool Compare) {
  using CodeEmitter::FunctionType;
  using CodeEmitter::ValType;

  SoftFloatCompareProbeImports Imports {.Compare = Compare};
  if (!Compare) {
    return Imports;
  }
  if (Builder.NumFunctions() != Builder.FunctionImportCount()) {
    std::fprintf(stderr, "soft-float compare imports must be added before Wasm adapters\n");
    return std::nullopt;
  }

  const FunctionType ScalarCompareType {
    {ValType::I64, ValType::I32, ValType::I64, ValType::I64, ValType::I64, ValType::I64},
    {ValType::I64},
  };
  const uint32_t TypeIndex = Builder.GetOrAddType(ScalarCompareType);
  Imports.CompareScalar = Builder.TryImportFunction("env", "WafexSoftFloatCompareScalar", TypeIndex);
  if (!Imports.CompareScalar) {
    std::fprintf(stderr, "failed to import scalar WafexSoftFloatCompareScalar\n");
    return std::nullopt;
  }
  return Imports;
}

inline bool DefineSoftFloatCompareProbeAdapters(CodeEmitter::ModuleBuilder& Builder, const SoftFloatCompareProbeImports& ScalarImports,
                                                FEXCore::CPU::WasmSystemImports& Imports) {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::FunctionType;
  using CodeEmitter::ValType;

  if (!ScalarImports.Compare) {
    return true;
  }
  if (!ScalarImports.CompareScalar) {
    std::fprintf(stderr, "soft-float compare scalar import set is incomplete\n");
    return false;
  }

  const FunctionType AdapterType {
    {ValType::I64, ValType::I32, ValType::V128, ValType::V128},
    {ValType::I64},
  };
  const uint32_t AdapterTypeIndex = Builder.GetOrAddType(AdapterType);
  const uint32_t Adapter = Builder.AddFunction(AdapterTypeIndex);
  FunctionEmitter Emitter {{ValType::I64, ValType::I32, ValType::V128, ValType::V128}};

  Emitter.LocalGet(0);
  Emitter.LocalGet(1);
  Emitter.LocalGet(2);
  if (!Emitter.I64x2ExtractLane(0)) {
    std::fprintf(stderr, "failed to emit soft-float compare left low lane extract\n");
    return false;
  }
  Emitter.LocalGet(2);
  if (!Emitter.I64x2ExtractLane(1)) {
    std::fprintf(stderr, "failed to emit soft-float compare left high lane extract\n");
    return false;
  }
  Emitter.LocalGet(3);
  if (!Emitter.I64x2ExtractLane(0)) {
    std::fprintf(stderr, "failed to emit soft-float compare right low lane extract\n");
    return false;
  }
  Emitter.LocalGet(3);
  if (!Emitter.I64x2ExtractLane(1)) {
    std::fprintf(stderr, "failed to emit soft-float compare right high lane extract\n");
    return false;
  }
  Emitter.Call(*ScalarImports.CompareScalar);
  Emitter.Return();
  if (!Builder.SetCodeBody(Adapter, Emitter.Finish())) {
    std::fprintf(stderr, "failed to install soft-float compare adapter body\n");
    return false;
  }
  Imports.SoftFloatCompare = Adapter;
  return true;
}
} // namespace FEXCore::CPU::Wasm64::Probe
