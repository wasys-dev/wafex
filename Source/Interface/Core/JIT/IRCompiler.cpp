// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SingleStepOps.h"
#include "VectorState.h"
#include "FEXWasm/GuestMemoryCache.h"
#include "FEXWasm/TailCache.h"

#include <algorithm>

namespace FEXCore::CPU::Wasm64 {
uint64_t SpillLocalKey(uint32_t Slot, IR::RegClass Class) {
  return (static_cast<uint64_t>(Class) << 32) | Slot;
}

uint32_t LocalForRegister(IR::PhysicalRegister Register) {
  if (Register.AsRegClass() == IR::RegClass::GPR) {
    Require(Register.Reg < WasmGPRLocalCount, "Wasm64 GPR register is out of range: {}", Register.Reg);
    return WasmGPRLocalBase + Register.Reg;
  }
  if (Register.AsRegClass() == IR::RegClass::GPRFixed) {
    Require(Register.Reg < GuestFixedRegisterCount, "Wasm64 fixed GPR register is out of range: {}", Register.Reg);
    return WasmFixedRegisterLocalBase + Register.Reg;
  }
  if (Register.AsRegClass() == IR::RegClass::FPR) {
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 vector register is out of range: {}", Register.Reg);
    return WasmFPRLocalBase + Register.Reg;
  }
  if (Register.AsRegClass() == IR::RegClass::FPRFixed) {
    Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 fixed vector register is out of range: {}", Register.Reg);
    return WasmFixedFPRLocalBase + Register.Reg;
  }
  Require(false, "Wasm64 register class has no local mapping");
  return 0;
}

uint32_t HighLocalForRegister(IR::PhysicalRegister Register) {
  if (Register.AsRegClass() == IR::RegClass::FPR) {
    Require(Register.Reg < WasmFPRLocalCount, "Wasm64 high vector register is out of range: {}", Register.Reg);
    return WasmFPRHighLocalBase + Register.Reg;
  }
  if (Register.AsRegClass() == IR::RegClass::FPRFixed) {
    Require(Register.Reg < Wasm64FixedFPRCount, "Wasm64 high fixed vector register is out of range: {}", Register.Reg);
    return WasmFixedFPRHighLocalBase + Register.Reg;
  }
  Require(false, "Wasm64 high local mapping only supports FPR registers");
  return 0;
}

void EmitValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry) {
  Require(!Value.IsInvalid(), "Wasm64 JIT received an invalid SSA operand");

  if (!Value.IsImmediate()) {
    const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
    if (Header->Op == IR::IROps::OP_INLINECONSTANT) {
      const auto* Constant = IR.GetOp<IR::IROp_InlineConstant>(Value);
      const int64_t Imm = Header->Size == IR::OpSize::i32Bit
        ? static_cast<int64_t>(static_cast<uint32_t>(Constant->Constant))
        : Constant->Constant;
      Function.I64Const(Imm);
      return;
    }
    if (Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      const auto* Offset = IR.GetOp<IR::IROp_InlineEntrypointOffset>(Value);
      uint64_t Target = GuestEntry + static_cast<uint64_t>(Offset->Offset);
      if (Header->Size == IR::OpSize::i32Bit) {
        Target &= 0xffff'ffffULL;
      } else {
        Require(Header->Size == IR::OpSize::i64Bit, "Wasm64 only lowers 64-bit entrypoint offsets");
      }
      Function.I64Const(std::bit_cast<int64_t>(Target));
      return;
    }
  }

  const IR::PhysicalRegister Register = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  Function.LocalGet(LocalForRegister(Register));
}

void EmitUnsupported(const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 JIT received null IR opcode");
  Require(false, "Wasm64 JIT does not implement IR opcode {}", IR::GetName(IROp->Op));
}

bool TryEmitSharedColdExit(LoweringContext& Context, WasmExitReason Reason) {
  if (Context.SharedColdExitDepth == 0) {
    return false;
  }
  auto& Function = Context.Function;
  const auto Depth = Function.CurrentControlDepth();
  Require(Depth >= Context.SharedColdExitDepth, "Wasm64 shared exit block is not open");
  Function.I64Const(static_cast<int64_t>(Reason));
  Require(Function.Br(Depth - Context.SharedColdExitDepth), "Wasm64 could not branch to shared cold exit");
  return true;
}

void EmitMaterializeGuestRegisters(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask) {
  constexpr uint32_t GPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
  for (uint32_t Register = 0; Register < GuestGPRCount; ++Register) {
    if ((Mask.GPRMask & (1u << Register)) == 0) {
      continue;
    }
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmFixedRegisterLocalBase + Register);
    const uint32_t Offset = GPRStateOffset + Register * sizeof(uint64_t);
    Require(Function.I64Store(Offset), "Wasm64 could not store guest GPR {}", Register);
  }

  constexpr uint32_t PFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
  constexpr uint32_t AFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
  if (Mask.PF) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmFixedRegisterLocalBase + GuestPFRegister);
    Require(Function.I64Store32(PFOffset), "Wasm64 could not store guest PF state");
  }
  if (Mask.AF) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmFixedRegisterLocalBase + GuestAFRegister);
    Require(Function.I64Store32(AFOffset), "Wasm64 could not store guest AF state");
  }
  if (Mask.NZCV) {
    constexpr uint32_t NZCVOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmNZCVLocal);
    Require(Function.I32Store(NZCVOffset), "Wasm64 could not store guest NZCV state");
  }
  EmitMaterializeVectorRegisters(Function, WasmStateParameter, WasmFixedFPRLocalBase, Mask.XMMMask);
}

void EmitRestoreGuestRegisters(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask) {
  constexpr uint32_t GPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
  for (uint32_t Register = 0; Register < GuestGPRCount; ++Register) {
    if ((Mask.GPRMask & (1u << Register)) == 0) {
      continue;
    }
    Function.LocalGet(WasmStateParameter);
    const uint32_t Offset = GPRStateOffset + Register * sizeof(uint64_t);
    Require(Function.I64Load(Offset), "Wasm64 could not load guest GPR {}", Register);
    Function.LocalSet(WasmFixedRegisterLocalBase + Register);
  }
  if (Mask.PF) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw)), "Wasm64 could not load guest PF state");
    Function.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
  }
  if (Mask.AF) {
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(offsetof(FEXCore::Core::CpuStateFrame, State.af_raw)), "Wasm64 could not load guest AF state");
    Function.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
  }
  if (Mask.NZCV) {
    constexpr uint32_t NZCVOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load(NZCVOffset), "Wasm64 could not load guest NZCV state");
    Function.LocalSet(WasmNZCVLocal);
  }
  EmitRestoreVectorRegisters(Function, WasmStateParameter, WasmFixedFPRLocalBase, Mask.XMMMask);
}

uint32_t LoweringContext::GetBlockIndex(IR::OrderedNodeWrapper Target, const char* BranchKind) const {
  Require(Target.IsPointer(), "Wasm64 {} target is not a block node", BranchKind);
  const auto It = BlockIndexByNode.find(Target.ID().Value);
  Require(It != BlockIndexByNode.end(), "Wasm64 {} target node {} is outside the compiled IR", BranchKind, Target.ID().Value);
  return It->second;
}

