// SPDX-License-Identifier: MIT
#include "WasmJitCommon.h"

namespace Wafex::MultiArch {

void EmitLoadStateField64(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal, uint64_t Offset) {
  FE.LocalGet(StateLocal);
  FE.I64Load(Offset);
}

void EmitStoreStateField64(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal, uint64_t Offset) {
  (void)StateLocal;
  FE.I64Store(Offset);
}

void EmitLoadStateField32U(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal, uint64_t Offset) {
  FE.LocalGet(StateLocal);
  FE.I64Load32U(Offset);
}

void EmitStoreStateField32(CodeEmitter::FunctionEmitter& FE, uint32_t StateLocal, uint64_t Offset) {
  (void)StateLocal;
  FE.I32Store(Offset);
}

MultiArchModuleImports InitMultiArchModule(CodeEmitter::ModuleBuilder& Builder,
                                           const WasmJitOptions& Opts) {
  MultiArchModuleImports Imports {};
  Imports.BlockTypeIdx = Builder.GetOrAddType(CodeEmitter::BlockABIType());
  const uint32_t SyscallType = Builder.GetOrAddType(
    CodeEmitter::FunctionType{{CodeEmitter::ValType::I64}, {CodeEmitter::ValType::I32}});
  const uint32_t ResolveType = Builder.GetOrAddType(
    CodeEmitter::FunctionType{{CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}, {CodeEmitter::ValType::I32}});

  Imports.SyscallFunc = *Builder.TryImportFunction("env", "syscall", SyscallType);
  Imports.ResolveBlockFunc = *Builder.TryImportFunction("env", "resolve_block", ResolveType);
  Builder.ImportSharedMemory64("env", "memory", Opts.InitialMemoryPages, Opts.MaximumMemoryPages);
  Builder.ImportTable("env", "table", 0);
  return Imports;
}

void EmitDirectBranchExit(CodeEmitter::FunctionEmitter& FE,
                          GuestGPRCache& Cache,
                          uint64_t TargetPC,
                          const std::unordered_map<uint64_t, uint32_t>* PCToFunc,
                          uint32_t ResolveBlockFunc) {
  Cache.FlushAll();
  if (PCToFunc != nullptr) {
    auto It = PCToFunc->find(TargetPC);
    if (It != PCToFunc->end()) {
      FE.LocalGet(Cache.StateLocal());
      FE.ReturnCall(It->second);
      return;
    }
  }

  // Probe compile-time-constant slot in the 4096-entry (64 KiB) inline cache at statePtr + 1024
  const uint64_t EntryOff = 1024ULL + ((((TargetPC >> 2) ^ (TargetPC >> 14)) & 4095ULL) << 4);
  FE.LocalGet(Cache.StateLocal());
  FE.I32Load(EntryOff + 12);
  FE.If();
  FE.LocalGet(Cache.StateLocal());
  FE.I64Load(EntryOff);
  FE.I64Const(static_cast<int64_t>(TargetPC));
  FE.I64Eq();
  FE.If();
  FE.LocalGet(Cache.StateLocal());
  FE.LocalGet(Cache.StateLocal());
  FE.I32Load(EntryOff + 8);
  FE.ReturnCallIndirect(0, 0);
  FE.End();
  FE.End();

  // Fallback: store PC and ask host/table via resolve_block if available, else return Branch.
  FE.LocalGet(Cache.StateLocal());
  FE.I64Const(static_cast<int64_t>(TargetPC));
  FE.I64Store(offsetof(MultiArchGuestState, PC));

  FE.LocalGet(Cache.StateLocal());
  FE.I64Const(static_cast<int64_t>(TargetPC));
  FE.Call(ResolveBlockFunc);
  FE.LocalTee(GuestGPRCache::kTempI32);
  FE.I32Const(0);
  FE.I32GeS();
  FE.If();
  FE.LocalGet(Cache.StateLocal());
  FE.LocalGet(GuestGPRCache::kTempI32);
  FE.ReturnCallIndirect(0, 0); // BlockABIType is type 0
  FE.End();

  FE.LocalGet(Cache.StateLocal());
  FE.I32Const(static_cast<int32_t>(MultiArchExitReason::Branch));
  FE.I32Store(offsetof(MultiArchGuestState, ExitReason));
  FE.I64Const(static_cast<int64_t>(MultiArchExitReason::Branch));
  FE.Return();
}

void EmitIndirectBranchExit(CodeEmitter::FunctionEmitter& FE,
                            GuestGPRCache& Cache,
                            uint32_t PCLocal,
                            uint32_t TempI32Local,
                            const MultiArchModuleImports& Imports) {
  Cache.FlushAll();

  // Inline 4096-entry (64 KiB) direct-mapped indirect branch cache at statePtr + 1024:
  // { uint64_t pc; uint32_t slot; uint32_t valid; }
  // Index: ((pc >> 2) ^ (pc >> 14)) & 4095
  FE.LocalGet(Cache.StateLocal());
  FE.I64Const(1024);
  FE.I64Add();
  FE.LocalGet(PCLocal);
  FE.I64Const(2);
  FE.I64ShrU();
  FE.LocalGet(PCLocal);
  FE.I64Const(14);
  FE.I64ShrU();
  FE.I64Xor();
  FE.I64Const(4095);
  FE.I64And();
  FE.I64Const(4);
  FE.I64Shl();
  FE.I64Add();
  FE.LocalTee(GuestGPRCache::kTemp2);
  FE.I32Load(12);
  FE.If();
  FE.LocalGet(GuestGPRCache::kTemp2);
  FE.I64Load(0);
  FE.LocalGet(PCLocal);
  FE.I64Eq();
  FE.If();
  FE.LocalGet(Cache.StateLocal());
  FE.LocalGet(GuestGPRCache::kTemp2);
  FE.I32Load(8);
  FE.ReturnCallIndirect(Imports.BlockTypeIdx, 0);
  FE.End();
  FE.End();

  FE.LocalGet(Cache.StateLocal());
  FE.LocalGet(PCLocal);
  FE.I64Store(offsetof(MultiArchGuestState, PC));

  FE.LocalGet(Cache.StateLocal());
  FE.LocalGet(PCLocal);
  FE.Call(Imports.ResolveBlockFunc);
  FE.LocalTee(TempI32Local);
  FE.I32Const(0);
  FE.I32GeS();
  FE.If();
  FE.LocalGet(Cache.StateLocal());
  FE.LocalGet(TempI32Local);
  FE.ReturnCallIndirect(Imports.BlockTypeIdx, 0);
  FE.End();

  FE.LocalGet(Cache.StateLocal());
  FE.I32Const(static_cast<int32_t>(MultiArchExitReason::IndirectBranch));
  FE.I32Store(offsetof(MultiArchGuestState, ExitReason));
  FE.I64Const(static_cast<int64_t>(MultiArchExitReason::IndirectBranch));
  FE.Return();
}

void EmitSyscallInvocation(CodeEmitter::FunctionEmitter& FE,
                           GuestGPRCache& Cache,
                           uint64_t NextPC,
                           const MultiArchModuleImports& Imports) {
  FE.LocalGet(Cache.StateLocal());
  FE.I64Const(static_cast<int64_t>(NextPC));
  FE.I64Store(offsetof(MultiArchGuestState, PC));

  FE.LocalGet(Cache.StateLocal());
  FE.Call(Imports.SyscallFunc);
  FE.If();
  Cache.FlushAll();
  FE.LocalGet(Cache.StateLocal());
  FE.I32Const(static_cast<int32_t>(MultiArchExitReason::Halt));
  FE.I32Store(offsetof(MultiArchGuestState, ExitReason));
  FE.I64Const(static_cast<int64_t>(MultiArchExitReason::Halt));
  FE.Return();
  FE.End();
}

} // namespace Wafex::MultiArch
