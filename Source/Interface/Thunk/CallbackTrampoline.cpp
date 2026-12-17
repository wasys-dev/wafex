// SPDX-License-Identifier: MIT
#include "Interface/Thunk/CallbackTrampoline.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace FEXCore::CPU {
namespace {
  constexpr size_t MaxCallbackParameters = 256;
  constexpr uint64_t MaxMemory64Pages = uint64_t{1} << 48;

  bool AppendWasmType(CallbackValueType Type, fextl::vector<CodeEmitter::ValType>& Values) {
    switch (Type) {
    case CallbackValueType::I32: Values.push_back(CodeEmitter::ValType::I32); return true;
    case CallbackValueType::I64: Values.push_back(CodeEmitter::ValType::I64); return true;
    case CallbackValueType::F32: Values.push_back(CodeEmitter::ValType::F32); return true;
    case CallbackValueType::F64: Values.push_back(CodeEmitter::ValType::F64); return true;
    case CallbackValueType::Void: return false;
    }
    return false;
  }

  bool AppendWasmResult(CallbackValueType Type, fextl::vector<CodeEmitter::ValType>& Results) {
    if (Type == CallbackValueType::Void) {
      return true;
    }
    return AppendWasmType(Type, Results);
  }
} // namespace

std::optional<fextl::vector<uint8_t>> BuildCallbackTrampoline(const CallbackSignature& Signature, uintptr_t Context,
                                                              uint64_t MaximumMemoryPages) {
  static_assert(sizeof(uintptr_t) <= sizeof(uint64_t), "callback context and table slot must fit the Wasm i64 ABI");
  if (Context == 0 || Signature.Packer == 0 || MaximumMemoryPages == 0 || MaximumMemoryPages > MaxMemory64Pages ||
      Signature.Parameters.size() > MaxCallbackParameters) {
    return std::nullopt;
  }

  fextl::vector<CodeEmitter::ValType> CallbackParameters;
  CallbackParameters.reserve(Signature.Parameters.size());
  for (CallbackValueType Type : Signature.Parameters) {
    if (!AppendWasmType(Type, CallbackParameters)) {
      return std::nullopt;
    }
  }

  fextl::vector<CodeEmitter::ValType> Results;
  Results.reserve(1);
  if (!AppendWasmResult(Signature.Result, Results)) {
    return std::nullopt;
  }

  fextl::vector<CodeEmitter::ValType> HelperParameters;
  HelperParameters.reserve(CallbackParameters.size() + 1);
  HelperParameters.push_back(CodeEmitter::ValType::I64); // Explicit callback context.
  for (CodeEmitter::ValType Type : CallbackParameters) {
    HelperParameters.push_back(Type);
  }

  CodeEmitter::FunctionType CallbackType {CallbackParameters, Results};
  CodeEmitter::FunctionType HelperType {HelperParameters, Results};
  CodeEmitter::ModuleBuilder Builder {CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I64}};
  if (!Builder.ImportSharedMemory64("env", "memory", 0, MaximumMemoryPages) ||
      !Builder.TryImportTable("env", "__indirect_function_table", 0) ||
      !Builder.SetDylinkInfo(CodeEmitter::DylinkInfo {0, 0, 0, 0})) {
    return std::nullopt;
  }
  Builder.SetTailDispatchV1();

  const uint32_t HelperTypeIndex = Builder.GetOrAddType(HelperType);
  const uint32_t CallbackTypeIndex = Builder.GetOrAddType(CallbackType);
  const uint32_t FunctionIndex = Builder.AddFunction(CallbackTypeIndex);
  if (!Builder.ExportFunction(FunctionIndex, CodeEmitter::WasmName {"b0"})) {
    return std::nullopt;
  }

  CodeEmitter::FunctionEmitter Function {CallbackParameters};
  Function.I64Const(std::bit_cast<int64_t>(static_cast<uint64_t>(Context)));
  for (uint32_t Parameter = 0; Parameter < CallbackParameters.size(); ++Parameter) {
    Function.LocalGet(Parameter);
  }
  Function.I64Const(std::bit_cast<int64_t>(static_cast<uint64_t>(Signature.Packer)));
  Function.ReturnCallIndirect(HelperTypeIndex, 0);

  const CodeEmitter::WasmFunctionBody Body = Function.Finish();
  if (Body.Data == nullptr || Body.Size == 0 || !Builder.SetCodeBody(FunctionIndex, Body)) {
    return std::nullopt;
  }

  fextl::vector<uint8_t> ModuleBytes = Builder.Finalize();
  if (ModuleBytes.empty()) {
    return std::nullopt;
  }
  return ModuleBytes;
}
} // namespace FEXCore::CPU