namespace {
uint32_t FastMemWidth(WasmFastMemKind Kind) {
  switch (Kind) {
  case WasmFastMemKind::Load8:
  case WasmFastMemKind::Store8: return 1;
  case WasmFastMemKind::Load16:
  case WasmFastMemKind::Store16: return 2;
  case WasmFastMemKind::Load32:
  case WasmFastMemKind::Store32: return 4;
  case WasmFastMemKind::Load64:
  case WasmFastMemKind::Store64: return 8;
  case WasmFastMemKind::Load128:
  case WasmFastMemKind::Store128: return 16;
  default: Require(false, "Wasm64 unsupported FastMem helper kind {}", static_cast<uint8_t>(Kind)); return 0;
  }
}

bool FastMemIsLoad(WasmFastMemKind Kind) {
  return static_cast<uint8_t>(Kind) <= static_cast<uint8_t>(WasmFastMemKind::Load128);
}

WasmCompiledInternalHelper BuildFastMemHelper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat) {
  const uint32_t Width = FastMemWidth(Kind);
  const bool IsLoad = FastMemIsLoad(Kind);
  const bool IsVector = (Width == 16);
  const CodeEmitter::ValType ValType = IsVector ? CodeEmitter::ValType::V128 : CodeEmitter::ValType::I64;

  constexpr uint32_t PageCachePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopEnterEC);
  constexpr uint32_t SeqPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopEnterECFillSRA);
  constexpr uint32_t ActiveThreadsPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ExitFunctionEC);
  constexpr uint32_t StripePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTop);
  constexpr uint32_t WriterStatePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ExitFunctionLinker);
  constexpr uint32_t FlatReadPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadStopHandlerSpillSRA);
  constexpr uint32_t FlatWritePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchSyscallHandler);

  auto BranchIfMiss = [](CodeEmitter::FunctionEmitter& Fn, uint32_t Depth, const char* Msg) {
    Fn.If();
    Require(Fn.Br(Depth + 1), Msg);
    Fn.End();
  };

  if (Is32BitFlat) {
    if (IsLoad) {
      // (param 0: i64 addr, param 1: i64 frame) -> (result i64 | v128)
      CodeEmitter::FunctionType Type {{CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}, {ValType}};
      CodeEmitter::FunctionEmitter Fn {
        {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
        {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, ValType}};
      constexpr uint32_t Addr = 0;
      constexpr uint32_t Frame = 1;
      constexpr uint32_t TableOrHostPage = 2;
      constexpr uint32_t SeqPtr = 3;
      constexpr uint32_t Seq1 = 4;
      constexpr uint32_t ResultVal = 5;

      Require(Fn.Block(), "Wasm64 Flat32 load could not open miss block");

      Fn.LocalGet(Frame);
      Require(Fn.I64Load(FlatReadPtrOffset), "Wasm64 Flat32 load could not load FlatReadPtr");
      Fn.LocalTee(TableOrHostPage);
      Fn.I64Eqz();
      Fn.I32Eqz();

      Fn.LocalGet(Frame);
      Require(Fn.I64Load(SeqPtrOffset), "Wasm64 Flat32 load could not load SeqPtr");
      Fn.LocalTee(SeqPtr);
      Fn.I64Eqz();
      Fn.I32Eqz();
      Fn.I32And();

      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
      Fn.I64GeU();
      Fn.I32And();

      Fn.LocalGet(Addr);
      Fn.I64Const(32);
      Fn.I64ShrU();
      Fn.I64Eqz();
      Fn.I32And();

      if (Width > 1) {
        Fn.LocalGet(Addr);
        Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(Width));
        Fn.I64Add();
        Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
        Fn.I64LeU();
        Fn.I32And();
      }

      Fn.I32Eqz();
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 load could not branch on precondition miss");

      Fn.LocalGet(SeqPtr);
      Require(Fn.I64AtomicLoad(0), "Wasm64 Flat32 load could not atomic-load seq1");
      Fn.LocalTee(Seq1);
      Fn.I64Const(1);
      Fn.I64And();
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 load could not branch on odd seq1");

      // HostPage = *(u64*)(FlatReadPtr + ((Addr >> 12) << 3))
      Fn.LocalGet(TableOrHostPage);
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageShift));
      Fn.I64ShrU();
      Fn.I64Const(3);
      Fn.I64Shl();
      Fn.I64Add();
      Require(Fn.I64Load(0), "Wasm64 Flat32 load could not load HostPage");
      Fn.LocalTee(TableOrHostPage);
      Fn.I64Eqz();
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 load could not branch on null HostPage");

      Fn.LocalGet(TableOrHostPage);
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
      Fn.I64And();
      Fn.I64Add();
      switch (Width) {
      case 1: Require(Fn.I64Load8U(0, 0), "Wasm64 Flat32 load8"); break;
      case 2: Require(Fn.I64Load16U(0, 0), "Wasm64 Flat32 load16"); break;
      case 4: Require(Fn.I64Load32U(0, 0), "Wasm64 Flat32 load32"); break;
      case 8: Require(Fn.I64Load(0, 0), "Wasm64 Flat32 load64"); break;
      case 16: Require(Fn.V128Load(0, 0), "Wasm64 Flat32 load128"); break;
      }
      Fn.LocalSet(ResultVal);

      Fn.LocalGet(SeqPtr);
      Require(Fn.I64AtomicLoad(0), "Wasm64 Flat32 load could not atomic-load seq2");
      Fn.LocalGet(Seq1);
      Fn.I64Eq();
      Fn.If();
      Fn.LocalGet(ResultVal);
      Fn.Return();
      Fn.End();

      Fn.End(); // miss

      Fn.LocalGet(Addr);
      Fn.LocalGet(Frame);
      Fn.I32Const(static_cast<int32_t>(Width));
      Fn.Call(FallbackLocalImport);
      Fn.Return();

      const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
      return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size)};
    }

    // Flat32 Store: (param 0: i64 addr, param 1: i64|v128 val, param 2: i64 frame) -> (result void)
    CodeEmitter::FunctionType Type {{CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64}, {}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I32}};
    constexpr uint32_t Addr = 0;
    constexpr uint32_t Val = 1;
    constexpr uint32_t Frame = 2;
    constexpr uint32_t TableOrHostPage = 3;
    constexpr uint32_t SeqPtr = 4;
    constexpr uint32_t Seq1 = 5;
    constexpr uint32_t StripePtr = 6;
    constexpr uint32_t WriterStatePtr = 7;
    constexpr uint32_t IsMT = 8;

    Require(Fn.Block(), "Wasm64 Flat32 store could not open miss block");

    Fn.LocalGet(Frame);
    Require(Fn.I64Load(FlatWritePtrOffset), "Wasm64 Flat32 store could not load FlatWritePtr");
    Fn.LocalTee(TableOrHostPage);
    Fn.I64Eqz();
    Fn.I32Eqz();

    Fn.LocalGet(Frame);
    Require(Fn.I64Load(SeqPtrOffset), "Wasm64 Flat32 store could not load SeqPtr");
    Fn.LocalTee(SeqPtr);
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.I32And();

    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
    Fn.I64GeU();
    Fn.I32And();

    Fn.LocalGet(Addr);
    Fn.I64Const(32);
    Fn.I64ShrU();
    Fn.I64Eqz();
    Fn.I32And();

    if (Width > 1) {
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
      Fn.I64And();
      Fn.I64Const(static_cast<int64_t>(Width));
      Fn.I64Add();
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
      Fn.I64LeU();
      Fn.I32And();
    }

    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 Flat32 store could not branch on precondition miss");

    // IsMT = (ActiveThreadsPtr == 0 || *(u32*)ActiveThreadsPtr > 1) ? 1 : 0
    Fn.I32Const(1);
    Fn.LocalSet(IsMT);
    Fn.LocalGet(Frame);
    Require(Fn.I64Load(ActiveThreadsPtrOffset), "Wasm64 Flat32 store could not load ActiveThreads pointer");
    Fn.LocalTee(StripePtr);
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.If();
      Fn.LocalGet(StripePtr);
      Require(Fn.I32Load(0), "Wasm64 Flat32 store could not load ActiveThreads count");
      Fn.I32Const(1);
      Fn.I32LeU();
      Fn.If();
        Fn.I32Const(0);
        Fn.LocalSet(IsMT);
      Fn.End();
    Fn.End();

    Fn.LocalGet(IsMT);
    Fn.If();
      Fn.LocalGet(Frame);
      Require(Fn.I64Load(StripePtrOffset), "Wasm64 Flat32 store could not load Stripe pointer");
      Fn.LocalTee(StripePtr);
      Fn.I64Eqz();

      Fn.LocalGet(Frame);
      Require(Fn.I64Load(WriterStatePtrOffset), "Wasm64 Flat32 store could not load WriterState pointer");
      Fn.LocalTee(WriterStatePtr);
      Fn.I64Eqz();
      Fn.I32Or();
      BranchIfMiss(Fn, 1, "Wasm64 Flat32 store could not branch on null stripe/writer ptr");

      Fn.LocalGet(StripePtr);
      Fn.I64Const(1);
      Require(Fn.I64AtomicRmw32AddU(0), "Wasm64 Flat32 store could not increment read stripe");
      Fn.Drop();
    Fn.End();

    Require(Fn.Block(), "Wasm64 Flat32 store could not open unlock_miss block");
      Fn.LocalGet(IsMT);
      Fn.If();
        Fn.LocalGet(WriterStatePtr);
        Require(Fn.I64AtomicLoad32U(0), "Wasm64 Flat32 store could not load WriterState");
        Fn.I64Eqz();
        Fn.I32Eqz();
        BranchIfMiss(Fn, 1, "Wasm64 Flat32 store could not branch on active writer");
      Fn.End();

      Fn.LocalGet(SeqPtr);
      Require(Fn.I64AtomicLoad(0), "Wasm64 Flat32 store could not atomic-load seq1");
      Fn.LocalTee(Seq1);
      Fn.I64Const(1);
      Fn.I64And();
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 store could not branch on odd seq1");

      // HostPage = *(u64*)(FlatWritePtr + ((Addr >> 12) << 3))
      Fn.LocalGet(TableOrHostPage);
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageShift));
      Fn.I64ShrU();
      Fn.I64Const(3);
      Fn.I64Shl();
      Fn.I64Add();
      Require(Fn.I64Load(0), "Wasm64 Flat32 store could not load HostPage");
      Fn.LocalTee(TableOrHostPage);
      Fn.I64Eqz();
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 store could not branch on null HostPage");

      Fn.LocalGet(TableOrHostPage);
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
      Fn.I64And();
      Fn.I64Add();
      Fn.LocalGet(Val);
      switch (Width) {
      case 1: Require(Fn.I64Store8(0, 0), "Wasm64 Flat32 store8"); break;
      case 2: Require(Fn.I64Store16(0, 0), "Wasm64 Flat32 store16"); break;
      case 4: Require(Fn.I64Store32(0, 0), "Wasm64 Flat32 store32"); break;
      case 8: Require(Fn.I64Store(0, 0), "Wasm64 Flat32 store64"); break;
      case 16: Require(Fn.V128Store(0, 0), "Wasm64 Flat32 store128"); break;
      }

      Fn.LocalGet(IsMT);
      Fn.If();
        Fn.LocalGet(StripePtr);
        Fn.I64Const(1);
        Require(Fn.I64AtomicRmw32SubU(0), "Wasm64 Flat32 store could not decrement read stripe on hit");
        Fn.Drop();
      Fn.End();
      Fn.Return();
    Fn.End(); // unlock_miss

    Fn.LocalGet(IsMT);
    Fn.If();
      Fn.LocalGet(StripePtr);
      Fn.I64Const(1);
      Require(Fn.I64AtomicRmw32SubU(0), "Wasm64 Flat32 store could not decrement read stripe on miss");
      Fn.Drop();
    Fn.End();

    Fn.End(); // miss

    Fn.LocalGet(Addr);
    Fn.LocalGet(Val);
    Fn.LocalGet(Frame);
    Fn.I32Const(static_cast<int32_t>(Width));
    Fn.Call(FallbackLocalImport);
    Fn.Return();

    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size)};
  }

  if (IsLoad) {
    // (param 0: i64 addr, param 1: i64 frame) -> (result i64 | v128)
    CodeEmitter::FunctionType Type {{CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}, {ValType}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, ValType}};
    constexpr uint32_t Addr = 0;
    constexpr uint32_t Frame = 1;
    constexpr uint32_t CacheOrEntry = 2;
    constexpr uint32_t SeqPtr = 3;
    constexpr uint32_t Seq1 = 4;
    constexpr uint32_t ResultVal = 5;

    Require(Fn.Block(), "Wasm64 FastMem load could not open miss block");

    Fn.LocalGet(Frame);
    Require(Fn.I64Load(PageCachePtrOffset), "Wasm64 FastMem load could not load PageCache pointer");
    Fn.LocalTee(CacheOrEntry);
    Fn.I64Eqz();
    Fn.I32Eqz();

    Fn.LocalGet(Frame);
    Require(Fn.I64Load(SeqPtrOffset), "Wasm64 FastMem load could not load Seq pointer");
    Fn.LocalTee(SeqPtr);
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.I32And();

    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
    Fn.I64GeU();
    Fn.I32And();

    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(Width));
    Fn.I64Add();
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
    Fn.I64LeU();
    Fn.I32And();

    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem load could not branch on precondition miss");

    // seq1 = i64.atomic.load(SeqPtr); check (seq1 & 1) == 0 && PageCache.LocalEpoch == seq1
    Fn.LocalGet(SeqPtr);
    Require(Fn.I64AtomicLoad(0), "Wasm64 FastMem load could not atomic-load seq1");
    Fn.LocalTee(Seq1);
    Fn.I64Const(1);
    Fn.I64And();
    Fn.I64Eqz();

    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I64Load(offsetof(WasmMemoryPageCache, LocalEpoch)), "Wasm64 FastMem load could not load LocalEpoch");
    Fn.LocalGet(Seq1);
    Fn.I64Eq();
    Fn.I32And();

    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem load could not branch on seq1/epoch mismatch");

    // EntryPtr = PageCachePtr + offsetof(Entries) + (((addr >> 12) & 4095) * sizeof(Entry))
    Fn.LocalGet(CacheOrEntry);
    Fn.I64Const(static_cast<int64_t>(offsetof(WasmMemoryPageCache, Entries)));
    Fn.I64Add();
    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageShift));
    Fn.I64ShrU();
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageCacheSize - 1));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(sizeof(WasmMemoryPageCacheEntry)));
    Fn.I64Mul();
    Fn.I64Add();
    Fn.LocalTee(CacheOrEntry);

    // Check EntryEpoch == (u32)seq1 && GuestPage == (addr & ~4095) && (Perms & 1) != 0
    Require(Fn.I32Load(offsetof(WasmMemoryPageCacheEntry, EntryEpoch)), "Wasm64 FastMem load could not load EntryEpoch");
    Fn.LocalGet(Seq1);
    Fn.I32WrapI64();
    Fn.I32Eq();

    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I64Load(offsetof(WasmMemoryPageCacheEntry, GuestPage)), "Wasm64 FastMem load could not load GuestPage");
    Fn.LocalGet(Addr);
    Fn.I64Const(~static_cast<int64_t>(WasmMemoryPageMask));
    Fn.I64And();
    Fn.I64Eq();
    Fn.I32And();

    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I32Load(offsetof(WasmMemoryPageCacheEntry, Perms)), "Wasm64 FastMem load could not load Perms");
    Fn.I32Const(1);
    Fn.I32And();
    Fn.I32Eqz();
    Fn.I32Eqz();
    Fn.I32And();

    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem load could not branch on entry miss");

    // HostAddr = Entry.HostPage + (addr & 4095)
    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I64Load(offsetof(WasmMemoryPageCacheEntry, HostPage)), "Wasm64 FastMem load could not load HostPage");
    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
    Fn.I64And();
    Fn.I64Add();
    switch (Width) {
    case 1: Require(Fn.I64Load8U(0, 0), "Wasm64 FastMem load8"); break;
    case 2: Require(Fn.I64Load16U(0, 0), "Wasm64 FastMem load16"); break;
    case 4: Require(Fn.I64Load32U(0, 0), "Wasm64 FastMem load32"); break;
    case 8: Require(Fn.I64Load(0, 0), "Wasm64 FastMem load64"); break;
    case 16: Require(Fn.V128Load(0, 0), "Wasm64 FastMem load128"); break;
    }
    Fn.LocalSet(ResultVal);

    // Seqlock validation: if (i64.atomic.load(SeqPtr) == seq1) return ResultVal;
    Fn.LocalGet(SeqPtr);
    Require(Fn.I64AtomicLoad(0), "Wasm64 FastMem load could not atomic-load seq2");
    Fn.LocalGet(Seq1);
    Fn.I64Eq();
    Fn.If();
    Fn.LocalGet(ResultVal);
    Fn.Return();
    Fn.End();

    Fn.End(); // miss

    Fn.LocalGet(Addr);
    Fn.LocalGet(Frame);
    Fn.I32Const(static_cast<int32_t>(Width));
    Fn.Call(FallbackLocalImport);
    Fn.Return();

    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size)};
  }

  // Store: (param 0: i64 addr, param 1: i64|v128 val, param 2: i64 frame) -> (result void)
  CodeEmitter::FunctionType Type {{CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64}, {}};
  CodeEmitter::FunctionEmitter Fn {
    {CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64},
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I32}};
  constexpr uint32_t Addr = 0;
  constexpr uint32_t Val = 1;
  constexpr uint32_t Frame = 2;
  constexpr uint32_t CacheOrEntry = 3;
  constexpr uint32_t SeqPtr = 4;
  constexpr uint32_t Seq1 = 5;
  constexpr uint32_t StripePtr = 6;
  constexpr uint32_t WriterStatePtr = 7;
  constexpr uint32_t IsMT = 8;

  Require(Fn.Block(), "Wasm64 FastMem store could not open miss block");

  Fn.LocalGet(Frame);
  Require(Fn.I64Load(PageCachePtrOffset), "Wasm64 FastMem store could not load PageCache pointer");
  Fn.LocalTee(CacheOrEntry);
  Fn.I64Eqz();
  Fn.I32Eqz();

  Fn.LocalGet(Frame);
  Require(Fn.I64Load(SeqPtrOffset), "Wasm64 FastMem store could not load Seq pointer");
  Fn.LocalTee(SeqPtr);
  Fn.I64Eqz();
  Fn.I32Eqz();
  Fn.I32And();

  Fn.LocalGet(Addr);
  Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
  Fn.I64GeU();
  Fn.I32And();

  Fn.LocalGet(Addr);
  Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
  Fn.I64And();
  Fn.I64Const(static_cast<int64_t>(Width));
  Fn.I64Add();
  Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
  Fn.I64LeU();
  Fn.I32And();

  Fn.I32Eqz();
  BranchIfMiss(Fn, 0, "Wasm64 FastMem store could not branch on precondition miss");

  // IsMT = (ActiveThreadsPtr == 0 || *(u32*)ActiveThreadsPtr > 1) ? 1 : 0
  Fn.I32Const(1);
  Fn.LocalSet(IsMT);
  Fn.LocalGet(Frame);
  Require(Fn.I64Load(ActiveThreadsPtrOffset), "Wasm64 FastMem store could not load ActiveThreads pointer");
  Fn.LocalTee(StripePtr);
  Fn.I64Eqz();
  Fn.I32Eqz();
  Fn.If();
    Fn.LocalGet(StripePtr);
    Require(Fn.I32Load(0), "Wasm64 FastMem store could not load ActiveThreads count");
    Fn.I32Const(1);
    Fn.I32LeU();
    Fn.If();
      Fn.I32Const(0);
      Fn.LocalSet(IsMT);
    Fn.End();
  Fn.End();

  Fn.LocalGet(IsMT);
  Fn.If();
    Fn.LocalGet(Frame);
    Require(Fn.I64Load(StripePtrOffset), "Wasm64 FastMem store could not load Stripe pointer");
    Fn.LocalTee(StripePtr);
    Fn.I64Eqz();

    Fn.LocalGet(Frame);
    Require(Fn.I64Load(WriterStatePtrOffset), "Wasm64 FastMem store could not load WriterState pointer");
    Fn.LocalTee(WriterStatePtr);
    Fn.I64Eqz();
    Fn.I32Or();
    BranchIfMiss(Fn, 1, "Wasm64 FastMem store could not branch on null stripe/writer ptr");

    Fn.LocalGet(StripePtr);
    Fn.I64Const(1);
    Require(Fn.I64AtomicRmw32AddU(0), "Wasm64 FastMem store could not increment read stripe");
    Fn.Drop();
  Fn.End();

  Require(Fn.Block(), "Wasm64 FastMem store could not open unlock_miss block");
    Fn.LocalGet(IsMT);
    Fn.If();
      Fn.LocalGet(WriterStatePtr);
      Require(Fn.I64AtomicLoad32U(0), "Wasm64 FastMem store could not load WriterState");
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 FastMem store could not branch on active writer");
    Fn.End();

    Fn.LocalGet(SeqPtr);
    Require(Fn.I64AtomicLoad(0), "Wasm64 FastMem store could not atomic-load seq1");
    Fn.LocalTee(Seq1);
    Fn.I64Const(1);
    Fn.I64And();
    Fn.I64Eqz();

    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I64Load(offsetof(WasmMemoryPageCache, LocalEpoch)), "Wasm64 FastMem store could not load LocalEpoch");
    Fn.LocalGet(Seq1);
    Fn.I64Eq();
    Fn.I32And();

    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem store could not branch on seq1/epoch miss");

    // Compute EntryPtr into CacheOrEntry
    Fn.LocalGet(CacheOrEntry);
    Fn.I64Const(static_cast<int64_t>(offsetof(WasmMemoryPageCache, Entries)));
    Fn.I64Add();
    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageShift));
    Fn.I64ShrU();
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageCacheSize - 1));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(sizeof(WasmMemoryPageCacheEntry)));
    Fn.I64Mul();
    Fn.I64Add();
    Fn.LocalTee(CacheOrEntry);

    Require(Fn.I32Load(offsetof(WasmMemoryPageCacheEntry, EntryEpoch)), "Wasm64 FastMem store could not load EntryEpoch");
    Fn.LocalGet(Seq1);
    Fn.I32WrapI64();
    Fn.I32Eq();

    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I64Load(offsetof(WasmMemoryPageCacheEntry, GuestPage)), "Wasm64 FastMem store could not load GuestPage");
    Fn.LocalGet(Addr);
    Fn.I64Const(~static_cast<int64_t>(WasmMemoryPageMask));
    Fn.I64And();
    Fn.I64Eq();
    Fn.I32And();

    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I32Load(offsetof(WasmMemoryPageCacheEntry, Perms)), "Wasm64 FastMem store could not load Perms");
    Fn.I32Const(2); // Write
    Fn.I32And();
    Fn.I32Eqz();
    Fn.I32Eqz();
    Fn.I32And();

    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem store could not branch on entry miss");

    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I64Load(offsetof(WasmMemoryPageCacheEntry, HostPage)), "Wasm64 FastMem store could not load HostPage");
    Fn.LocalGet(Addr);
    Fn.I64Const(static_cast<int64_t>(WasmMemoryPageMask));
    Fn.I64And();
    Fn.I64Add();
    Fn.LocalGet(Val);
    switch (Width) {
    case 1: Require(Fn.I64Store8(0, 0), "Wasm64 FastMem store8"); break;
    case 2: Require(Fn.I64Store16(0, 0), "Wasm64 FastMem store16"); break;
    case 4: Require(Fn.I64Store32(0, 0), "Wasm64 FastMem store32"); break;
    case 8: Require(Fn.I64Store(0, 0), "Wasm64 FastMem store64"); break;
    case 16: Require(Fn.V128Store(0, 0), "Wasm64 FastMem store128"); break;
    }

    Fn.LocalGet(IsMT);
    Fn.If();
      Fn.LocalGet(StripePtr);
      Fn.I64Const(1);
      Require(Fn.I64AtomicRmw32SubU(0), "Wasm64 FastMem store could not decrement read stripe on hit");
      Fn.Drop();
    Fn.End();
    Fn.Return();
  Fn.End(); // unlock_miss

  Fn.LocalGet(IsMT);
  Fn.If();
    Fn.LocalGet(StripePtr);
    Fn.I64Const(1);
    Require(Fn.I64AtomicRmw32SubU(0), "Wasm64 FastMem store could not decrement read stripe on miss");
    Fn.Drop();
  Fn.End();

  Fn.End(); // miss

  Fn.LocalGet(Addr);
  Fn.LocalGet(Val);
  Fn.LocalGet(Frame);
  Fn.I32Const(static_cast<int32_t>(Width));
  Fn.Call(FallbackLocalImport);
  Fn.Return();

  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size)};
}
} // namespace

