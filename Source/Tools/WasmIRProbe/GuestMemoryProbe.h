// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/JIT/IRCompiler.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>

namespace FEXCore::CPU::Wasm64::Probe {
struct GuestMemoryProbeImports {
  bool Enabled {};
  std::optional<uint32_t> Load;
  std::optional<uint32_t> Store;
  std::optional<uint32_t> Atomic;
  std::optional<uint32_t> LoadVectorLow;
  std::optional<uint32_t> LoadVectorHigh;
  std::optional<uint32_t> StoreVectorScalar;
  std::optional<uint32_t> CAS128Low;
  std::optional<uint32_t> CAS128High;
};

inline bool NeedsGuestMemoryImports(const FEXCore::IR::IRListView& IR) {
  for (auto [BlockNode, BlockHeader] : IR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : IR.GetCode(BlockNode)) {
      (void)CodeNode;
      switch (Op->Op) {
      case FEXCore::IR::IROps::OP_LOADMEM:
      case FEXCore::IR::IROps::OP_WASMLOADMEM:
      case FEXCore::IR::IROps::OP_STOREMEM:
      case FEXCore::IR::IROps::OP_LOADMEMTSO:
      case FEXCore::IR::IROps::OP_WASMLOADMEMTSO:
      case FEXCore::IR::IROps::OP_STOREMEMTSO:
      case FEXCore::IR::IROps::OP_LOADMEMPAIR:
      case FEXCore::IR::IROps::OP_STOREMEMPAIR:
      case FEXCore::IR::IROps::OP_PUSH:
      case FEXCore::IR::IROps::OP_PUSHTWO:
      case FEXCore::IR::IROps::OP_POP:
      case FEXCore::IR::IROps::OP_POPTWO:
      case FEXCore::IR::IROps::OP_MEMSET:
      case FEXCore::IR::IROps::OP_CACHELINEZERO:
      case FEXCore::IR::IROps::OP_CACHELINECLEAR:
      case FEXCore::IR::IROps::OP_CACHELINECLEAN:
      case FEXCore::IR::IROps::OP_MEMCPY:
      case FEXCore::IR::IROps::OP_WASMREPMEMSET32:
      case FEXCore::IR::IROps::OP_WASMREPMEMCPY32:
      case FEXCore::IR::IROps::OP_CAS:
      case FEXCore::IR::IROps::OP_ATOMICSWAP:
      case FEXCore::IR::IROps::OP_ATOMICFETCHADD:
      case FEXCore::IR::IROps::OP_ATOMICFETCHSUB:
      case FEXCore::IR::IROps::OP_ATOMICFETCHAND:
      case FEXCore::IR::IROps::OP_ATOMICFETCHCLR:
      case FEXCore::IR::IROps::OP_ATOMICFETCHOR:
      case FEXCore::IR::IROps::OP_ATOMICFETCHXOR:
      case FEXCore::IR::IROps::OP_ATOMICFETCHNEG:
      case FEXCore::IR::IROps::OP_CASPAIR:
      case FEXCore::IR::IROps::OP_VLOADVECTORELEMENT:
      case FEXCore::IR::IROps::OP_WASMVLOADVECTORELEMENT:
      case FEXCore::IR::IROps::OP_VSTOREVECTORELEMENT:
      case FEXCore::IR::IROps::OP_VBROADCASTFROMMEM:
      case FEXCore::IR::IROps::OP_WASMVBROADCASTFROMMEM:
      case FEXCore::IR::IROps::OP_VLOADNONTEMPORAL:
      case FEXCore::IR::IROps::OP_WASMVLOADNONTEMPORAL:
      case FEXCore::IR::IROps::OP_VLOADVECTORMASKED:
      case FEXCore::IR::IROps::OP_WASMLOADVECTORMASKED:
      case FEXCore::IR::IROps::OP_VSTOREVECTORMASKED:
      case FEXCore::IR::IROps::OP_VLOADVECTORGATHERMASKED:
      case FEXCore::IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS:
      case FEXCore::IR::IROps::OP_WASMVLOADVECTORGATHERMASKED:
      case FEXCore::IR::IROps::OP_WASMVLOADVECTORGATHERMASKEDQPS:
      case FEXCore::IR::IROps::OP_VSTORENONTEMPORAL:
      case FEXCore::IR::IROps::OP_VSTORENONTEMPORALPAIR: return true;
      default: break;
      }
    }
  }
  return false;
}

