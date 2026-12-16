// SPDX-License-Identifier: MIT
#pragma once

#include "GuestArch.h"
#include "GuestELF.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Wafex::MultiArch {

struct ExecRange {
  uint64_t Start {0};
  uint64_t End {0};
};

struct WasmJitOptions {
  uint32_t MaxBlockInsns {256};
  uint32_t MaxRegionBlocks {4096};
  bool EnableInlineLoops {true};
  bool EnableSIMD {true};
  uint64_t InitialMemoryPages {64};    // 4 MiB
  uint64_t MaximumMemoryPages {16384}; // 1 GiB
  std::vector<ExecRange> ExecRanges;
  const std::unordered_set<uint64_t>* SkipPCs {nullptr};
};

inline bool IsExecutablePC(uint64_t PC, const WasmJitOptions& Opts) {
  if (Opts.ExecRanges.empty()) {
    return true;
  }
  for (const auto& R : Opts.ExecRanges) {
    if (PC >= R.Start && PC + 4 <= R.End) {
      return true;
    }
  }
  return false;
}

struct CompiledWasmBlock {
  uint64_t EntryPC {0};
  uint64_t EndPC {0};
  uint32_t InsnCount {0};
  std::vector<uint8_t> WasmModuleBytes;
  std::vector<uint64_t> ExitTargets;
};

struct CompiledWasmProgram {
  GuestArch Arch {GuestArch::Unknown};
  uint64_t EntryPC {0};
  uint64_t TotalInsns {0};
  std::vector<uint64_t> BlockPCs;
  std::unordered_map<uint64_t, uint32_t> PCToFuncIndex;
  std::vector<uint8_t> WasmModuleBytes;
};

// Standard Wasm import function indices in MultiArch JIT modules.
struct MultiArchModuleImports {
  uint32_t SyscallFunc {0};      // (i64 statePtr) -> i32
  uint32_t ResolveBlockFunc {1}; // (i64 statePtr, i64 pc) -> i32 (table slot or -1)
  uint32_t BlockTypeIdx {0};     // (i64) -> (i64)
};

// Local register cache for hot guest GPRs inside a single Wasm block function.
// Local 0 is always `statePtr` (i64).
class GuestGPRCache {
public:
  static constexpr uint32_t kNumLocals = 32;
  static constexpr uint32_t kTemp0 = 33; // i64 scratch
  static constexpr uint32_t kTemp1 = 34; // i64 scratch
  static constexpr uint32_t kTemp2 = 35; // i64 scratch
  static constexpr uint32_t kTempI32 = 36; // i32 scratch
  static constexpr uint32_t kFirstArchLocal = 37;

  explicit GuestGPRCache(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal = 0)
    : FE_(FE), StateLocal_(StateLocal) {
    Loaded_.fill(false);
    Dirty_.fill(false);
  }

  static fextl::vector<CodeEmitter::ValType> MakeBaseLocals(uint32_t ExtraI64 = 0, uint32_t ExtraV128 = 0) {
    fextl::vector<CodeEmitter::ValType> Locals;
    // Locals 1..32 -> GPR 0..31 (i64)
    for (uint32_t I = 0; I < 32; ++I) {
      Locals.push_back(CodeEmitter::ValType::I64);
    }
    // 33, 34, 35 -> temp i64; 36 -> temp i32
    Locals.push_back(CodeEmitter::ValType::I64);
    Locals.push_back(CodeEmitter::ValType::I64);
    Locals.push_back(CodeEmitter::ValType::I64);
    Locals.push_back(CodeEmitter::ValType::I32);
    for (uint32_t I = 0; I < ExtraI64; ++I) {
      Locals.push_back(CodeEmitter::ValType::I64);
    }
    for (uint32_t I = 0; I < ExtraV128; ++I) {
      Locals.push_back(CodeEmitter::ValType::V128);
    }
    return Locals;
  }

  bool IsLoaded(uint32_t Reg) const noexcept {
    return Reg < 32 && Loaded_[Reg];
  }

  void Get(uint32_t Reg) {
    if (Reg < 32 && !Loaded_[Reg]) {
      FE_.LocalGet(StateLocal_);
      FE_.I64Load(static_cast<uint64_t>(Reg) * 8);
      FE_.LocalTee(1 + Reg);
      Loaded_[Reg] = true;
      return;
    }
    FE_.LocalGet(1 + Reg);
  }

  void Set(uint32_t Reg) {
    if (Reg < 32) {
      Loaded_[Reg] = true;
      Dirty_[Reg] = true;
      FE_.LocalSet(1 + Reg);
    } else {
      FE_.Drop();
    }
  }

  void Tee(uint32_t Reg) {
    if (Reg < 32) {
      Loaded_[Reg] = true;
      Dirty_[Reg] = true;
      FE_.LocalTee(1 + Reg);
    }
  }

  void MarkDirty(uint32_t Reg) {
    if (Reg < 32) {
      Dirty_[Reg] = true;
    }
  }

  void FlushAll() {
    for (uint32_t Reg = 0; Reg < 32; ++Reg) {
      if (Dirty_[Reg]) {
        FE_.LocalGet(StateLocal_);
        FE_.LocalGet(1 + Reg);
        FE_.I64Store(static_cast<uint64_t>(Reg) * 8);
      }
    }
  }

  void ReloadAll() {
    for (uint32_t Reg = 0; Reg < 32; ++Reg) {
      if (Loaded_[Reg]) {
        FE_.LocalGet(StateLocal_);
        FE_.I64Load(static_cast<uint64_t>(Reg) * 8);
        FE_.LocalSet(1 + Reg);
        Dirty_[Reg] = false;
      }
    }
  }

  void InvalidateAll() {
    Loaded_.fill(false);
    Dirty_.fill(false);
  }

  uint32_t StateLocal() const noexcept { return StateLocal_; }

private:
  CodeEmitter::FunctionEmitter& FE_;
  uint32_t StateLocal_;
  std::array<bool, 32> Loaded_ {};
  std::array<bool, 32> Dirty_ {};
};

// Shared Wasm emitter helpers for MultiArchGuestState.
void EmitLoadStateField64(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal, uint64_t Offset);
void EmitStoreStateField64(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal, uint64_t Offset);
void EmitLoadStateField32U(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal, uint64_t Offset);
void EmitStoreStateField32(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal, uint64_t Offset);

// Helper to emit direct branch or indirect return_call_indirect via resolve_block.
void EmitDirectBranchExit(CodeEmitter::FunctionEmitter& FE,
                          GuestGPRCache& Cache,
                          uint64_t TargetPC,
                          const std::unordered_map<uint64_t, uint32_t>* PCToFunc,
                          uint32_t ResolveBlockFunc);

void EmitIndirectBranchExit(CodeEmitter::FunctionEmitter& FE,
                            GuestGPRCache& Cache,
                            uint32_t PCLocal,
                            uint32_t TempI32Local,
                            const MultiArchModuleImports& Imports);

void EmitSyscallInvocation(CodeEmitter::FunctionEmitter& FE,
                           GuestGPRCache& Cache,
                           uint64_t NextPC,
                           const MultiArchModuleImports& Imports);

// Builds a standalone single-block or multi-block module with shared memory64 + imports.
MultiArchModuleImports InitMultiArchModule(CodeEmitter::ModuleBuilder& Builder,
                                           const WasmJitOptions& Opts);

} // namespace Wafex::MultiArch