void EmitTailExitSequence(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask,
                          const WasmSystemImports* SystemImports, WasmImportTracker* ImportTracker) {
  EmitMaterializeGuestRegisters(Function, Mask);
  if (SystemImports && SystemImports->ResolveTailTarget && SystemImports->TailBlockType) {
    // Skip FEXWasmResolveTailTarget when the cooperative dispatch budget is
    // exhausted; the outer dispatcher will handle signals and re-arm budget.
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at tail exit");
    Function.If();

    // Inline WasmTailCache probe:
    //   WasmScratchLocal0 = TailCachePtr (Pointers.L2Pointer), then Slot on hit
    //   WasmScratchLocal1 = GlobalTailEpochPtr, then CacheKey
    //   WasmScratchLocal2 = EntryPtr
    Require(Function.Block(), "Wasm64 could not open TailCache miss block");
    constexpr uint32_t TailCachePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.L2Pointer);
    constexpr uint32_t GlobalTailEpochPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.MonoBackpatcherWrite);
    constexpr uint32_t CompatTagOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadPauseHandlerSpillSRA);
    constexpr uint32_t ExpectedCsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopFillSRA);
    constexpr uint32_t CsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.cs_idx);
    constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache pointer at tail exit");
    Function.LocalTee(WasmScratchLocal0);
    Function.I64Eqz();
    Function.I32Eqz();

    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load16U(CsIdxOffset), "Wasm64 could not load cs_idx at tail exit");
    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load(ExpectedCsIdxOffset), "Wasm64 could not load expected cs_idx at tail exit");
    Function.I32Eq();
    Function.I32And();

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
    Function.LocalTee(WasmScratchLocal1);
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();

    Function.I32Eqz();
    Function.If();
    Require(Function.Br(1), "Wasm64 could not branch on TailCache precondition miss");
    Function.End();

    // Check *(u64*)(TailCachePtr + LocalEpoch) == *(u64*)GlobalTailEpochPtr
    Function.LocalGet(WasmScratchLocal0);
    Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load TailCache LocalEpoch");
    Function.LocalGet(WasmScratchLocal1);
    Require(Function.I64Load(0), "Wasm64 could not load global TailCache epoch");
    Function.I64Ne();
    Function.If();
    Require(Function.Br(1), "Wasm64 could not branch on TailCache epoch mismatch");
    Function.End();

    // CacheKey = State.rip | Compat32Tag
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(RipOffset), "Wasm64 could not load RIP at tail exit");
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(CompatTagOffset), "Wasm64 could not load compat32 tag at tail exit");
    Function.I64Or();
    Function.LocalTee(WasmScratchLocal1);

    // Mixed = CacheKey ^ (CacheKey >> 12) ^ (CacheKey >> 24) ^ (CacheKey >> 52)
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(12);
    Function.I64ShrU();
    Function.I64Xor();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(24);
    Function.I64ShrU();
    Function.I64Xor();
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(52);
    Function.I64ShrU();
    Function.I64Xor();
    Function.I64Const(static_cast<int64_t>(WasmTailCacheSize - 1));
    Function.I64And();
    Function.I64Const(static_cast<int64_t>(sizeof(WasmTailCacheEntry)));
    Function.I64Mul();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Add();
    Function.I64Const(static_cast<int64_t>(offsetof(WasmTailCache, Entries)));
    Function.I64Add();
    Function.LocalTee(WasmScratchLocal2);

    // Check Entry.Epoch == (u32)LocalEpoch && Entry.GuestRIP == CacheKey && Entry.Slot != 0
    Require(Function.I32Load(offsetof(WasmTailCacheEntry, Epoch)), "Wasm64 could not load TailCache entry epoch");
    Function.LocalGet(WasmScratchLocal0);
    Require(Function.I32Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load TailCache LocalEpoch32");
    Function.I32Eq();

    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Load(offsetof(WasmTailCacheEntry, GuestRIP)), "Wasm64 could not load TailCache entry GuestRIP");
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Eq();
    Function.I32And();

    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Load(offsetof(WasmTailCacheEntry, Slot)), "Wasm64 could not load TailCache entry Slot");
    Function.LocalTee(WasmScratchLocal0);
    Function.I64Eqz();
    Function.I32Eqz();
    Function.I32And();

    Function.I32Eqz();
    Function.If();
    Require(Function.Br(1), "Wasm64 could not branch on TailCache entry miss");
    Function.End();

    // HIT: decrement CooperativeDispatchBudget and return_call_indirect directly to Slot.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load(BudgetOffset), "Wasm64 could not load cooperative dispatch budget for decrement");
    Function.I32Const(1);
    Function.I32Sub();
    Require(Function.I32Store(BudgetOffset), "Wasm64 could not store decremented cooperative dispatch budget");
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal0);
    Function.ReturnCallIndirect(*SystemImports->TailBlockType);

    Function.End(); // TailCache miss

    // The resolver sees the materialized successor state. Zero leaves
    // dispatch to the outer loop, and a hit returns a table64 index.
    Function.LocalGet(WasmStateParameter);
    const uint32_t ResolveImport =
      ImportTracker != nullptr ? ImportTracker->Map(*SystemImports->ResolveTailTarget) : *SystemImports->ResolveTailTarget;
    Function.Call(ResolveImport);
    Function.LocalTee(WasmScratchLocal0);
    Function.I64Eqz();
    Function.I32Eqz();
    Function.If();
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal0);
    Function.ReturnCallIndirect(*SystemImports->TailBlockType);
    Function.End();

    Function.End();
  }
  Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
  Function.Return();
}
} // namespace FEXCore::CPU::Wasm64