inline std::optional<GuestMemoryProbeImports> ImportGuestMemoryProbeScalars(CodeEmitter::ModuleBuilder& Builder, bool Enabled) {
  using CodeEmitter::FunctionType;
  using CodeEmitter::ValType;

  GuestMemoryProbeImports Imports {};
  Imports.Enabled = Enabled;
  if (!Enabled) {
    return Imports;
  }
  if (Builder.NumFunctions() != Builder.FunctionImportCount()) {
    std::fprintf(stderr, "guest-memory scalar imports must be added before Wasm adapters\n");
    return std::nullopt;
  }

  const FunctionType LoadType {{ValType::I64, ValType::I64, ValType::I32}, {ValType::I64}};
  const uint32_t LoadTypeIndex = Builder.GetOrAddType(LoadType);
  Imports.Load = Builder.TryImportFunction("env", "FEXWasmMemoryLoad", LoadTypeIndex);
  Imports.LoadVectorLow = Builder.TryImportFunction("env", "FEXWasmMemoryLoadVectorLow", LoadTypeIndex);
  Imports.LoadVectorHigh = Builder.TryImportFunction("env", "FEXWasmMemoryLoadVectorHigh", LoadTypeIndex);

  const FunctionType StoreType {{ValType::I64, ValType::I64, ValType::I64, ValType::I32}, {}};
  const uint32_t StoreTypeIndex = Builder.GetOrAddType(StoreType);
  Imports.Store = Builder.TryImportFunction("env", "FEXWasmMemoryStore", StoreTypeIndex);

  const FunctionType StoreVectorType {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I32}, {}};
  const uint32_t StoreVectorTypeIndex = Builder.GetOrAddType(StoreVectorType);
  Imports.StoreVectorScalar = Builder.TryImportFunction("env", "FEXWasmMemoryStoreVectorScalar", StoreVectorTypeIndex);

  const FunctionType AtomicType {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I32, ValType::I32}, {ValType::I64}};
  const uint32_t AtomicTypeIndex = Builder.GetOrAddType(AtomicType);
  Imports.Atomic = Builder.TryImportFunction("env", "FEXWasmMemoryAtomic", AtomicTypeIndex);

  const FunctionType CAS128Type {{ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64, ValType::I64}, {ValType::I64}};
  const uint32_t CAS128TypeIndex = Builder.GetOrAddType(CAS128Type);
  Imports.CAS128Low = Builder.TryImportFunction("env", "FEXWasmMemoryCAS128Low", CAS128TypeIndex);
  Imports.CAS128High = Builder.TryImportFunction("env", "FEXWasmMemoryCAS128High", CAS128TypeIndex);

  if (!Imports.Load || !Imports.Store || !Imports.Atomic || !Imports.LoadVectorLow || !Imports.LoadVectorHigh ||
      !Imports.StoreVectorScalar || !Imports.CAS128Low || !Imports.CAS128High) {
    std::fprintf(stderr, "failed to import scalar guest-memory helpers\n");
    return std::nullopt;
  }
  return Imports;
}

