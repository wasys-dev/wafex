// SPDX-License-Identifier: MIT
#include "FEXWasm/RuntimeImports.h"

namespace FEXCore::CPU {
void AddWasmRuntimeImports(BatchModuleCodeManager::Config& Config) {
  using CodeEmitter::ValType;
  Config.FunctionImports.reserve(Config.FunctionImports.size() + 30);
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmResolveTailTarget"},
                                    {{ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmFastSyscall"},
                                    {{ValType::I64}, {ValType::I32}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmRawSyscall0"},
                                    {{ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmRawSyscall3"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back(
    {CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmRawSyscallV2"},
     {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmValidateCodeBytes"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I32}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmMemoryLoad"},
                                    {{ValType::I64, ValType::I64, ValType::I32}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmMemoryStore"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I32}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmMemoryLoadVector"},
                                    {{ValType::I64, ValType::I64, ValType::I32}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmMemoryStoreVector"},
                                    {{ValType::I64, ValType::V128, ValType::I64, ValType::I32}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmMemoryAtomic"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I32, ValType::I32}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmMemoryCAS128"},
                                    {{ValType::I64, ValType::V128, ValType::V128, ValType::I64}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmMemoryBulkSet"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I32, ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmMemoryBulkCopy"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I32, ValType::I64}, {ValType::I64}}});
  for (const char* Name : {"FEXWasmSSEFloat32", "FEXWasmSSEFloat64"}) {
    Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {Name},
                                      {{ValType::I64, ValType::I32, ValType::I64, ValType::I64}, {ValType::V128}}});
  }
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmSSEHalfConvert"},
                                    {{ValType::I64, ValType::I32, ValType::I32, ValType::I64}, {ValType::V128}}});
  for (const char* Name : {"FEXWasmSSEFMA32", "FEXWasmSSEFMA64"}) {
    Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {Name},
                                      {{ValType::I64, ValType::I32, ValType::I64, ValType::I64, ValType::I64}, {ValType::V128}}});
  }
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmThunk"},
                                    {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmCPUID"},
                                    {{ValType::I64, ValType::I64, ValType::I64}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmXGetBV"},
                                    {{ValType::I64, ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmCycleCounter"},
                                    {{ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmProcessorID"},
                                    {{ValType::I64}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmLoadSegmentDescriptor"},
                                    {{ValType::I64, ValType::I64, ValType::I32}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmTelemetrySetValue"},
                                    {{ValType::I64, ValType::I64, ValType::I32}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmRandom"},
                                    {{ValType::I64, ValType::I64}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmInvalidateCode"},
                                    {{ValType::I64, ValType::I64}, {}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmSoftFloatBinary"},
                                    {{ValType::I64, ValType::I32, ValType::V128, ValType::V128}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmSoftFloatConvert"},
                                    {{ValType::I64, ValType::I32, ValType::V128}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmSoftFloatFromInteger"},
                                    {{ValType::I64, ValType::I32, ValType::I64}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmSoftFloatToInteger"},
                                    {{ValType::I64, ValType::I32, ValType::I32, ValType::V128}, {ValType::I64}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmSoftFloatUnary"},
                                    {{ValType::I64, ValType::I32, ValType::V128}, {ValType::V128}}});
  Config.FunctionImports.push_back({CodeEmitter::WasmName {"env"}, CodeEmitter::WasmName {"FEXWasmSoftFloatCompare"},
                                    {{ValType::I64, ValType::I32, ValType::V128, ValType::V128}, {ValType::I64}}});
}
} // namespace FEXCore::CPU
