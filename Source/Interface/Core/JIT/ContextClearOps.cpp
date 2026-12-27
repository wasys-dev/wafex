// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {

namespace {
  constexpr bool RangesOverlap(uint64_t AStart, uint64_t ASize, uint64_t BStart, uint64_t BSize) noexcept {
    return ASize != 0 && BSize != 0 && AStart < BStart + BSize && BStart < AStart + ASize;
  }

  bool ContextClearOverlapsCachedRegs(uint64_t Offset, uint64_t Size) noexcept {
    using Frame = FEXCore::Core::CpuStateFrame;
    return RangesOverlap(Offset, Size, offsetof(Frame, State.gregs), sizeof(Frame::State.gregs)) ||
           RangesOverlap(Offset, Size, offsetof(Frame, State.xmm.sse.data), sizeof(Frame::State.xmm.sse.data)) ||
           RangesOverlap(Offset, Size, offsetof(Frame, State.flags), sizeof(Frame::State.flags)) ||
           RangesOverlap(Offset, Size, offsetof(Frame, State.pf_raw), sizeof(Frame::State.pf_raw)) ||
           RangesOverlap(Offset, Size, offsetof(Frame, State.af_raw), sizeof(Frame::State.af_raw));
  }
} // namespace

void EmitContextClear(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Op == IR::IROps::OP_CONTEXTCLEAR, "Wasm64 context clear received an unsupported opcode");
  const auto* Op = Context.IR.GetOp<IR::IROp_ContextClear>(CodeNode);

  constexpr uint64_t StateSize = sizeof(FEXCore::Core::CPUState);
  Require(Op->Offset <= StateSize && Op->Size <= StateSize - Op->Offset,
          "Wasm64 context clear range is outside CPUState (offset={}, size={})", Op->Offset, Op->Size);
  Require((Op->Offset % 64) == 0 && (Op->Size % 64) == 0,
          "Wasm64 context clear offset and size must be 64-byte aligned");
  if (Op->Size == 0) {
    return;
  }

  // Only spill/reload fixed guest locals when the cleared range actually overlaps
  // cached GPR/XMM/flag slots. vzeroupper clears AVX high halves [192, 448),
  // which are disjoint from all cached guest locals.
  const bool OverlapsCached = ContextClearOverlapsCachedRegs(Op->Offset, Op->Size);
  if (OverlapsCached) {
    if (Context.PendingCarryInvert) {
      Context.Function.LocalGet(WasmNZCVLocal);
      Context.Function.I32Const(1 << 29);
      Context.Function.I32Xor();
      Context.Function.LocalSet(WasmNZCVLocal);
      Context.PendingCarryInvert = false;
    }
    EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
  }

  if (Context.FastMem != nullptr && Op->Offset <= 0xFFFFu && Op->Size <= 0xFFFFu) {
    const int32_t Packed = static_cast<int32_t>((Op->Offset << 16) | Op->Size);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(Packed);
    Context.FastMem->EmitCall(Context.Function, WasmFastMemKind::ContextClear, 0u);
  } else {
    static_assert(offsetof(FEXCore::Core::CpuStateFrame, State) == 0);
    constexpr uint64_t StoreBytes = 16;
    const std::array<uint8_t, StoreBytes> Zero {};
    Context.Function.V128Const(Zero);
    Context.Function.LocalSet(WasmMemoryVectorLocal);
    for (uint64_t RelativeOffset = 0; RelativeOffset < Op->Size; RelativeOffset += StoreBytes) {
      const uint64_t Offset = static_cast<uint64_t>(Op->Offset) + RelativeOffset;
      Context.Function.LocalGet(WasmStateParameter);
      Context.Function.LocalGet(WasmMemoryVectorLocal);
      Require(Context.Function.V128Store(Offset, 4), "Wasm64 could not encode context clear at offset {}", Offset);
    }
  }

  if (OverlapsCached) {
    EmitRestoreGuestRegisters(Context.Function, Context.UsedRegisters);
  }
}

__attribute__((minsize)) WasmCompiledInternalHelper BuildContextClearHelper(bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32};
  Type.Results = {};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::V128},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, Packed = 1, Ptr = 2, End = 3, Zero = 4;

  Fn.LocalGet(State);
  Fn.LocalGet(Packed);
  Fn.I32Const(16);
  Fn.I32ShrU();
  Fn.I64ExtendI32U();
  Fn.I64Add();
  Fn.LocalTee(Ptr);

  Fn.LocalGet(Packed);
  Fn.I32Const(0xFFFF);
  Fn.I32And();
  Fn.I64ExtendI32U();
  Fn.I64Add();
  Fn.LocalSet(End);

  Fn.V128Const(std::array<uint8_t, 16> {});
  Fn.LocalSet(Zero);

  Fn.Loop();
  Fn.LocalGet(Ptr);
  Fn.LocalGet(End);
  Fn.I64LtU();
  Fn.If();
  Fn.LocalGet(Ptr);
  Fn.LocalGet(Zero);
  Require(Fn.V128Store(0, 4), "Wasm64 ContextClear helper store");
  Fn.LocalGet(Ptr);
  Fn.I64Const(16);
  Fn.I64Add();
  Fn.LocalSet(Ptr);
  Fn.Br(1);
  Fn.End();
  Fn.End();

  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

} // namespace FEXCore::CPU::Wasm64