inline bool DefineGuestMemoryProbeAdapters(CodeEmitter::ModuleBuilder& Builder, const GuestMemoryProbeImports& ScalarImports,
                                           FEXCore::CPU::WasmSystemImports& SystemImports) {
  using CodeEmitter::FunctionEmitter;
  using CodeEmitter::FunctionType;
  using CodeEmitter::ValType;

  if (!ScalarImports.Enabled) {
    return true;
  }
  if (!ScalarImports.Load || !ScalarImports.Store || !ScalarImports.Atomic || !ScalarImports.LoadVectorLow ||
      !ScalarImports.LoadVectorHigh || !ScalarImports.StoreVectorScalar || !ScalarImports.CAS128Low || !ScalarImports.CAS128High) {
    std::fprintf(stderr, "guest-memory scalar import set is incomplete\n");
    return false;
  }

  SystemImports.MemoryLoad = ScalarImports.Load;
  SystemImports.MemoryStore = ScalarImports.Store;
  SystemImports.MemoryAtomic = ScalarImports.Atomic;

  const FunctionType VectorLoadAdapterType {{ValType::I64, ValType::I64, ValType::I32}, {ValType::V128}};
  const uint32_t VectorLoadAdapterTypeIndex = Builder.GetOrAddType(VectorLoadAdapterType);
  const uint32_t VectorLoadAdapter = Builder.AddFunction(VectorLoadAdapterTypeIndex);
  FunctionEmitter VectorLoadEmitter {{ValType::I64, ValType::I64, ValType::I32}};
  VectorLoadEmitter.V128Const(std::array<uint8_t, 16> {});
  for (uint8_t Lane = 0; Lane < 2; ++Lane) {
    VectorLoadEmitter.LocalGet(0);
    VectorLoadEmitter.LocalGet(1);
    VectorLoadEmitter.LocalGet(2);
    VectorLoadEmitter.Call(Lane == 0 ? *ScalarImports.LoadVectorLow : *ScalarImports.LoadVectorHigh);
    if (!VectorLoadEmitter.I64x2ReplaceLane(Lane)) {
      std::fprintf(stderr, "failed to emit guest-memory vector-load result lane %u\n", Lane);
      return false;
    }
  }
  VectorLoadEmitter.Return();
  if (!Builder.SetCodeBody(VectorLoadAdapter, VectorLoadEmitter.Finish())) {
    std::fprintf(stderr, "failed to install guest-memory vector-load adapter\n");
    return false;
  }
  SystemImports.MemoryLoadVector = VectorLoadAdapter;

  const FunctionType VectorStoreAdapterType {{ValType::I64, ValType::V128, ValType::I64, ValType::I32}, {}};
  const uint32_t VectorStoreAdapterTypeIndex = Builder.GetOrAddType(VectorStoreAdapterType);
  const uint32_t VectorStoreAdapter = Builder.AddFunction(VectorStoreAdapterTypeIndex);
  FunctionEmitter VectorStoreEmitter {{ValType::I64, ValType::V128, ValType::I64, ValType::I32}};
  VectorStoreEmitter.LocalGet(0);
  VectorStoreEmitter.LocalGet(1);
  if (!VectorStoreEmitter.I64x2ExtractLane(0)) {
    std::fprintf(stderr, "failed to extract low guest-memory vector-store lane\n");
    return false;
  }
  VectorStoreEmitter.LocalGet(1);
  if (!VectorStoreEmitter.I64x2ExtractLane(1)) {
    std::fprintf(stderr, "failed to extract high guest-memory vector-store lane\n");
    return false;
  }
  VectorStoreEmitter.LocalGet(2);
  VectorStoreEmitter.LocalGet(3);
  VectorStoreEmitter.Call(*ScalarImports.StoreVectorScalar);
  VectorStoreEmitter.Return();
  if (!Builder.SetCodeBody(VectorStoreAdapter, VectorStoreEmitter.Finish())) {
    std::fprintf(stderr, "failed to install guest-memory vector-store adapter\n");
    return false;
  }
  SystemImports.MemoryStoreVector = VectorStoreAdapter;

  const FunctionType CAS128AdapterType {{ValType::I64, ValType::V128, ValType::V128, ValType::I64}, {ValType::V128}};
  const uint32_t CAS128AdapterTypeIndex = Builder.GetOrAddType(CAS128AdapterType);
  const uint32_t CAS128Adapter = Builder.AddFunction(CAS128AdapterTypeIndex);
  FunctionEmitter CAS128Emitter {{ValType::I64, ValType::V128, ValType::V128, ValType::I64}};
  CAS128Emitter.V128Const(std::array<uint8_t, 16> {});
  for (uint8_t Lane = 0; Lane < 2; ++Lane) {
    CAS128Emitter.LocalGet(0);
    CAS128Emitter.LocalGet(1);
    if (!CAS128Emitter.I64x2ExtractLane(0)) {
      std::fprintf(stderr, "failed to extract low expected CAS128 lane\n");
      return false;
    }
    CAS128Emitter.LocalGet(1);
    if (!CAS128Emitter.I64x2ExtractLane(1)) {
      std::fprintf(stderr, "failed to extract high expected CAS128 lane\n");
      return false;
    }
    CAS128Emitter.LocalGet(2);
    if (!CAS128Emitter.I64x2ExtractLane(0)) {
      std::fprintf(stderr, "failed to extract low desired CAS128 lane\n");
      return false;
    }
    CAS128Emitter.LocalGet(2);
    if (!CAS128Emitter.I64x2ExtractLane(1)) {
      std::fprintf(stderr, "failed to extract high desired CAS128 lane\n");
      return false;
    }
    CAS128Emitter.LocalGet(3);
    CAS128Emitter.Call(Lane == 0 ? *ScalarImports.CAS128Low : *ScalarImports.CAS128High);
    if (!CAS128Emitter.I64x2ReplaceLane(Lane)) {
      std::fprintf(stderr, "failed to emit CAS128 result lane %u\n", Lane);
      return false;
    }
  }
  CAS128Emitter.Return();
  if (!Builder.SetCodeBody(CAS128Adapter, CAS128Emitter.Finish())) {
    std::fprintf(stderr, "failed to install CAS128 adapter\n");
    return false;
  }
  SystemImports.MemoryCAS128 = CAS128Adapter;
  return true;
}
} // namespace FEXCore::CPU::Wasm64::Probe