namespace FEXCore::CPU {
Wasm64IRCompileResult CompileWasm64IR(const IR::IRListView& IR, uint64_t Entry, bool CheckTF, std::optional<uint32_t> ThunkImport,
                                      const WasmSystemImports& SystemImports, IR::OpSize GuestAddressSize) {
  using namespace Wasm64;
  Require(IR.PostRA(), "Wasm64 JIT requires register-allocated IR");
  Require(GuestAddressSize == IR::OpSize::i32Bit || GuestAddressSize == IR::OpSize::i64Bit,
          "Wasm64 JIT requires a 32-bit or 64-bit guest address size");
  const auto* IRHeader = IR.GetHeader();
  Require(IRHeader != nullptr, "Wasm64 JIT received null IR header");
  const uint32_t ExpectedBlockCount = IRHeader->BlockCount;
  Require(ExpectedBlockCount != 0, "Wasm64 JIT received no IR blocks");

  struct CompileBlock {
    IR::Ref Node;
    IR::NodeID NodeID;
    const IR::IROp_CodeBlock* Header;
  };
  fextl::vector<CompileBlock> Blocks;
  Blocks.reserve(ExpectedBlockCount);
  fextl::unordered_map<uint32_t, uint32_t> BlockIndexByNode;
  BlockIndexByNode.reserve(ExpectedBlockCount);
  fextl::vector<uint64_t> GuestEntries;
  GuestEntries.reserve(ExpectedBlockCount);
  uint32_t EntryBlockIndex = std::numeric_limits<uint32_t>::max();
  for (auto [Node, Header] : IR.GetBlocks()) {
    (void)Header;
    const auto* Block = IR.GetOp<IR::IROp_CodeBlock>(Node);
    Require(Block != nullptr, "Wasm64 JIT encountered null code block header");
    Require(Block->GuestEntryOffset <= std::numeric_limits<uint64_t>::max() - Entry,
            "Wasm64 guest block entrypoint overflows for offset {}", Block->GuestEntryOffset);
    Require(Blocks.size() < std::numeric_limits<uint32_t>::max(), "Wasm64 IR block count overflows uint32_t");

    const uint32_t Index = static_cast<uint32_t>(Blocks.size());
    const IR::NodeID NodeID = IR.WrapNode(Node).ID();
    const auto [It, Inserted] = BlockIndexByNode.emplace(NodeID.Value, Index);
    (void)It;
    Require(Inserted, "Wasm64 IR contains duplicate block node ID {}", NodeID.Value);
    Blocks.push_back({Node, NodeID, Block});

    // This is the same externally callable entry set published by the native
    // JIT. GuestBlockBoundary alone does not make a block a valid entry.
    if (Block->EntryPoint) {
      GuestEntries.push_back(Entry + Block->GuestEntryOffset);
      if (Block->GuestEntryOffset == 0) {
        Require(EntryBlockIndex == std::numeric_limits<uint32_t>::max(), "Wasm64 IR contains multiple blocks at the original Compile Entry");
        EntryBlockIndex = Index;
      }
    }
  }
  Require(Blocks.size() == ExpectedBlockCount, "Wasm64 IR block count mismatch: header={}, iterated={}", ExpectedBlockCount, Blocks.size());
  Require(EntryBlockIndex != std::numeric_limits<uint32_t>::max(), "Wasm64 IR has no block at the original Compile Entry");

  const uint64_t GuestEntry = Entry;

  fextl::vector<CodeEmitter::ValType> Locals;
  Locals.reserve(WasmGPRLocalCount + GuestFixedRegisterCount + WasmScratchLocalCount +
                 WasmFPRLocalCount + Wasm64FixedFPRCount + 3u + WasmFPRHighLocalCount + 4u);
  for (uint32_t Index = 0; Index < WasmGPRLocalCount + GuestFixedRegisterCount + WasmScratchLocalCount; ++Index) {
    Locals.push_back(CodeEmitter::ValType::I64);
  }
  for (uint32_t Index = 0; Index < WasmFPRLocalCount + Wasm64FixedFPRCount; ++Index) {
    Locals.push_back(CodeEmitter::ValType::V128);
  }
  Locals.push_back(CodeEmitter::ValType::V128); // Guest-memory helper result.
  // Lowering helpers share two dedicated vector temporaries. Keep their local
  // indices valid for every opcode, including newly added lowering paths.
  Locals.push_back(CodeEmitter::ValType::V128);
  Locals.push_back(CodeEmitter::ValType::V128);
  for (uint32_t Index = 0; Index < WasmFPRHighLocalCount; ++Index) {
    Locals.push_back(CodeEmitter::ValType::V128);
  }
  Locals.push_back(CodeEmitter::ValType::I64);  // WasmMemFastAddrLocal
  Locals.push_back(CodeEmitter::ValType::I64);  // WasmMemFastValLocal
  Locals.push_back(CodeEmitter::ValType::I64);  // WasmMemFastPtrLocal
  Locals.push_back(CodeEmitter::ValType::V128); // WasmMemFastVecLocal
  Locals.push_back(CodeEmitter::ValType::I32);  // WasmNZCVLocal
  SpillLocalMap SpillLocals;
  GuestRegisterMask UsedRegisters {0u, false, false, false, 0u};
  auto MarkPhysicalRegister = [&](IR::PhysicalRegister Register) {
    if (Register.AsRegClass() == IR::RegClass::GPRFixed) {
      if (Register.Reg < GuestGPRCount) {
        UsedRegisters.GPRMask |= (1u << Register.Reg);
      } else if (Register.Reg == GuestPFRegister) {
        UsedRegisters.PF = true;
      } else if (Register.Reg == GuestAFRegister) {
        UsedRegisters.AF = true;
      }
    } else if (Register.AsRegClass() == IR::RegClass::FPRFixed) {
      if (Register.Reg < XMMRegisterCount) {
        UsedRegisters.XMMMask |= (1u << Register.Reg);
      }
    }
  };
  auto MarkContextOverlap = [&](uint32_t Offset, uint64_t Bytes) {
    const uint64_t Start = Offset;
    const uint64_t End = Start + Bytes;
    constexpr uint64_t GPRStart = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
    for (uint32_t Register = 0; Register < GuestGPRCount; ++Register) {
      const uint64_t RegStart = GPRStart + Register * sizeof(uint64_t);
      if (Start < RegStart + sizeof(uint64_t) && RegStart < End) {
        UsedRegisters.GPRMask |= (1u << Register);
      }
    }
    constexpr uint64_t PFStart = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
    constexpr uint64_t AFStart = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
    constexpr uint64_t NZCVStart = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
    if ((Start < PFStart + sizeof(uint32_t) && PFStart < End) ||
        (Start < AFStart + sizeof(uint32_t) && AFStart < End)) {
      UsedRegisters.PF = true;
      UsedRegisters.AF = true;
    }
    if (Start < NZCVStart + sizeof(uint32_t) && NZCVStart < End) {
      UsedRegisters.NZCV = true;
    }
    constexpr uint64_t XMMStart = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data);
    constexpr uint64_t XMMEnd = XMMStart + XMMRegisterCount * VectorRegisterBytes;
    if (Start < XMMEnd && XMMStart < End) {
      UsedRegisters.XMMMask = 0xFFFFu;
    }
  };
  uint32_t ExitFunctionCount = 0;
  for (const auto& Block : Blocks) {
    for (auto [CodeNode, IROp] : IR.GetCode(Block.Node)) {
      if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
        ++ExitFunctionCount;
      }
      if (IR::GetHasDest(IROp->Op)) {
        MarkPhysicalRegister(IR::PhysicalRegister(CodeNode));
      }
      const uint8_t NumArgs = IR::GetRAArgs(IROp->Op);
      for (uint8_t ArgIdx = 0; ArgIdx < NumArgs; ++ArgIdx) {
        const auto Arg = IROp->Args[ArgIdx];
        if (Arg.IsInvalid()) {
          continue;
        }
        if (Arg.IsImmediate()) {
          MarkPhysicalRegister(IR::PhysicalRegister(Arg));
        } else {
          const auto* ArgHeader = IR.GetOp<IR::IROp_Header>(Arg);
          if (ArgHeader->Op != IR::IROps::OP_INLINECONSTANT && ArgHeader->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
            MarkPhysicalRegister(IR::PhysicalRegister(IR.GetNode(Arg)));
          }
        }
      }
      switch (IROp->Op) {
      case IR::IROps::OP_LOADREGISTER: {
        const auto* Op = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
        if (Op->Class == IR::RegClass::GPR && Op->Reg < GuestGPRCount) {
          UsedRegisters.GPRMask |= (1u << Op->Reg);
        } else if ((Op->Class == IR::RegClass::FPR || Op->Class == IR::RegClass::FPRFixed) && Op->Reg < XMMRegisterCount) {
          UsedRegisters.XMMMask |= (1u << Op->Reg);
        }
        break;
      }
      case IR::IROps::OP_LOADPF:
      case IR::IROps::OP_STOREPF: UsedRegisters.PF = true; break;
      case IR::IROps::OP_LOADAF:
      case IR::IROps::OP_STOREAF: UsedRegisters.AF = true; break;
      case IR::IROps::OP_LOADNZCV:
      case IR::IROps::OP_STORENZCV:
      case IR::IROps::OP_CONDJUMP:
      case IR::IROps::OP_CONDADDNZCV:
      case IR::IROps::OP_CONDSUBNZCV:
      case IR::IROps::OP_SELECT:
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_NZCVSELECTINCREMENT:
      case IR::IROps::OP_NZCVSELECTV:
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_SUBNZCV:
      case IR::IROps::OP_ADC:
      case IR::IROps::OP_SBB:
      case IR::IROps::OP_ADCZERO:
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_ADCZEROWITHFLAGS:
      case IR::IROps::OP_ADCNZCV:
      case IR::IROps::OP_SBBNZCV:
      case IR::IROps::OP_CARRYINVERT:
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_TESTZ:
      case IR::IROps::OP_CMPPAIRZ:
      case IR::IROps::OP_ANDWITHFLAGS:
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS:
      case IR::IROps::OP_FCMP:
      case IR::IROps::OP_AXFLAG:
      case IR::IROps::OP_RDRAND: UsedRegisters.NZCV = true; break;
      case IR::IROps::OP_MEMCPY:
      case IR::IROps::OP_WASMREPMEMCPY32:
        UsedRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_RSI) | (1u << FEXCore::X86State::REG_RDI);
        break;
      case IR::IROps::OP_LOADCONTEXT:
      case IR::IROps::OP_STORECONTEXT: {
        const uint32_t Offset = IROp->Op == IR::IROps::OP_LOADCONTEXT
          ? IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Offset
          : IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Offset;
        MarkContextOverlap(Offset, 32);
        break;
      }
      case IR::IROps::OP_LOADCONTEXTPAIR:
      case IR::IROps::OP_STORECONTEXTPAIR: {
        const uint32_t Offset = IROp->Op == IR::IROps::OP_LOADCONTEXTPAIR
          ? IR.GetOp<IR::IROp_LoadContextPair>(CodeNode)->Offset
          : IR.GetOp<IR::IROp_StoreContextPair>(CodeNode)->Offset;
        MarkContextOverlap(Offset, 32);
        break;
      }
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED: {
        const uint32_t BaseOffset = IROp->Op == IR::IROps::OP_LOADCONTEXTINDEXED
          ? IR.GetOp<IR::IROp_LoadContextIndexed>(CodeNode)->BaseOffset
          : IR.GetOp<IR::IROp_StoreContextIndexed>(CodeNode)->BaseOffset;
        if (BaseOffset < offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data) + XMMRegisterCount * VectorRegisterBytes) {
          UsedRegisters = GuestRegisterMask::All();
        }
        break;
      }
      case IR::IROps::OP_CONTEXTCLEAR:
      case IR::IROps::OP_THUNK: UsedRegisters = GuestRegisterMask::All(); break;
      default: break;
      }

      uint32_t Slot;
      IR::RegClass Class;
      if (IROp->Op == IR::IROps::OP_SPILLREGISTER) {
        const auto* Spill = IR.GetOp<IR::IROp_SpillRegister>(CodeNode);
        Slot = Spill->Slot;
        Class = Spill->Class;
      } else if (IROp->Op == IR::IROps::OP_FILLREGISTER) {
        const auto* Fill = IR.GetOp<IR::IROp_FillRegister>(CodeNode);
        Slot = Fill->Slot;
        Class = Fill->Class;
      } else {
        continue;
      }
      Require(Class == IR::RegClass::GPR || Class == IR::RegClass::FPR, "Wasm64 spill slot has an unsupported register class");
      const bool Vector = Class == IR::RegClass::FPR;
      if (Vector) {
        Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 vector spills require 128-bit values");
      } else {
        (void)ScalarSize(IROp->Size);
      }
      Require(Locals.size() < std::numeric_limits<uint32_t>::max(), "Wasm64 spill local index overflows");
      const uint32_t Local = static_cast<uint32_t>(Locals.size()) + 1;
      if (SpillLocals.emplace(SpillLocalKey(Slot, Class), Local).second) {
        Locals.push_back(Vector ? CodeEmitter::ValType::V128 : CodeEmitter::ValType::I64);
      }
    }
  }
  WasmImportTracker ImportTracker;
  WasmFastMemTracker FastMem;
  CodeEmitter::FunctionEmitter Function {{CodeEmitter::ValType::I64}, std::move(Locals)};

  EmitRestoreGuestRegisters(Function, UsedRegisters);

  if (GuestEntries.size() == 1) {
    Function.I64Const(std::bit_cast<int64_t>(GuestEntry));
    Function.LocalSet(WasmActiveGuestRIPLocal);
    Function.I64Const(EntryBlockIndex);
    Function.LocalSet(WasmBlockIndexLocal);
  } else {
    std::sort(GuestEntries.begin(), GuestEntries.end());
    Require(std::adjacent_find(GuestEntries.begin(), GuestEntries.end()) == GuestEntries.end(),
            "Wasm64 IR contains duplicate guest entry addresses");

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(offsetof(FEXCore::Core::CpuStateFrame, State.rip), 3), "Wasm64 could not load the saved guest RIP");
    Function.LocalSet(WasmActiveGuestRIPLocal);
    Function.Block();
    for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
      const auto* Header = Blocks[BlockIndex].Header;
      if (!Header->EntryPoint) {
        continue;
      }
      Function.LocalGet(WasmActiveGuestRIPLocal);
      Function.I64Const(std::bit_cast<int64_t>(GuestEntry + Header->GuestEntryOffset));
      Function.I64Eq();
      Function.If();
      Function.I64Const(BlockIndex);
      Function.LocalSet(WasmBlockIndexLocal);
      Require(Function.Br(1), "Wasm64 could not select guest entry block {}", BlockIndex);
      Function.End();
    }
    // Do not dispatch internal IR blocks, or default to the original entry
    // when a stale caller supplies an address outside this compilation.
    Function.Unreachable();
    Function.End();
  }
  // Multi-exit functions share one materialize + budget-check + tail-resolve
  // epilogue; each Op_ExitFunction stores NewRIP and branches here.
  uint32_t SharedTailExitDepth = 0;
  if (ExitFunctionCount >= 2) {
    Function.Block();
    SharedTailExitDepth = Function.CurrentControlDepth();
  }
  // Invalidation exits carry EntryToInvalidate (i64) to a single shared cold
  // materialize + RIP publish + invalidate helper + Continue return epilogue.
  uint32_t SharedInvalidateExitDepth = 0;
  if (SystemImports.InvalidateCode.has_value()) {
    Function.Block(CodeEmitter::ValType::I64);
    SharedInvalidateExitDepth = Function.CurrentControlDepth();
  }
  // Cold exits carry only their reason to the common spill and RIP publish.
  // Every guest register remains in its local until that block is reached.
  Function.Block(CodeEmitter::ValType::I64);
  const auto SharedColdExitDepth = Function.CurrentControlDepth();
  Function.Loop();
  const auto DispatchLoopDepth = Function.CurrentControlDepth();

  // Bound structured nesting for large translations. Each table target exits
  // to the corresponding IR body, and only the default reaches the trap.
  constexpr uint32_t MaxTableBlocks = 512;
  const bool UseDispatchTable = Blocks.size() > 1 && Blocks.size() <= MaxTableBlocks;
  if (UseDispatchTable) {
    Function.Block();
    fextl::vector<uint32_t> Depths;
    Depths.reserve(Blocks.size());
    for (uint32_t Depth = 0; Depth < Blocks.size(); ++Depth) {
      Function.Block();
      Depths.push_back(Depth);
    }
    Function.LocalGet(WasmBlockIndexLocal);
    Function.I32WrapI64();
    Require(Function.BrTable(std::span<const uint32_t>{Depths}, static_cast<uint32_t>(Depths.size())),
            "Wasm64 could not encode the IR dispatch table");
  }

  for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
    const auto& Block = Blocks[BlockIndex];
    if (UseDispatchTable) {
      Function.End();
    } else {
      Function.LocalGet(WasmBlockIndexLocal);
      Function.I64Const(BlockIndex);
      Function.I64Eq();
      Function.If();
    }

    LoweringContext Context {Function, IR, GuestEntry, ThunkImport, BlockIndexByNode};
    Context.SpillLocals = &SpillLocals;
    Context.SystemImports = &SystemImports;
    Context.CurrentGuestRIP = GuestEntry + Block.Header->GuestEntryOffset;
    Context.SharedColdExitDepth = SharedColdExitDepth;
    Context.SharedInvalidateExitDepth = SharedInvalidateExitDepth;
    Context.SharedTailExitDepth = SharedTailExitDepth;
    Context.DispatchLoopDepth = DispatchLoopDepth;
    Context.GuestAddressSize = GuestAddressSize;
    Context.UsedRegisters = UsedRegisters;
    Context.ImportTracker = &ImportTracker;
    Context.FastMem = &FastMem;
    if (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary) {
      Function.I64Const(std::bit_cast<int64_t>(Context.CurrentGuestRIP));
      Function.LocalSet(WasmActiveGuestRIPLocal);
      EmitDispatchBudgetCheck(Context, Context.CurrentGuestRIP);
      if (CheckTF && Block.Header->EntryPoint) {
        EmitSingleStepEntryCheck(Context);
      }
    }
    for (auto [CodeNode, IROp] : IR.GetCode(Block.Node)) {
      if (Context.SawTerminator) {
        // FEX may append unreachable fallback operations after a terminator.
        // Ignore only the tail of this block; later blocks still compile.
        break;
      }

      switch (IROp->Op) {
      case IR::IROps::OP_BEGINBLOCK:
      case IR::IROps::OP_ENDBLOCK:
      // InvalidateFlags is a pass-liveness marker with JITDispatchOverride=NoOp
      // in the shared IR contract. It marks selected flag values as undefined.
      case IR::IROps::OP_INVALIDATEFLAGS: break;
      case IR::IROps::OP_GUESTOPCODE: {
        const auto* Marker = IR.GetOp<IR::IROp_GuestOpcode>(CodeNode);
        Require(Marker != nullptr, "Wasm64 GuestOpcode marker missing payload");
        Require(Marker->GuestEntryOffset <= std::numeric_limits<uint64_t>::max() - GuestEntry, "Wasm64 instruction RIP overflows");
        Context.CurrentGuestRIP = GuestEntry + Marker->GuestEntryOffset;
        Function.I64Const(std::bit_cast<int64_t>(Context.CurrentGuestRIP));
        Function.LocalSet(WasmActiveGuestRIPLocal);
        break;
      }
      case IR::IROps::OP_INLINECONSTANT:
      case IR::IROps::OP_INLINEENTRYPOINTOFFSET: break;
      case IR::IROps::OP_CONSTANT: Context.Op_Constant(CodeNode, IROp); break;
      case IR::IROps::OP_ENTRYPOINTOFFSET: Context.Op_EntrypointOffset(CodeNode, IROp); break;
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_NZCVSELECTINCREMENT:
      case IR::IROps::OP_SELECT: Context.Op_ConditionalSelect(CodeNode, IROp); break;
      case IR::IROps::OP_NZCVSELECTV: EmitVectorConditionalSelect(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CONDADDNZCV:
      case IR::IROps::OP_CONDSUBNZCV: EmitConditionalFlags(Context, CodeNode, IROp); break;
      case IR::IROps::OP_LOADREGISTER:
        if (IR.GetOp<IR::IROp_LoadRegister>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_LoadRegister(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_LOADPF:
      case IR::IROps::OP_LOADAF: Context.Op_LoadFlag(CodeNode, IROp); break;
      case IR::IROps::OP_STOREREGISTER:
        if (IR::PhysicalRegister(CodeNode).AsRegClass() == IR::RegClass::FPRFixed) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_StoreRegister(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_STOREPF:
      case IR::IROps::OP_STOREAF: Context.Op_StoreFlag(CodeNode, IROp); break;
      case IR::IROps::OP_LOADCONTEXTPAIR:
      case IR::IROps::OP_STORECONTEXTPAIR: EmitContextPair(Context, CodeNode, IROp); break;
      case IR::IROps::OP_LOADCONTEXT:
        if (IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_LoadContext(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_STORECONTEXT:
        if (IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_StoreContext(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_LOADMEM:
        if (IR.GetOp<IR::IROp_LoadMem>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_LoadMem(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_LOADMEMTSO:
        if (IR.GetOp<IR::IROp_LoadMemTSO>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_LoadMem(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_WASMLOADMEM:
      case IR::IROps::OP_WASMLOADMEMTSO: Context.Op_LoadMem(CodeNode, IROp); break;
      case IR::IROps::OP_LOADMEMPAIR:
      case IR::IROps::OP_STOREMEMPAIR: EmitMemoryPair(Context, CodeNode, IROp); break;
      case IR::IROps::OP_STOREMEM:
        if (IR.GetOp<IR::IROp_StoreMem>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_StoreMem(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_STOREMEMTSO:
        if (IR.GetOp<IR::IROp_StoreMemTSO>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else {
          Context.Op_StoreMem(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_PREFETCH:
        // Wasm has no cache-hint equivalent. x86 PREFETCH is a nonfaulting hint
        // with no architectural result, so deliberately do not access Addr.
        break;
      case IR::IROps::OP_LOADNAMEDVECTORINDEXEDCONSTANT: EmitIndexedVectorConstant(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VMOV:
      case IR::IROps::OP_VECTORIMM:
      case IR::IROps::OP_VXOR:
      case IR::IROps::OP_VADD:
      case IR::IROps::OP_VSUB:
      case IR::IROps::OP_VAND:
      case IR::IROps::OP_VANDN:
      case IR::IROps::OP_VOR:
      case IR::IROps::OP_VORN:
      case IR::IROps::OP_VNOT:
      case IR::IROps::OP_VBSL:
      case IR::IROps::OP_LOADNAMEDVECTORCONSTANT: Context.Op_Vector(CodeNode, IROp); break;
      case IR::IROps::OP_VEXTRACTTOGPR:
      case IR::IROps::OP_VCASTFROMGPR:
      case IR::IROps::OP_VDUPFROMGPR:
      case IR::IROps::OP_VINSGPR:
      case IR::IROps::OP_VINSELEMENT:
      case IR::IROps::OP_VDUPELEMENT:
      case IR::IROps::OP_WASMVEXTRACTTOGPR: Context.Op_VectorTransfer(CodeNode, IROp); break;
      case IR::IROps::OP_VSIGNBITMASK: EmitVectorBitMask(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSTOFVECTORINSERT: EmitVectorIntegerInsert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FLOAT_FROMGPR_S: EmitScalarIntegerToFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VLOADTWOGPRS: EmitVectorFromGPR(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VRSHRN:
      case IR::IROps::OP_VRSHRNPAIR: EmitVectorRoundedNarrow(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFTOISCALARINSERT: EmitScalarFloatRound(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VECTOR_FTOS:
      case IR::IROps::OP_VECTOR_FTOZS:
      case IR::IROps::OP_VECTOR_F64TOI32: EmitVectorFloatInteger(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSXTL:
      case IR::IROps::OP_VSXTL2:
      case IR::IROps::OP_VUXTL:
      case IR::IROps::OP_VUXTL2: EmitVectorWiden(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSTORENONTEMPORAL:
      case IR::IROps::OP_VSTORENONTEMPORALPAIR: EmitVectorNonTemporal(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VCMPEQ:
      case IR::IROps::OP_VCMPEQZ:
      case IR::IROps::OP_VCMPGTZ:
      case IR::IROps::OP_VCMPLTZ:
      case IR::IROps::OP_VCMPGT: EmitVectorCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUMIN:
      case IR::IROps::OP_VUMAX:
      case IR::IROps::OP_VSMIN:
      case IR::IROps::OP_VSMAX: EmitVectorMinMax(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMVPMULHRSW:
      case IR::IROps::OP_VMUL: EmitVectorMultiply(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VADDP: EmitVectorPairwise(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUABDL:
      case IR::IROps::OP_VUABDL2: EmitVectorAbsoluteDifference(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUSHL:
      case IR::IROps::OP_VUSHR:
      case IR::IROps::OP_VSSHR: EmitVectorVariableShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUSHRNI:
      case IR::IROps::OP_VUSHRNI2: EmitVectorNarrowShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUMULL:
      case IR::IROps::OP_VSMULL:
      case IR::IROps::OP_VUMULL2:
      case IR::IROps::OP_VSMULL2: EmitVectorWidenMultiply(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VURAVG: EmitVectorAverage(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSMULH:
      case IR::IROps::OP_VUMULH: EmitVectorMultiplyHigh(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VNEG:
      case IR::IROps::OP_VABS: EmitVectorUnary(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUQADD:
      case IR::IROps::OP_VUQSUB:
      case IR::IROps::OP_WASMVHORIZONTALSATWORD:
      case IR::IROps::OP_VSQADD:
      case IR::IROps::OP_VSQSUB: EmitVectorSaturating(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSQXTN:
      case IR::IROps::OP_VSQXTNPAIR:
      case IR::IROps::OP_VSQXTUNPAIR: EmitVectorNarrow(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSADDLP:
      case IR::IROps::OP_VSADALP: EmitVectorPairwiseLong(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUSHRSWIDE:
      case IR::IROps::OP_VUSHLSWIDE:
      case IR::IROps::OP_VSSHRSWIDE: EmitVectorScalarShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VALIDATECODEBYTES: EmitValidateCodeBytes(Context, CodeNode, IROp); break;
      case IR::IROps::OP_THREADREMOVECODEENTRY:
        Require(SystemImports.InvalidateCode.has_value(), "Wasm64 code invalidation requires its runtime import");
        EmitThreadRemoveCodeEntry(Context, CodeNode, IROp, *SystemImports.InvalidateCode);
        break;
      case IR::IROps::OP_VFADDSCALARINSERT:
      case IR::IROps::OP_VFSUBSCALARINSERT:
      case IR::IROps::OP_VFMULSCALARINSERT:
      case IR::IROps::OP_VFSQRTSCALARINSERT:
      case IR::IROps::OP_VFTOFSCALARINSERT:
      case IR::IROps::OP_VFDIVSCALARINSERT: EmitScalarFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFADD:
      case IR::IROps::OP_VFSUB:
      case IR::IROps::OP_VFMUL:
      case IR::IROps::OP_VFSQRT:
      case IR::IROps::OP_VFDIV: EmitVectorFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFABS:
      case IR::IROps::OP_VFNEG:
      case IR::IROps::OP_VFCOPYSIGN: EmitVectorFloatSign(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFRECP:
      case IR::IROps::OP_VFRSQRT:
      case IR::IROps::OP_VFRECPPRECISION:
      case IR::IROps::OP_VFRSQRTPRECISION: EmitVectorFloatReciprocal(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFRECPSCALARINSERT:
      case IR::IROps::OP_VFRSQRTSCALARINSERT: EmitScalarFloatReciprocal(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FCMP:
      case IR::IROps::OP_AXFLAG: EmitFloatCondition(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FORMCONTEXTADDRESS: Context.Op_FormContextAddress(CodeNode, IROp); break;
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED: EmitContextIndexed(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CONTEXTCLEAR: EmitContextClear(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F80ADD:
      case IR::IROps::OP_F80SUB:
      case IR::IROps::OP_F80MUL:
      case IR::IROps::OP_F80DIV:
      case IR::IROps::OP_F80SCALE:
      case IR::IROps::OP_F80FYL2X:
      case IR::IROps::OP_F80FYL2XP1:
      case IR::IROps::OP_F80ATAN:
      case IR::IROps::OP_F80FPREM:
      case IR::IROps::OP_F80FPREM1:
      case IR::IROps::OP_F80CVT:
      case IR::IROps::OP_F80CVTTO:
      case IR::IROps::OP_WASMX87LOADNARROW: EmitSoftFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F80CVTTOINT:
      case IR::IROps::OP_F80CVTINT: EmitSoftFloatInteger(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F80SQRT:
      case IR::IROps::OP_F80XTRACT_EXP:
      case IR::IROps::OP_F80XTRACT_SIG:
      case IR::IROps::OP_WASMX87EXTRACT:
      case IR::IROps::OP_WASMX87REMAINDER:
      case IR::IROps::OP_WASMX87EXAMINE:
      case IR::IROps::OP_WASMX87WAIT:
      case IR::IROps::OP_WASMX87INTEGERSTORE:
      case IR::IROps::OP_WASMX87SQRT:
      case IR::IROps::OP_WASMX87BINARYSTACK:
      case IR::IROps::OP_WASMX87TRIG:
      case IR::IROps::OP_F80F2XM1:
      case IR::IROps::OP_F80SIN:
      case IR::IROps::OP_F80COS:
      case IR::IROps::OP_F80SINCOS:
      case IR::IROps::OP_F80TAN:
      case IR::IROps::OP_F80BCDLOAD:
      case IR::IROps::OP_F80BCDSTORE:
      case IR::IROps::OP_F80ROUND: EmitSoftFloatUnary(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F80CMP: EmitSoftFloatCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_F64SIN:
      case IR::IROps::OP_F64COS:
      case IR::IROps::OP_F64TAN:
      case IR::IROps::OP_F64F2XM1:
      case IR::IROps::OP_F64ATAN:
      case IR::IROps::OP_F64FPREM:
      case IR::IROps::OP_F64FPREM1:
      case IR::IROps::OP_F64SCALE:
      case IR::IROps::OP_F64FYL2X:
      case IR::IROps::OP_F64FYL2XP1:
      case IR::IROps::OP_F64SINCOS: EmitReducedFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_BREAK: {
        const auto* BreakOp = IR.GetOp<IR::IROp_Break>(CodeNode);
        Require(BreakOp != nullptr, "Wasm64 Break op missing payload");
        EmitGuestFaultExit(Context, BreakOp->Reason, false);
        Context.SawTerminator = true;
        break;
      }
      case IR::IROps::OP_VLOADVECTORELEMENT:
      case IR::IROps::OP_WASMVLOADVECTORELEMENT:
      case IR::IROps::OP_WASMVLOADCONTEXTELEMENT:
      case IR::IROps::OP_VSTOREVECTORELEMENT: EmitVectorMemoryElement(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VBROADCASTFROMMEM:
      case IR::IROps::OP_WASMVBROADCASTFROMMEM: EmitVectorBroadcast(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VLOADNONTEMPORAL: EmitVectorMemoryTransfer(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMVLOADNONTEMPORAL: EmitWasmVLoadNonTemporal(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMCHECKALIGNMENT: EmitWasmAlignmentCheck(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VLOADVECTORMASKED:
      case IR::IROps::OP_WASMLOADVECTORMASKED:
      case IR::IROps::OP_VSTOREVECTORMASKED: EmitVectorMaskedMemory(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VLOADVECTORGATHERMASKED:
      case IR::IROps::OP_VLOADVECTORGATHERMASKEDQPS:
      case IR::IROps::OP_WASMGATHERBEGIN:
      case IR::IROps::OP_WASMGATHEREND:
      case IR::IROps::OP_WASMVLOADVECTORGATHERMASKED:
      case IR::IROps::OP_WASMVLOADVECTORGATHERMASKEDQPS: EmitVectorGather(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFADDP:
      case IR::IROps::OP_VFADDV: EmitVectorFloatReduction(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VECTOR_FTOI: EmitVectorFloatRound(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMCHECKXSTATE: EmitXStateValidation(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMCHECKX87PENDINGINVALID: EmitX87PendingInvalidCheck(Context, CodeNode); break;
      case IR::IROps::OP_GETROUNDINGMODE:
      case IR::IROps::OP_PUSHROUNDINGMODE:
      case IR::IROps::OP_POPROUNDINGMODE:
      case IR::IROps::OP_WASMCHECKMXCSR:
      case IR::IROps::OP_SETROUNDINGMODE: EmitRoundingState(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFMIN:
      case IR::IROps::OP_VFMAX: EmitVectorFloatMinMax(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFMINSCALARINSERT:
      case IR::IROps::OP_VFMAXSCALARINSERT: EmitScalarFloatMinMax(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFCMPSCALARINSERT: EmitScalarFloatCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFCMPEQ:
      case IR::IROps::OP_VFCMPNEQ:
      case IR::IROps::OP_VFCMPLT:
      case IR::IROps::OP_VFCMPGT:
      case IR::IROps::OP_VFCMPLE:
      case IR::IROps::OP_VFCMPORD:
      case IR::IROps::OP_VFCMPUNO: EmitVectorFloatCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSTOFGPRINSERT: EmitIntegerFloatConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FLOAT_TOGPR_S:
      case IR::IROps::OP_FLOAT_TOGPR_ZS: EmitFloatIntegerConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VECTOR_STOF: EmitVectorIntegerFloatConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VECTOR_FTOF: EmitVectorFloatConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMFTOHALF: EmitVectorHalfNarrow(Context, CodeNode, IROp); break;
      case IR::IROps::OP_FLOAT_FTOF: EmitScalarFloatConvert(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFMLA:
      case IR::IROps::OP_VFMLS:
      case IR::IROps::OP_VFNMLA:
      case IR::IROps::OP_VFNMLS:
      case IR::IROps::OP_VFMLASCALARINSERT:
      case IR::IROps::OP_VFMLSSCALARINSERT:
      case IR::IROps::OP_VFNMLASCALARINSERT:
      case IR::IROps::OP_VFNMLSSCALARINSERT: EmitFusedFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSHLI:
      case IR::IROps::OP_VUSHRI:
      case IR::IROps::OP_VSSHRI: EmitVectorShiftImmediate(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VPOPCOUNT:
      case IR::IROps::OP_VADDV:
      case IR::IROps::OP_VUMINV:
      case IR::IROps::OP_VUMAXV: EmitVectorReduction(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VZIP:
      case IR::IROps::OP_VZIP2:
      case IR::IROps::OP_VUNZIP:
      case IR::IROps::OP_VUNZIP2:
      case IR::IROps::OP_VTRN:
      case IR::IROps::OP_VTRN2:
      case IR::IROps::OP_VREV32:
      case IR::IROps::OP_VREV64:
      case IR::IROps::OP_VEXTR:
      case IR::IROps::OP_WASMVPSHUFB:
      case IR::IROps::OP_VTBL1:
      case IR::IROps::OP_VTBL2:
      case IR::IROps::OP_VTBX1: EmitVectorShuffle(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CPUID:
      case IR::IROps::OP_CYCLECOUNTER:
      case IR::IROps::OP_XGETBV: Context.Op_SystemInfo(CodeNode, IROp); break;
      case IR::IROps::OP_PROCESSORID: EmitProcessorInfo(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMLOADSEGMENTDESCRIPTOR: EmitSegmentDescriptor(Context, CodeNode, IROp); break;
      case IR::IROps::OP_TELEMETRYSETVALUE: EmitTelemetrySetValue(Context, CodeNode, IROp); break;
      case IR::IROps::OP_RDRAND: EmitRandom(Context, CodeNode, IROp); break;
      case IR::IROps::OP_LOADNZCV: Context.Op_LoadConditionFlags(CodeNode, IROp); break;
      case IR::IROps::OP_STORENZCV: Context.Op_StoreConditionFlags(CodeNode, IROp); break;
      case IR::IROps::OP_LOADDF: Context.Op_LoadDirectionFlag(CodeNode, IROp); break;
      case IR::IROps::OP_THUNK: Context.Op_Thunk(CodeNode, IROp); break;
      case IR::IROps::OP_JUMP: Context.Op_Jump(CodeNode, IROp); break;
      case IR::IROps::OP_CONDJUMP: Context.Op_CondJump(CodeNode, IROp); break;
      case IR::IROps::OP_SYSCALL: Context.Op_Syscall(CodeNode, IROp); break;
      case IR::IROps::OP_CALLBACKRETURN: EmitCallbackReturn(Context, CodeNode, IROp); break;
      case IR::IROps::OP_COPY: Context.Op_Copy(CodeNode, IROp); break;
      case IR::IROps::OP_RMWHANDLE: EmitRMWHandle(Context, CodeNode, IROp); break;
      case IR::IROps::OP_ADD: Context.Op_Add(CodeNode, IROp); break;
      case IR::IROps::OP_SUB: Context.Op_Sub(CodeNode, IROp); break;
      case IR::IROps::OP_NEG: Context.Op_Neg(CodeNode, IROp); break;
      case IR::IROps::OP_POPCOUNT:
      case IR::IROps::OP_FINDLSB:
      case IR::IROps::OP_FINDMSB:
      case IR::IROps::OP_FINDTRAILINGZEROES:
      case IR::IROps::OP_COUNTLEADINGZEROES: Context.Op_BitCount(CodeNode, IROp); break;
      case IR::IROps::OP_REV:
      case IR::IROps::OP_RBIT: Context.Op_ByteSwap(CodeNode, IROp); break;
      case IR::IROps::OP_SPILLREGISTER:
      case IR::IROps::OP_FILLREGISTER: Context.Op_Spill(CodeNode, IROp); break;
      case IR::IROps::OP_CACHELINEZERO: EmitCacheLineZero(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CACHELINECLEAR:
      case IR::IROps::OP_CACHELINECLEAN: EmitCacheMaintenance(Context, CodeNode, IROp); break;
      case IR::IROps::OP_MEMSET:
      case IR::IROps::OP_MEMCPY:
      case IR::IROps::OP_WASMREPMEMSET32:
      case IR::IROps::OP_WASMREPMEMCPY32: Context.Op_StringMemory(CodeNode, IROp); break;
      case IR::IROps::OP_PUSH:
      case IR::IROps::OP_POP:
      case IR::IROps::OP_PUSHTWO:
      case IR::IROps::OP_POPTWO: Context.Op_Stack(CodeNode, IROp); break;
      case IR::IROps::OP_MUL:
      case IR::IROps::OP_UMUL:
      case IR::IROps::OP_UMULL:
      case IR::IROps::OP_SMULL:
      case IR::IROps::OP_MULH:
      case IR::IROps::OP_UMULH: Context.Op_Multiply(CodeNode, IROp); break;
      case IR::IROps::OP_DIV:
      case IR::IROps::OP_UDIV: EmitDivision(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CRC32: EmitChecksum(Context, CodeNode, IROp); break;
      case IR::IROps::OP_PCLMUL: EmitCarrylessMultiply(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VAESIMC:
      case IR::IROps::OP_VAESENC:
      case IR::IROps::OP_VAESENCLAST:
      case IR::IROps::OP_VAESDEC:
      case IR::IROps::OP_VAESDECLAST:
      case IR::IROps::OP_VAESKEYGENASSIST: EmitAESCrypto(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSHA1H:
      case IR::IROps::OP_VSHA1C:
      case IR::IROps::OP_VSHA1P:
      case IR::IROps::OP_VSHA1M:
      case IR::IROps::OP_VSHA1SU1: EmitSHA1(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSHA256U0:
      case IR::IROps::OP_VSHA256U1:
      case IR::IROps::OP_VSHA256H:
      case IR::IROps::OP_VSHA256H2: EmitSHA256(Context, CodeNode, IROp); break;
      case IR::IROps::OP_ANDSHIFT:
      case IR::IROps::OP_XORSHIFT:
      case IR::IROps::OP_XORNSHIFT: EmitScalarLogicalShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUCMPGT: EmitVectorUnsignedCompare(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CASPAIR: EmitAtomicPair(Context, CodeNode, IROp); break;
      case IR::IROps::OP_CAS:
      case IR::IROps::OP_ATOMICSWAP:
      case IR::IROps::OP_ATOMICFETCHADD:
      case IR::IROps::OP_ATOMICFETCHSUB:
      case IR::IROps::OP_ATOMICFETCHAND:
      case IR::IROps::OP_ATOMICFETCHCLR:
      case IR::IROps::OP_ATOMICFETCHOR:
      case IR::IROps::OP_ATOMICFETCHNEG:
      case IR::IROps::OP_ATOMICFETCHXOR: Context.Op_Atomic(CodeNode, IROp); break;
      case IR::IROps::OP_FENCE: Context.Op_Fence(CodeNode, IROp); break;
      case IR::IROps::OP_YIELD:
        // x86 PAUSE is a spin hint; use a conservative shared-memory fence. Scheduling remains at block boundaries.
        Function.AtomicFence();
        break;
      case IR::IROps::OP_ADC:
      case IR::IROps::OP_SBB:
      case IR::IROps::OP_ADCZERO:
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_ADCZEROWITHFLAGS:
      case IR::IROps::OP_ADCNZCV:
      case IR::IROps::OP_SBBNZCV:
      case IR::IROps::OP_CARRYINVERT: Context.Op_CarryArithmetic(CodeNode, IROp); break;
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_TESTZ: Context.Op_TestFlags(CodeNode, IROp); break;
      case IR::IROps::OP_CMPPAIRZ: EmitCmpPairZ(Context, CodeNode, IROp); break;
      case IR::IROps::OP_ANDWITHFLAGS: Context.Op_AndWithFlags(CodeNode, IROp); break;
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_SUBNZCV: Context.Op_AddSubFlags(CodeNode, IROp); break;
      case IR::IROps::OP_NOT: Context.Op_Not(CodeNode, IROp); break;
      case IR::IROps::OP_ANDN:
      case IR::IROps::OP_ADDSHIFT:
      case IR::IROps::OP_SUBSHIFT: EmitScalarCompound(Context, CodeNode, IROp); break;
      case IR::IROps::OP_AND:
      case IR::IROps::OP_OR:
      case IR::IROps::OP_XOR: Context.Op_Bitwise(CodeNode, IROp); break;
      case IR::IROps::OP_ORLSHL:
      case IR::IROps::OP_ORLSHR:
      case IR::IROps::OP_ORNROR: Context.Op_OrShift(CodeNode, IROp); break;
      case IR::IROps::OP_LSHL:
      case IR::IROps::OP_LSHR:
      case IR::IROps::OP_ASHR: Context.Op_Shift(CodeNode, IROp); break;
      case IR::IROps::OP_ROR: Context.Op_Rotate(CodeNode, IROp); break;
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS: EmitShiftFlags(Context, CodeNode, IROp); break;
      case IR::IROps::OP_BFXIL:
      case IR::IROps::OP_BFI: Context.Op_InsertBits(CodeNode, IROp); break;
      case IR::IROps::OP_BFE:
      case IR::IROps::OP_SBFE: Context.Op_ExtractBits(CodeNode, IROp); break;
      case IR::IROps::OP_EXTR:
      case IR::IROps::OP_PDEP:
      case IR::IROps::OP_PEXT:
      case IR::IROps::OP_MASKGENERATEFROMBITWIDTH: EmitBitManipulation(Context, CodeNode, IROp); break;
      case IR::IROps::OP_PARITY: Context.Op_Parity(CodeNode, IROp); break;
      case IR::IROps::OP_EXITFUNCTION: Context.Op_ExitFunction(CodeNode, IROp); break;
      case IR::IROps::OP_VSSHLL:
      case IR::IROps::OP_VSSHLL2: EmitVectorSignedWidenShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VSRSHR:
      case IR::IROps::OP_VSQSHL: EmitVectorSaturatingShift(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VUSDOT:
      case IR::IROps::OP_VSDOT: EmitVectorDot(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFCVTL2: EmitVectorFloatWidenHigh(Context, CodeNode, IROp); break;
      default: EmitUnsupported(IROp);
      }
    }

    Require(Context.SawTerminator, "Wasm64 IR block {} has no supported terminator", Block.Header->ID);
    if (!UseDispatchTable) {
      Function.End();
    }
  }
  if (UseDispatchTable) {
    Function.End();
  }

  // Every initial/branch index has been resolved from a real block node. If no
  // emitted block matches, the IR or dispatch state is invalid; trap instead
  // of falling through with an uninitialized exit reason.
  Function.Unreachable();
  Function.End();
  // Wasm validation does not infer that this loop cannot exit. Keep the
  // non-void block ABI well-typed if the loop structure itself falls through.
  Function.Unreachable();
  Function.End();
  EmitMaterializeGuestRegisters(Function, UsedRegisters);
  EmitPublishGuestRIP(Function);
  Function.Return();
  if (SharedInvalidateExitDepth != 0) {
    Function.End();
    Function.LocalSet(WasmScratchLocal0);
    EmitMaterializeGuestRegisters(Function, UsedRegisters);
    EmitPublishGuestRIP(Function);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal0);
    Function.Call(ImportTracker.Map(*SystemImports.InvalidateCode));
    Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
    Function.Return();
  }
  if (SharedTailExitDepth != 0) {
    Function.End();
    EmitTailExitSequence(Function, UsedRegisters, &SystemImports, &ImportTracker);
  }
  fextl::vector<WasmCompiledInternalHelper> InternalHelpers;
  if (!FastMem.Specs.empty()) {
    const uint32_t BaseHelperIdx = static_cast<uint32_t>(ImportTracker.UsedImports.size()) + 1u;
    Require(BaseHelperIdx + FastMem.Specs.size() < 128,
            "Wasm64 FastMem helper index {} exceeds 1-byte ULEB128", BaseHelperIdx + FastMem.Specs.size());
    for (const auto& Reloc : FastMem.Relocs) {
      Require(Function.PatchCall1Byte(Reloc.PatchOffset, static_cast<uint8_t>(BaseHelperIdx + Reloc.HelperSlot)),
              "Wasm64 could not patch FastMem call at offset {}", Reloc.PatchOffset);
    }
    InternalHelpers.reserve(FastMem.Specs.size());
    for (const auto& Spec : FastMem.Specs) {
      InternalHelpers.push_back(BuildFastMemHelper(Spec.Kind, Spec.FallbackLocalImport, GuestAddressSize == IR::OpSize::i32Bit));
    }
  }
  const CodeEmitter::WasmFunctionBody Body = Function.Finish();
  Require(Body.Data != nullptr && Body.Size > 0, "Wasm64 IR compilation produced an empty function body");
  return Wasm64IRCompileResult {
    .FunctionBody = fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size),
    .GuestEntry = GuestEntry,
    .GuestEntries = std::move(GuestEntries),
    .UsedImports = std::move(ImportTracker.UsedImports),
    .InternalHelpers = std::move(InternalHelpers),
  };
}

} // namespace FEXCore::CPU
