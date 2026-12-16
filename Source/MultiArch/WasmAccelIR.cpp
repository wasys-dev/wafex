// SPDX-License-Identifier: MIT
#include "WasmAccelIR.h"

#include <cstddef>

namespace Wafex::MultiArch {

void EmitWasmCompare(CodeEmitter::FunctionEmitter& FE, WasmAccelCmpCond Cond, bool Is64) {
  (void)Is64;
  switch (Cond) {
    case WasmAccelCmpCond::Eq:  FE.I64Eq(); break;
    case WasmAccelCmpCond::Ne:  FE.I64Ne(); break;
    case WasmAccelCmpCond::LtS: FE.I64LtS(); break;
    case WasmAccelCmpCond::LeS: FE.I64LeS(); break;
    case WasmAccelCmpCond::GtS: FE.I64GtS(); break;
    case WasmAccelCmpCond::GeS: FE.I64GeS(); break;
    case WasmAccelCmpCond::LtU: FE.I64LtU(); break;
    case WasmAccelCmpCond::LeU: FE.I64LeU(); break;
    case WasmAccelCmpCond::GtU: FE.I64GtU(); break;
    case WasmAccelCmpCond::GeU: FE.I64GeU(); break;
  }
}

void EmitWasmFusedCmpSelect(CodeEmitter::FunctionEmitter& FE,
                            WasmAccelCmpCond Cond,
                            bool Is64,
                            const std::function<void()>& LoadLhs,
                            const std::function<void()>& LoadRhs,
                            const std::function<void()>& LoadTrue,
                            const std::function<void()>& LoadFalse) {
  LoadTrue();
  LoadFalse();
  LoadLhs();
  LoadRhs();
  EmitWasmCompare(FE, Cond, Is64);
  FE.Select();
}

void EmitWasmNativeBitOp(CodeEmitter::FunctionEmitter& FE, WasmAccelBitOp Op, bool Is64) {
  if (Is64) {
    switch (Op) {
      case WasmAccelBitOp::Clz:    FE.I64Clz(); break;
      case WasmAccelBitOp::Ctz:    FE.I64Ctz(); break;
      case WasmAccelBitOp::Popcnt: FE.I64Popcnt(); break;
      case WasmAccelBitOp::Rotr:   FE.I64Rotr(); break;
      case WasmAccelBitOp::Rotl:   FE.I64Rotl(); break;
    }
  } else {
    switch (Op) {
      case WasmAccelBitOp::Clz:    FE.I32WrapI64(); FE.I32Clz(); FE.I64ExtendI32U(); break;
      case WasmAccelBitOp::Ctz:    FE.I32WrapI64(); FE.I32Ctz(); FE.I64ExtendI32U(); break;
      case WasmAccelBitOp::Popcnt: FE.I32WrapI64(); FE.I32Popcnt(); FE.I64ExtendI32U(); break;
      case WasmAccelBitOp::Rotr:   FE.I32WrapI64(); FE.I32Rotr(); FE.I64ExtendI32U(); break;
      case WasmAccelBitOp::Rotl:   FE.I32WrapI64(); FE.I32Rotl(); FE.I64ExtendI32U(); break;
    }
  }
}

void EmitWasmBulkMemCopy(CodeEmitter::FunctionEmitter& FE,
                         GuestGPRCache& Cache,
                         uint32_t DstReg,
                         uint32_t SrcReg,
                         uint32_t CountReg,
                         uint32_t ElemBytes,
                         uint64_t BaseVAddr,
                         uint32_t TempByteLenLocal) {
  // ByteLen = Count * ElemBytes
  Cache.Get(CountReg);
  if (ElemBytes > 1U) {
    FE.I64Const(static_cast<int64_t>(ElemBytes));
    FE.I64Mul();
  }
  FE.LocalTee(TempByteLenLocal);
  FE.I64Const(0);
  FE.I64GtU();
  FE.If();

  // DstOff = Dst - BaseVAddr
  Cache.Get(DstReg);
  if (BaseVAddr != 0) {
    FE.I64Const(static_cast<int64_t>(BaseVAddr));
    FE.I64Sub();
  }
  // SrcOff = Src - BaseVAddr
  Cache.Get(SrcReg);
  if (BaseVAddr != 0) {
    FE.I64Const(static_cast<int64_t>(BaseVAddr));
    FE.I64Sub();
  }
  FE.LocalGet(TempByteLenLocal);
  FE.MemoryCopy(0, 0);

  // Advance DstReg, SrcReg, zero CountReg
  Cache.Get(DstReg);
  FE.LocalGet(TempByteLenLocal);
  FE.I64Add();
  Cache.Set(DstReg);

  Cache.Get(SrcReg);
  FE.LocalGet(TempByteLenLocal);
  FE.I64Add();
  Cache.Set(SrcReg);

  FE.I64Const(0);
  Cache.Set(CountReg);

  FE.End();
}

void EmitWasmBulkMemFill(CodeEmitter::FunctionEmitter& FE,
                         GuestGPRCache& Cache,
                         uint32_t DstReg,
                         uint32_t ByteValReg,
                         uint32_t CountReg,
                         uint32_t ElemBytes,
                         uint64_t BaseVAddr,
                         uint32_t TempByteLenLocal) {
  Cache.Get(CountReg);
  if (ElemBytes > 1U) {
    FE.I64Const(static_cast<int64_t>(ElemBytes));
    FE.I64Mul();
  }
  FE.LocalTee(TempByteLenLocal);
  FE.I64Const(0);
  FE.I64GtU();
  FE.If();

  // DstOff = Dst - BaseVAddr
  Cache.Get(DstReg);
  if (BaseVAddr != 0) {
    FE.I64Const(static_cast<int64_t>(BaseVAddr));
    FE.I64Sub();
  }
  // Fill byte (i32)
  if (ByteValReg == UINT32_MAX) {
    FE.I32Const(0);
  } else {
    Cache.Get(ByteValReg);
    FE.I32WrapI64();
  }
  FE.LocalGet(TempByteLenLocal);
  FE.MemoryFill(0);

  Cache.Get(DstReg);
  FE.LocalGet(TempByteLenLocal);
  FE.I64Add();
  Cache.Set(DstReg);

  FE.I64Const(0);
  Cache.Set(CountReg);

  FE.End();
}

void EmitWasmFastInlineSyscall(CodeEmitter::FunctionEmitter& FE,
                               GuestGPRCache& Cache,
                               GuestArch Arch,
                               uint32_t NrReg,
                               uint32_t RetReg,
                               uint64_t NextPC,
                               const std::function<void()>& EmitSlowPath) {
  const bool IsArm32 = (Arch == GuestArch::ARM32);
  const int64_t NrGetPid  = IsArm32 ? 20  : 172;
  const int64_t NrGetPpid = IsArm32 ? 64  : 173;
  const int64_t NrGetUid  = IsArm32 ? 24  : 174;
  const int64_t NrGetEuid = IsArm32 ? 49  : 175;
  const int64_t NrGetGid  = IsArm32 ? 47  : 176;
  const int64_t NrGetEgid = IsArm32 ? 50  : 177;
  const int64_t NrGetTid  = IsArm32 ? 224 : 178;

  // Pre-load RetReg before Branch so Wasm local state stays consistent across both arms.
  Cache.Get(RetReg);
  FE.Drop();

  Cache.Get(NrReg);
  if (IsArm32) {
    FE.I64Const(0xFFFFFFFFULL);
    FE.I64And();
  }
  FE.LocalSet(GuestGPRCache::kTemp0);

  FE.LocalGet(Cache.StateLocal());
  FE.I32Load(offsetof(MultiArchGuestState, FastSyscallEnabled));
  if (IsArm32) {
    FE.LocalGet(GuestGPRCache::kTemp0);
    FE.I64Const(NrGetPid);  FE.I64Eq();
    FE.LocalGet(GuestGPRCache::kTemp0);
    FE.I64Const(NrGetPpid); FE.I64Eq();
    FE.I32Or();
    FE.LocalGet(GuestGPRCache::kTemp0);
    FE.I64Const(NrGetTid);  FE.I64Eq();
    FE.I32Or();
    FE.LocalGet(GuestGPRCache::kTemp0);
    FE.I64Const(NrGetUid);  FE.I64Eq();
    FE.I32Or();
    FE.LocalGet(GuestGPRCache::kTemp0);
    FE.I64Const(NrGetEuid); FE.I64Eq();
    FE.I32Or();
    FE.LocalGet(GuestGPRCache::kTemp0);
    FE.I64Const(NrGetGid);  FE.I64Eq();
    FE.I32Or();
    FE.LocalGet(GuestGPRCache::kTemp0);
    FE.I64Const(NrGetEgid); FE.I64Eq();
    FE.I32Or();
  } else {
    // Generic asm-generic: 172..178 contiguous!
    FE.LocalGet(GuestGPRCache::kTemp0);
    FE.I64Const(172);
    FE.I64Sub();
    FE.I64Const(6);
    FE.I64LeU();
  }
  FE.I32And();
  FE.If();
  {
    auto EmitField = [&](size_t Off) {
      FE.LocalGet(Cache.StateLocal());
      FE.I64Load(Off);
      Cache.Set(RetReg);
    };
    FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Const(NrGetPid); FE.I64Eq();
    FE.If(); EmitField(offsetof(MultiArchGuestState, Pid));
    FE.Else();
    FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Const(NrGetPpid); FE.I64Eq();
    FE.If(); EmitField(offsetof(MultiArchGuestState, Ppid));
    FE.Else();
    FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Const(NrGetTid); FE.I64Eq();
    FE.If(); EmitField(offsetof(MultiArchGuestState, Tid));
    FE.Else();
    FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Const(NrGetUid); FE.I64Eq();
    FE.If(); EmitField(offsetof(MultiArchGuestState, Uid));
    FE.Else();
    FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Const(NrGetEuid); FE.I64Eq();
    FE.If(); EmitField(offsetof(MultiArchGuestState, Euid));
    FE.Else();
    FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Const(NrGetGid); FE.I64Eq();
    FE.If(); EmitField(offsetof(MultiArchGuestState, Gid));
    FE.Else();
    EmitField(offsetof(MultiArchGuestState, Egid));
    FE.End(); FE.End(); FE.End(); FE.End(); FE.End(); FE.End();

    FE.LocalGet(Cache.StateLocal());
    FE.I64Const(static_cast<int64_t>(NextPC));
    FE.I64Store(offsetof(MultiArchGuestState, PC));
  }
  FE.Else();
  {
    EmitSlowPath();
  }
  FE.End();
}

} // namespace Wafex::MultiArch
