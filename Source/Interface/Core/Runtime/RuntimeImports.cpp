// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/RuntimeImports.h"

namespace FEXCore::CPU {
void AddWasmRuntimeImports(BatchModuleCodeManager::Config& Config) {
  using CodeEmitter::ValType;
  Config.FunctionImports.reserve(Config.FunctionImports.size() + 30);
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexResolveTailTarget"},
                                    {{ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexFastSyscall"},
                                    {{ValType::I64}, {ValType::I32}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexRawSyscall0"},
                                    {{ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexRawSyscall3"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back(
    {CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexRawSyscallFlags"},
     {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexValidateCodeBytes"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I32}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexMemoryLoad"},
                                    {{ValType::I64, ValType::I64, ValType::I32}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexMemoryStore"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I32}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexMemoryLoadVector"},
                                    {{ValType::I64, ValType::I64, ValType::I32}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexMemoryStoreVector"},
                                    {{ValType::I64, ValType::V128, ValType::I64, ValType::I32}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexMemoryAtomic"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I32, ValType::I32}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexMemoryCAS128"},
                                    {{ValType::I64, ValType::V128, ValType::V128, ValType::I64}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexMemoryBulkSet"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I32, ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexMemoryBulkCopy"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I32, ValType::I64}, {ValType::I64}}});
  for (const char* Name : {"WafexSSEFloat32", "WafexSSEFloat64"}) {
    Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {Name},
                                      {{ValType::I64, ValType::I32, ValType::I64, ValType::I64}, {ValType::V128}}});
  }
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexSSEHalfConvert"},
                                    {{ValType::I64, ValType::I32, ValType::I32, ValType::I64}, {ValType::V128}}});
  for (const char* Name : {"WafexSSEFMA32", "WafexSSEFMA64"}) {
    Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {Name},
                                      {{ValType::I64, ValType::I32, ValType::I64, ValType::I64, ValType::I64}, {ValType::V128}}});
  }
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexThunk"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexCPUID"},
                                    {{ValType::I64, ValType::I64, ValType::I64}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexXGetBV"},
                                    {{ValType::I64, ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexCycleCounter"},
                                    {{ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexProcessorID"},
                                    {{ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexLoadSegmentDescriptor"},
                                    {{ValType::I64, ValType::I64, ValType::I32}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexTelemetrySetValue"},
                                    {{ValType::I64, ValType::I64, ValType::I32}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexRandom"},
                                    {{ValType::I64, ValType::I64}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexInvalidateCode"},
                                    {{ValType::I64, ValType::I64}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexSoftFloatBinary"},
                                    {{ValType::I64, ValType::I32, ValType::V128, ValType::V128}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexSoftFloatConvert"},
                                    {{ValType::I64, ValType::I32, ValType::V128}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexSoftFloatFromInteger"},
                                    {{ValType::I64, ValType::I32, ValType::I64}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexSoftFloatToInteger"},
                                    {{ValType::I64, ValType::I32, ValType::I32, ValType::V128}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexSoftFloatUnary"},
                                    {{ValType::I64, ValType::I32, ValType::V128}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"WafexSoftFloatCompare"},
                                    {{ValType::I64, ValType::I32, ValType::V128, ValType::V128}, {ValType::I64}}});
}
} // namespace FEXCore::CPU
