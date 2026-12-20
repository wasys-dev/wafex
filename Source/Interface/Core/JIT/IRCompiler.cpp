// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Helpers/SoftFloatUnary.h"
#include "ScalarLoopOps.h"
#include "SingleStepOps.h"
#include "VectorState.h"
#include "Interface/Core/Runtime/FastSyscallContext.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/TailCache.h"

#include <algorithm>
#include <span>

namespace FEXCore::CPU::Wasm64 {
using OpPair = std::pair<IR::Ref, const IR::IROp_Header*>;

[[nodiscard]] inline bool IsBlockTerminator(IR::IROps Op) noexcept {
  return Op == IR::IROps::OP_JUMP || Op == IR::IROps::OP_CONDJUMP ||
         Op == IR::IROps::OP_EXITFUNCTION || Op == IR::IROps::OP_BREAK ||
         Op == IR::IROps::OP_CALLBACKRETURN || Op == IR::IROps::OP_SYSCALL ||
         Op == IR::IROps::OP_WASMSYSCALL || Op == IR::IROps::OP_CPUID;
}

struct CompileScratch {
  static constexpr uint32_t kInvalidBlock = std::numeric_limits<uint32_t>::max();
  static constexpr size_t kDenseLimit = 65536;

  fextl::vector<OpPair> AllOps;
  fextl::vector<uint8_t> DeadFlagSkip;
  fextl::vector<uint8_t> SpanSkipSnapshot;
  fextl::vector<uint8_t> DeadFlagDowngrade;
  fextl::vector<std::pair<uint32_t, uint64_t>> NodeConstVec;
  fextl::vector<uint32_t> DenseBlockMap;
  fextl::vector<uint32_t> PopulatedBlockIDs;
  fextl::unordered_map<uint32_t, uint32_t> SparseBlockMap;

  void BeginCompile() {
    if (AllOps.capacity() > (1u << 20)) {
      fextl::vector<OpPair>().swap(AllOps);
    } else {
      AllOps.clear();
    }
    DeadFlagSkip.clear();
    DeadFlagDowngrade.clear();
    NodeConstVec.clear();
  }
};

class FastBlockMap {
public:
  explicit FastBlockMap(CompileScratch& Scratch) : S(Scratch) {
    if (S.DenseBlockMap.size() < CompileScratch::kDenseLimit) {
      S.DenseBlockMap.assign(CompileScratch::kDenseLimit, CompileScratch::kInvalidBlock);
    }
    Clear();
  }
  ~FastBlockMap() {
    Clear();
  }
  FastBlockMap(const FastBlockMap&) = delete;
  FastBlockMap& operator=(const FastBlockMap&) = delete;

  void Clear() {
    for (const uint32_t Id : S.PopulatedBlockIDs) {
      S.DenseBlockMap[Id] = CompileScratch::kInvalidBlock;
    }
    S.PopulatedBlockIDs.clear();
    S.SparseBlockMap.clear();
  }

  bool Emplace(uint32_t NodeID, uint32_t BlockIdx) {
    if (NodeID < CompileScratch::kDenseLimit) {
      if (S.DenseBlockMap[NodeID] != CompileScratch::kInvalidBlock) {
        return false;
      }
      S.DenseBlockMap[NodeID] = BlockIdx;
      S.PopulatedBlockIDs.push_back(NodeID);
      return true;
    }
    return S.SparseBlockMap.emplace(NodeID, BlockIdx).second;
  }

  [[nodiscard]] int32_t Find(uint32_t NodeID) const {
    if (NodeID < CompileScratch::kDenseLimit) {
      const uint32_t V = S.DenseBlockMap[NodeID];
      return V == CompileScratch::kInvalidBlock ? -1 : static_cast<int32_t>(V);
    }
    const auto It = S.SparseBlockMap.find(NodeID);
    return It == S.SparseBlockMap.end() ? -1 : static_cast<int32_t>(It->second);
  }

private:
  CompileScratch& S;
};

thread_local const FastBlockMap* ActiveFastBlockMap = nullptr;
struct ActiveFastBlockMapGuard {
  const FastBlockMap* Prev;
  explicit ActiveFastBlockMapGuard(const FastBlockMap* Map) : Prev(ActiveFastBlockMap) {
    ActiveFastBlockMap = Map;
  }
  ~ActiveFastBlockMapGuard() {
    ActiveFastBlockMap = Prev;
  }
};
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
  if (!Value.IsImmediate() && Register.AsRegClass() == IR::RegClass::Invalid) {
    Require(false, "Wasm64 EmitValue unallocated op {} id {}", IR::GetName(IR.GetOp<IR::IROp_Header>(Value)->Op), Value.ID());
  }
  Function.LocalGet(LocalForRegister(Register));
}

void EmitUnsupported(const IR::IROp_Header* IROp) {
  Require(IROp != nullptr, "Wasm64 JIT received null IR opcode");
  Require(false, "Wasm64 JIT does not implement IR opcode {}", IR::GetName(IROp->Op));
}

bool LoweringContext::TryResolveConstantValue(IR::OrderedNodeWrapper Value, uint64_t& Out) const {
  if (TryGetRIPConstant(IR, Value, GuestEntry, Out)) {
    return true;
  }
  if (Value.IsInvalid()) {
    return false;
  }
  const IR::PhysicalRegister Reg = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount && KnownGPRConstants[Reg.Reg].has_value()) {
    Out = *KnownGPRConstants[Reg.Reg];
    return true;
  }
  if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount &&
      KnownFixedGPRConstants[Reg.Reg].has_value()) {
    Out = *KnownFixedGPRConstants[Reg.Reg];
    return true;
  }
  return false;
}

void LoweringContext::SetKnownGPRConstant(IR::PhysicalRegister Reg, std::optional<uint64_t> Value) {
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
    KnownGPRConstants[Reg.Reg] = Value;
    KnownReadOnlyBasePage[Reg.Reg].reset();
  } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
    KnownFixedGPRConstants[Reg.Reg] = Value;
    KnownFixedReadOnlyBasePage[Reg.Reg].reset();
  }
}

void LoweringContext::ClearKnownGPRConstants() {
  KnownGPRConstants.fill(std::nullopt);
  KnownFixedGPRConstants.fill(std::nullopt);
  ClearKnownReadOnlyBasePages();
}

std::optional<uint64_t> LoweringContext::TryResolveReadOnlyBasePage(IR::OrderedNodeWrapper Value) const {
  uint64_t Val = 0;
  if (TryResolveConstantValue(Value, Val)) {
    if (Val >= 0x10000ULL) {
      return Val & ~uint64_t {WasmMemoryPageMask};
    }
    return std::nullopt;
  }
  if (Value.IsInvalid()) {
    return std::nullopt;
  }
  const IR::PhysicalRegister Reg = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
    return KnownReadOnlyBasePage[Reg.Reg];
  }
  if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
    return KnownFixedReadOnlyBasePage[Reg.Reg];
  }
  return std::nullopt;
}

void LoweringContext::SetKnownReadOnlyBasePage(IR::PhysicalRegister Reg, std::optional<uint64_t> Page) {
  if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
    KnownReadOnlyBasePage[Reg.Reg] = Page;
  } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
    KnownFixedReadOnlyBasePage[Reg.Reg] = Page;
  }
}

void LoweringContext::ClearKnownReadOnlyBasePages() {
  KnownReadOnlyBasePage.fill(std::nullopt);
  KnownFixedReadOnlyBasePage.fill(std::nullopt);
}

bool TryEmitSharedColdExit(LoweringContext& Context, WasmExitReason Reason) {
  if (Context.SharedColdExitDepth == 0) {
    return false;
  }
  auto& Function = Context.Function;
  const auto Depth = Function.CurrentControlDepth();
  Require(Depth >= Context.SharedColdExitDepth, "Wasm64 shared exit block is not open");
  if (Context.ActiveDeferredReturnFlags.has_value()) {
    Context.EmitDeferredReturnFlagsReplay();
  }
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
  if (Mask.ExtGPRMask != 0) {
    static_assert(offsetof(FEXCore::Core::CpuStateFrame, State) == 0);
    constexpr uint32_t ExtGPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtGPR[0]);
    for (uint32_t Register = 0; Register < GuestExtGPRCount; ++Register) {
      if ((Mask.ExtGPRMask & (1u << Register)) == 0) {
        continue;
      }
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmExtGPRLocalBase + Register);
      const uint32_t Offset = ExtGPRStateOffset + Register * sizeof(uint64_t);
      Require(Function.I64Store(Offset), "Wasm64 could not store guest ExtGPR {}", Register);
    }
  }
  if (Mask.ExtVecMask != 0) {
    constexpr uint32_t ExtVecStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtVec[0][0]);
    for (uint32_t Register = 0; Register < GuestExtVecCount; ++Register) {
      if ((Mask.ExtVecMask & (1u << Register)) == 0) {
        continue;
      }
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmExtVecLocalBase + Register);
      const uint32_t Offset = ExtVecStateOffset + Register * 16u;
      Require(Function.V128Store(Offset, 4), "Wasm64 could not store guest ExtVec {}", Register);
    }
  }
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
  if (Mask.ExtGPRMask != 0) {
    constexpr uint32_t ExtGPRStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtGPR[0]);
    for (uint32_t Register = 0; Register < GuestExtGPRCount; ++Register) {
      if ((Mask.ExtGPRMask & (1u << Register)) == 0) {
        continue;
      }
      Function.LocalGet(WasmStateParameter);
      const uint32_t Offset = ExtGPRStateOffset + Register * sizeof(uint64_t);
      Require(Function.I64Load(Offset), "Wasm64 could not load guest ExtGPR {}", Register);
      Function.LocalSet(WasmExtGPRLocalBase + Register);
    }
  }
  if (Mask.ExtVecMask != 0) {
    constexpr uint32_t ExtVecStateOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.ExtVec[0][0]);
    for (uint32_t Register = 0; Register < GuestExtVecCount; ++Register) {
      if ((Mask.ExtVecMask & (1u << Register)) == 0) {
        continue;
      }
      Function.LocalGet(WasmStateParameter);
      const uint32_t Offset = ExtVecStateOffset + Register * 16u;
      Require(Function.V128Load(Offset, 4), "Wasm64 could not load guest ExtVec {}", Register);
      Function.LocalSet(WasmExtVecLocalBase + Register);
    }
  }
}

uint32_t LoweringContext::GetBlockIndex(IR::OrderedNodeWrapper Target, const char* BranchKind) const {
  Require(Target.IsPointer(), "Wasm64 {} target is not a block node", BranchKind);
  if (ActiveFastBlockMap != nullptr) {
    const int32_t Idx = ActiveFastBlockMap->Find(Target.ID().Value);
    Require(Idx >= 0, "Wasm64 {} target node {} is outside the compiled IR", BranchKind, Target.ID().Value);
    return static_cast<uint32_t>(Idx);
  }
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

bool IsFastX87Kind(WasmFastMemKind Kind) {
  return static_cast<uint8_t>(Kind) >= static_cast<uint8_t>(WasmFastMemKind::F80FromF32);
}

WasmCompiledInternalHelper BuildFastX87Helper(WasmFastMemKind Kind, uint32_t FallbackLocalImport) {
  constexpr std::array<uint8_t, 16> Zero16 {};
  constexpr uint32_t FCWOffset = offsetof(FEXCore::Core::CpuStateFrame, State.FCW);
  constexpr uint32_t PEFlagOffset =
    offsetof(FEXCore::Core::CpuStateFrame, State.flags) + FEXCore::X86State::X87FLAG_PE_LOC;

  auto BranchIfMiss = [](CodeEmitter::FunctionEmitter& Fn, uint32_t Depth, const char* Msg) {
    Require(Fn.BrIfUnlikely(Depth), Msg);
  };

  auto EmitPackExt80Return = [&](CodeEmitter::FunctionEmitter& Fn, uint32_t SigLocal, uint32_t SeLocal) {
    Fn.V128Const(Zero16);
    Fn.LocalGet(SigLocal);
    Require(Fn.I64x2ReplaceLane(0), "Wasm64 x87 fast helper could not pack significand");
    Fn.LocalGet(SeLocal);
    Require(Fn.I64x2ReplaceLane(1), "Wasm64 x87 fast helper could not pack sign/exponent");
    Fn.Return();
  };

  auto EmitPackScalar64Return = [&](CodeEmitter::FunctionEmitter& Fn, uint32_t BitsLocal) {
    Fn.V128Const(Zero16);
    Fn.LocalGet(BitsLocal);
    Require(Fn.I64x2ReplaceLane(0), "Wasm64 x87 fast helper could not pack scalar bits");
    Fn.Return();
  };

  if (Kind == WasmFastMemKind::X87BinaryStack) {
    // Bit-exact inline Wasm fast path for x87 register-stack FADD/FSUB/FMUL/FDIV
    // when FCW has PC=53, RN, and all 6 exceptions masked ((FCW & 0x0F3F) == 0x023F).
    // Preserves result bits, sticky PE, C1 round-up, FTW, and TOP bit-for-bit.
    // (param 0: i64 frame, param 1: i64 packed) -> ()
    CodeEmitter::FunctionType Type {{CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}, {}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
       CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::F64, CodeEmitter::ValType::F64, CodeEmitter::ValType::F64, CodeEmitter::ValType::F64,
       CodeEmitter::ValType::F64, CodeEmitter::ValType::F64, CodeEmitter::ValType::F64, CodeEmitter::ValType::F64,
       CodeEmitter::ValType::F64, CodeEmitter::ValType::I32}};
    constexpr uint32_t Frame = 0, Packed = 1;
    constexpr uint32_t Top = 2, Ftw = 3, OpKind = 4, Src1 = 5, Src2 = 6, Dst = 7, Inexact = 8, RoundedUp = 9;
    constexpr uint32_t Sig = 10, Se = 11, Exp = 12, PtrOrBits = 13;
    constexpr uint32_t Fa = 14, Fb = 15, Fr = 16, Fv = 17, Ferr = 18, Fah = 19, Fal = 20, Fbh = 21, Fbl = 22;
    constexpr uint32_t Pop = 23;

    constexpr uint32_t TopOffset =
      offsetof(FEXCore::Core::CpuStateFrame, State.flags) + FEXCore::X86State::X87FLAG_TOP_LOC;
    constexpr uint32_t C1Offset =
      offsetof(FEXCore::Core::CpuStateFrame, State.flags) + FEXCore::X86State::X87FLAG_C1_LOC;
    constexpr uint32_t FtwOffset = offsetof(FEXCore::Core::CpuStateFrame, State.AbridgedFTW);
    constexpr uint32_t MmOffset = offsetof(FEXCore::Core::CpuStateFrame, State.mm);

    Require(Fn.Block(), "Wasm64 X87BinaryStack miss block");

    // Require RN (RC=0), PC=53 (PC=2), all 6 exceptions masked (0x3F).
    Fn.LocalGet(Frame);
    Require(Fn.I32Load16U(FCWOffset), "Wasm64 X87BinaryStack load FCW");
    Fn.I32Const(0x0F3F);
    Fn.I32And();
    Fn.I32Const(0x023F);
    Fn.I32Ne();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack FCW fallback");

    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(TopOffset), "Wasm64 X87BinaryStack load TOP");
    Fn.I32Const(7);
    Fn.I32And();
    Fn.LocalSet(Top);

    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(FtwOffset), "Wasm64 X87BinaryStack load FTW");
    Fn.LocalSet(Ftw);

    Fn.LocalGet(Packed);
    Fn.I32WrapI64();
    Fn.I32Const(0xFF);
    Fn.I32And();
    Fn.LocalSet(OpKind);

    Fn.LocalGet(Top);
    Fn.LocalGet(Packed);
    Fn.I64Const(16);
    Fn.I64ShrU();
    Fn.I32WrapI64();
    Fn.I32Add();
    Fn.I32Const(7);
    Fn.I32And();
    Fn.LocalSet(Src1);

    Fn.LocalGet(Ftw);
    Fn.LocalGet(Src1);
    Fn.I32ShrU();
    Fn.I32Const(1);
    Fn.I32And();
    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack empty src1 fallback");

    Fn.LocalGet(Top);
    Fn.LocalGet(Packed);
    Fn.I64Const(24);
    Fn.I64ShrU();
    Fn.I32WrapI64();
    Fn.I32Add();
    Fn.I32Const(7);
    Fn.I32And();
    Fn.LocalSet(Src2);

    Fn.LocalGet(Ftw);
    Fn.LocalGet(Src2);
    Fn.I32ShrU();
    Fn.I32Const(1);
    Fn.I32And();
    Fn.I32Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack empty src2 fallback");

    Fn.LocalGet(Top);
    Fn.LocalGet(Packed);
    Fn.I64Const(8);
    Fn.I64ShrU();
    Fn.I32WrapI64();
    Fn.I32Add();
    Fn.I32Const(7);
    Fn.I32And();
    Fn.LocalSet(Dst);

    // Helper: load mm[Slot] as exact IEEE-754 f64 in [2^-400, 2^400] or +/-0.0.
    auto EmitLoadSlotF64 = [&](uint32_t SlotLocal, uint32_t OutF64Local, bool RejectZero) {
      Fn.LocalGet(Frame);
      Fn.LocalGet(SlotLocal);
      Fn.I64ExtendI32U();
      Fn.I64Const(4);
      Fn.I64Shl();
      Fn.I64Add();
      Fn.LocalTee(PtrOrBits);
      Require(Fn.I64Load(MmOffset), "Wasm64 X87BinaryStack load mm sig");
      Fn.LocalSet(Sig);

      Fn.LocalGet(PtrOrBits);
      Require(Fn.I64Load16U(MmOffset + 8), "Wasm64 X87BinaryStack load mm se");
      Fn.LocalTee(Se);
      Fn.I64Const(0x7FFF);
      Fn.I64And();
      Fn.LocalTee(Exp);
      Fn.I64Eqz();
      Fn.If();
        if (RejectZero) {
          BranchIfMiss(Fn, 1, "Wasm64 X87BinaryStack zero divisor fallback");
        } else {
          Fn.LocalGet(Sig);
          Fn.I64Eqz();
          Fn.I32Eqz();
          BranchIfMiss(Fn, 1, "Wasm64 X87BinaryStack denormal fallback");
          Fn.LocalGet(Se);
          Fn.I64Const(15);
          Fn.I64ShrU();
          Fn.I64Const(63);
          Fn.I64Shl();
          Fn.F64ReinterpretI64();
          Fn.LocalSet(OutF64Local);
        }
      Fn.Else();
        // Normal range [15983, 16783] and exact 53-bit significand (integer bit 1, low 11 bits 0).
        Fn.LocalGet(Exp);
        Fn.I64Const(15983);
        Fn.I64LtU();
        Fn.LocalGet(Exp);
        Fn.I64Const(16783);
        Fn.I64GtU();
        Fn.I32Or();
        Fn.LocalGet(Sig);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x80000000000007FF)));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Ne();
        Fn.I32Or();
        BranchIfMiss(Fn, 1, "Wasm64 X87BinaryStack precision/range fallback");

        Fn.LocalGet(Se);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(63);
        Fn.I64Shl();
        Fn.LocalGet(Exp);
        Fn.I64Const(15360);
        Fn.I64Sub();
        Fn.I64Const(52);
        Fn.I64Shl();
        Fn.I64Or();
        Fn.LocalGet(Sig);
        Fn.I64Const(11);
        Fn.I64ShrU();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
        Fn.I64And();
        Fn.I64Or();
        Fn.F64ReinterpretI64();
        Fn.LocalSet(OutF64Local);
      Fn.End();
    };

    auto EmitDekkerSplit = [&](uint32_t X, uint32_t Hi, uint32_t Lo) {
      // c = 134217729.0 * x; hi = c - (c - x); lo = x - hi;
      Fn.F64Const(134217729.0);
      Fn.LocalGet(X);
      Fn.F64Mul();
      Fn.LocalTee(Fv);
      Fn.LocalGet(Fv);
      Fn.LocalGet(X);
      Fn.F64Sub();
      Fn.F64Sub();
      Fn.LocalTee(Hi);
      Fn.Drop();
      Fn.LocalGet(X);
      Fn.LocalGet(Hi);
      Fn.F64Sub();
      Fn.LocalSet(Lo);
    };

    EmitLoadSlotF64(Src1, Fa, false);
    EmitLoadSlotF64(Src2, Fb, false);
    // For div (OpKind == 3), zero divisor falls back to SoftFloat.
    Fn.LocalGet(OpKind);
    Fn.I32Const(3);
    Fn.I32Eq();
    Fn.LocalGet(Exp);
    Fn.I64Eqz();
    Fn.I32And();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack zero divisor fallback");

    // Compute Fr, Inexact, RoundedUp per OpKind (0=Add, 1=Sub, 2=Mul, 3=Div).
    Fn.LocalGet(OpKind);
    Fn.I32Const(1);
    Fn.I32LeU();
    Fn.If();
      // Add (0) or Sub (1): negate Fb for Sub, then exact TwoSum.
      Fn.LocalGet(OpKind);
      Fn.If();
        Fn.LocalGet(Fb);
        Fn.I64ReinterpretF64();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Xor();
        Fn.F64ReinterpretI64();
        Fn.LocalSet(Fb);
      Fn.End();

      Fn.LocalGet(Fa);
      Fn.LocalGet(Fb);
      Fn.F64Add();
      Fn.LocalTee(Fr);
      Fn.LocalGet(Fa);
      Fn.F64Sub();
      Fn.LocalSet(Fv);
      // err = (Fa - (Fr - Fv)) + (Fb - Fv)
      Fn.LocalGet(Fa);
      Fn.LocalGet(Fr);
      Fn.LocalGet(Fv);
      Fn.F64Sub();
      Fn.F64Sub();
      Fn.LocalGet(Fb);
      Fn.LocalGet(Fv);
      Fn.F64Sub();
      Fn.F64Add();
      Fn.LocalTee(Ferr);
      Fn.F64Const(0.0);
      Fn.F64Ne();
      Fn.LocalTee(Inexact);
      Fn.If();
        // RoundedUp = (Fr > 0.0) ? (Ferr < 0.0) : (Ferr > 0.0)
        Fn.LocalGet(Ferr);
        Fn.F64Const(0.0);
        Fn.F64Lt();
        Fn.LocalGet(Ferr);
        Fn.F64Const(0.0);
        Fn.F64Gt();
        Fn.LocalGet(Fr);
        Fn.F64Const(0.0);
        Fn.F64Gt();
        Fn.Select();
        Fn.LocalSet(RoundedUp);
      Fn.Else();
        Fn.I32Const(0);
        Fn.LocalSet(RoundedUp);
      Fn.End();
    Fn.Else();
      Fn.LocalGet(OpKind);
      Fn.I32Const(2);
      Fn.I32Eq();
      Fn.If();
        // Mul (2): Fr = Fa * Fb; Dekker exact product error.
        Fn.LocalGet(Fa);
        Fn.LocalGet(Fb);
        Fn.F64Mul();
        Fn.LocalSet(Fr);
        EmitDekkerSplit(Fa, Fah, Fal);
        EmitDekkerSplit(Fb, Fbh, Fbl);
        // err = (((Fah*Fbh - Fr) + Fah*Fbl) + Fal*Fbh) + Fal*Fbl
        Fn.LocalGet(Fah);
        Fn.LocalGet(Fbh);
        Fn.F64Mul();
        Fn.LocalGet(Fr);
        Fn.F64Sub();
        Fn.LocalGet(Fah);
        Fn.LocalGet(Fbl);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalGet(Fal);
        Fn.LocalGet(Fbh);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalGet(Fal);
        Fn.LocalGet(Fbl);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalTee(Ferr);
        Fn.F64Const(0.0);
        Fn.F64Ne();
        Fn.LocalTee(Inexact);
        Fn.If();
          Fn.LocalGet(Ferr);
          Fn.F64Const(0.0);
          Fn.F64Lt();
          Fn.LocalGet(Ferr);
          Fn.F64Const(0.0);
          Fn.F64Gt();
          Fn.LocalGet(Fr);
          Fn.F64Const(0.0);
          Fn.F64Gt();
          Fn.Select();
          Fn.LocalSet(RoundedUp);
        Fn.Else();
          Fn.I32Const(0);
          Fn.LocalSet(RoundedUp);
        Fn.End();
      Fn.Else();
        Fn.LocalGet(OpKind);
        Fn.I32Const(3);
        Fn.I32Ne();
        BranchIfMiss(Fn, 2, "Wasm64 X87BinaryStack unknown op fallback");
        // Div (3): Fr = Fa / Fb; rem = (Fa - Fr*Fb) - dekker_err(Fr, Fb).
        Fn.LocalGet(Fa);
        Fn.LocalGet(Fb);
        Fn.F64Div();
        Fn.LocalTee(Fr);
        // Guard |Fr| within safe Dekker split exponent range [0x036, 0x7CA].
        Fn.I64ReinterpretF64();
        Fn.I64Const(52);
        Fn.I64ShrU();
        Fn.I64Const(0x7FF);
        Fn.I64And();
        Fn.LocalTee(Exp);
        Fn.I64Eqz();
        Fn.I32Eqz();
        Fn.If();
          Fn.LocalGet(Exp);
          Fn.I64Const(0x036);
          Fn.I64LtU();
          Fn.LocalGet(Exp);
          Fn.I64Const(0x7CA);
          Fn.I64GtU();
          Fn.I32Or();
          BranchIfMiss(Fn, 3, "Wasm64 X87BinaryStack div range fallback");
        Fn.End();

        EmitDekkerSplit(Fr, Fah, Fal);
        EmitDekkerSplit(Fb, Fbh, Fbl);
        // p = Fr * Fb (in Fv); perr = (((Fah*Fbh - p) + Fah*Fbl) + Fal*Fbh) + Fal*Fbl
        Fn.LocalGet(Fr);
        Fn.LocalGet(Fb);
        Fn.F64Mul();
        Fn.LocalSet(Fv);
        Fn.LocalGet(Fah);
        Fn.LocalGet(Fbh);
        Fn.F64Mul();
        Fn.LocalGet(Fv);
        Fn.F64Sub();
        Fn.LocalGet(Fah);
        Fn.LocalGet(Fbl);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalGet(Fal);
        Fn.LocalGet(Fbh);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalGet(Fal);
        Fn.LocalGet(Fbl);
        Fn.F64Mul();
        Fn.F64Add();
        Fn.LocalSet(Ferr);
        // diff = (Fa - p) - perr
        Fn.LocalGet(Fa);
        Fn.LocalGet(Fv);
        Fn.F64Sub();
        Fn.LocalGet(Ferr);
        Fn.F64Sub();
        Fn.LocalTee(Ferr);
        Fn.F64Const(0.0);
        Fn.F64Ne();
        Fn.LocalTee(Inexact);
        Fn.If();
          // RoundedUp = (Fa > 0.0) ? (diff < 0.0) : (diff > 0.0)
          Fn.LocalGet(Ferr);
          Fn.F64Const(0.0);
          Fn.F64Lt();
          Fn.LocalGet(Ferr);
          Fn.F64Const(0.0);
          Fn.F64Gt();
          Fn.LocalGet(Fa);
          Fn.F64Const(0.0);
          Fn.F64Gt();
          Fn.Select();
          Fn.LocalSet(RoundedUp);
        Fn.Else();
          Fn.I32Const(0);
          Fn.LocalSet(RoundedUp);
        Fn.End();
      Fn.End();
    Fn.End();

    // Convert Fr to Ext80 and validate finite non-subnormal.
    Fn.LocalGet(Fr);
    Fn.I64ReinterpretF64();
    Fn.LocalTee(PtrOrBits);
    Fn.I64Const(52);
    Fn.I64ShrU();
    Fn.I64Const(0x7FF);
    Fn.I64And();
    Fn.LocalTee(Exp);
    Fn.I64Const(0x7FF);
    Fn.I64Eq();
    BranchIfMiss(Fn, 0, "Wasm64 X87BinaryStack inf/nan result fallback");

    Fn.LocalGet(PtrOrBits);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.LocalSet(Sig);

    Fn.LocalGet(PtrOrBits);
    Fn.I64Const(63);
    Fn.I64ShrU();
    Fn.I64Const(15);
    Fn.I64Shl();
    Fn.LocalSet(Se);

    Fn.LocalGet(Exp);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(Sig);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 X87BinaryStack subnormal result fallback");
      // Exact +/-0.0: Sig=0, Se=(Sign<<15).
    Fn.Else();
      Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
      Fn.LocalGet(Sig);
      Fn.I64Const(11);
      Fn.I64Shl();
      Fn.I64Or();
      Fn.LocalSet(Sig);

      Fn.LocalGet(Se);
      Fn.LocalGet(Exp);
      Fn.I64Const(15360);
      Fn.I64Add();
      Fn.I64Or();
      Fn.LocalSet(Se);
    Fn.End();

    // Write mm[Dst] = {Sig, Se}.
    Fn.LocalGet(Frame);
    Fn.LocalGet(Dst);
    Fn.I64ExtendI32U();
    Fn.I64Const(4);
    Fn.I64Shl();
    Fn.I64Add();
    Fn.LocalTee(PtrOrBits);
    Fn.LocalGet(Sig);
    Require(Fn.I64Store(MmOffset), "Wasm64 X87BinaryStack store mm sig");
    Fn.LocalGet(PtrOrBits);
    Fn.LocalGet(Se);
    Require(Fn.I64Store(MmOffset + 8), "Wasm64 X87BinaryStack store mm se");

    // Update C1 and sticky PE.
    Fn.LocalGet(Frame);
    Fn.LocalGet(RoundedUp);
    Require(Fn.I32Store8(C1Offset), "Wasm64 X87BinaryStack store C1");

    Fn.LocalGet(Inexact);
    Fn.If();
      Fn.LocalGet(Frame);
      Fn.I32Const(1);
      Require(Fn.I32Store8(PEFlagOffset), "Wasm64 X87BinaryStack store PE");
    Fn.End();

    // WriteSlotExt80 marks the destination occupied before the optional pop.
    Fn.LocalGet(Ftw);
    Fn.I32Const(1);
    Fn.LocalGet(Dst);
    Fn.I32Shl();
    Fn.I32Or();
    Fn.LocalSet(Ftw);

    Fn.LocalGet(Packed);
    Fn.I64Const(32);
    Fn.I64ShrU();
    Fn.I32WrapI64();
    Fn.I32Const(0xFF);
    Fn.I32And();
    Fn.LocalSet(Pop);

    Fn.LocalGet(Pop);
    Fn.If();
      Fn.LocalGet(Ftw);
      Fn.I32Const(1);
      Fn.LocalGet(Top);
      Fn.I32Shl();
      Fn.I32Const(-1);
      Fn.I32Xor();
      Fn.I32And();
      Fn.LocalSet(Ftw);
    Fn.End();

    Fn.LocalGet(Frame);
    Fn.LocalGet(Ftw);
    Require(Fn.I32Store8(FtwOffset), "Wasm64 X87BinaryStack store FTW");

    Fn.LocalGet(Pop);
    Fn.If();
      Fn.LocalGet(Frame);
      Fn.LocalGet(Top);
      Fn.I32Const(1);
      Fn.I32Add();
      Fn.I32Const(7);
      Fn.I32And();
      Require(Fn.I32Store8(TopOffset), "Wasm64 X87BinaryStack store popped TOP");
    Fn.End();
    Fn.Return();

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.I32Const(static_cast<int32_t>(WasmSoftFloatUnaryOperation::BinaryStack));
    Fn.V128Const(Zero16);
    Fn.LocalGet(Packed);
    Require(Fn.I64x2ReplaceLane(0), "Wasm64 X87BinaryStack miss pack");
    Fn.Call(FallbackLocalImport);
    Fn.Drop();
    Fn.Return();

    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80FromF32) {
    // (param 0: i64 frame, param 1: i32 op, param 2: v128 val) -> (result v128)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::V128}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Frame = 0, Op = 1, Val = 2;
    constexpr uint32_t Bits = 3, Exp = 4, Mant = 5;
    constexpr uint32_t Sig = 6, Se = 7;

    Require(Fn.Block(), "Wasm64 F80FromF32 miss block");
    Fn.LocalGet(Val);
    Require(Fn.I32x4ExtractLane(0), "Wasm64 F80FromF32 extract lane 0");
    Fn.LocalTee(Bits);
    Fn.I32Const(23);
    Fn.I32ShrU();
    Fn.I32Const(0xFF);
    Fn.I32And();
    Fn.LocalSet(Exp);

    Fn.LocalGet(Bits);
    Fn.I32Const(0x7FFFFF);
    Fn.I32And();
    Fn.LocalSet(Mant);

    Fn.LocalGet(Exp);
    Fn.I32Eqz();
    Fn.If();
      Fn.LocalGet(Mant);
      Fn.I32Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 F80FromF32 denormal fallback");
      Fn.I64Const(0);
      Fn.LocalSet(Sig);
      Fn.LocalGet(Bits);
      Fn.I32Const(31);
      Fn.I32ShrU();
      Fn.I32Const(15);
      Fn.I32Shl();
      Fn.I64ExtendI32U();
      Fn.LocalSet(Se);
      EmitPackExt80Return(Fn, Sig, Se);
    Fn.End();

    Fn.LocalGet(Exp);
    Fn.I32Const(0xFF);
    Fn.I32Eq();
    BranchIfMiss(Fn, 0, "Wasm64 F80FromF32 inf/nan fallback");

    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.LocalGet(Mant);
    Fn.I64ExtendI32U();
    Fn.I64Const(40);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalSet(Sig);

    Fn.LocalGet(Bits);
    Fn.I32Const(31);
    Fn.I32ShrU();
    Fn.I32Const(15);
    Fn.I32Shl();
    Fn.LocalGet(Exp);
    Fn.I32Const(16256);
    Fn.I32Add();
    Fn.I32Or();
    Fn.I64ExtendI32U();
    Fn.LocalSet(Se);
    EmitPackExt80Return(Fn, Sig, Se);

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Op);
    Fn.LocalGet(Val);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80FromF64) {
    // (param 0: i64 frame, param 1: i32 op, param 2: v128 val) -> (result v128)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::V128}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Frame = 0, Op = 1, Val = 2;
    constexpr uint32_t Bits = 3, Exp = 4, Mant = 5, Sig = 6, Se = 7;

    Require(Fn.Block(), "Wasm64 F80FromF64 miss block");
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80FromF64 extract lane 0");
    Fn.LocalTee(Bits);
    Fn.I64Const(52);
    Fn.I64ShrU();
    Fn.I64Const(0x7FF);
    Fn.I64And();
    Fn.LocalSet(Exp);

    Fn.LocalGet(Bits);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.LocalSet(Mant);

    Fn.LocalGet(Exp);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(Mant);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 F80FromF64 denormal fallback");
      Fn.I64Const(0);
      Fn.LocalSet(Sig);
      Fn.LocalGet(Bits);
      Fn.I64Const(63);
      Fn.I64ShrU();
      Fn.I64Const(15);
      Fn.I64Shl();
      Fn.LocalSet(Se);
      EmitPackExt80Return(Fn, Sig, Se);
    Fn.End();

    Fn.LocalGet(Exp);
    Fn.I64Const(0x7FF);
    Fn.I64Eq();
    BranchIfMiss(Fn, 0, "Wasm64 F80FromF64 inf/nan fallback");

    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.LocalGet(Mant);
    Fn.I64Const(11);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalSet(Sig);

    Fn.LocalGet(Bits);
    Fn.I64Const(63);
    Fn.I64ShrU();
    Fn.I64Const(15);
    Fn.I64Shl();
    Fn.LocalGet(Exp);
    Fn.I64Const(15360);
    Fn.I64Add();
    Fn.I64Or();
    Fn.LocalSet(Se);
    EmitPackExt80Return(Fn, Sig, Se);

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Op);
    Fn.LocalGet(Val);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80ToF64) {
    // (param 0: i64 frame, param 1: i32 op, param 2: v128 val) -> (result v128)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::V128}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Frame = 0, Op = 1, Val = 2;
    constexpr uint32_t Sig = 3, Se = 4, Exp = 5, Bits = 6;

    Require(Fn.Block(), "Wasm64 F80ToF64 miss block");
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80ToF64 extract sig");
    Fn.LocalSet(Sig);
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 F80ToF64 extract se");
    Fn.I64Const(0xFFFF);
    Fn.I64And();
    Fn.LocalTee(Se);
    Fn.I64Const(0x7FFF);
    Fn.I64And();
    Fn.LocalTee(Exp);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(Sig);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 F80ToF64 denormal fallback");
      Fn.LocalGet(Se);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.I64Const(63);
      Fn.I64Shl();
      Fn.LocalSet(Bits);
      EmitPackScalar64Return(Fn, Bits);
    Fn.End();

    // Exact 53-bit normal in f64 range: (Sig & 0x80000000000007FF) == 0x8000000000000000 && Exp in [15361, 17406]
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x80000000000007FF)));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.I64Eq();

    Fn.LocalGet(Exp);
    Fn.I64Const(15361);
    Fn.I64Sub();
    Fn.I64Const(2045);
    Fn.I64LeU();
    Fn.I32And();
    Fn.If();
      Fn.LocalGet(Se);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.I64Const(63);
      Fn.I64Shl();
      Fn.LocalGet(Exp);
      Fn.I64Const(15360);
      Fn.I64Sub();
      Fn.I64Const(52);
      Fn.I64Shl();
      Fn.I64Or();
      Fn.LocalGet(Sig);
      Fn.I64Const(11);
      Fn.I64ShrU();
      Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
      Fn.I64And();
      Fn.I64Or();
      Fn.LocalSet(Bits);
      EmitPackScalar64Return(Fn, Bits);
    Fn.End();

    // Inexact 64->53 RNE rounding when PE is already sticky and FCW.RC == 0.
    // Require Exp in [15361, 17405] so rounding carry cannot overflow f64 max.
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.I64And();
    Fn.I64Eqz();

    Fn.LocalGet(Exp);
    Fn.I64Const(15361);
    Fn.I64Sub();
    Fn.I64Const(2044);
    Fn.I64GtU();
    Fn.I32Or();

    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(PEFlagOffset), "Wasm64 F80ToF64 load PE");
    Fn.I32Eqz();
    Fn.I32Or();

    Fn.LocalGet(Frame);
    Require(Fn.I32Load16U(FCWOffset), "Wasm64 F80ToF64 load FCW");
    Fn.I32Const(0x0C00);
    Fn.I32And();
    Fn.I32Const(0);
    Fn.I32Ne();
    Fn.I32Or();
    BranchIfMiss(Fn, 0, "Wasm64 F80ToF64 slow fallback");

    // Bits = Rem = Sig & 0x7FF; Sig = Sig >> 11 (has implicit bit 52 set).
    Fn.LocalGet(Sig);
    Fn.I64Const(0x7FF);
    Fn.I64And();
    Fn.LocalSet(Bits);
    Fn.LocalGet(Sig);
    Fn.I64Const(11);
    Fn.I64ShrU();
    Fn.LocalSet(Sig);

    // RoundUp = (Rem > 0x400) | ((Rem == 0x400) & (Sig & 1))
    Fn.LocalGet(Sig);
    Fn.LocalGet(Bits);
    Fn.I64Const(0x400);
    Fn.I64GtU();
    Fn.LocalGet(Bits);
    Fn.I64Const(0x400);
    Fn.I64Eq();
    Fn.LocalGet(Sig);
    Fn.I32WrapI64();
    Fn.I32Const(1);
    Fn.I32And();
    Fn.I32And();
    Fn.I32Or();
    Fn.I64ExtendI32U();
    Fn.I64Add();
    Fn.LocalTee(Sig);

    // If bit 53 is set, shift right by 1 and increment Exp.
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x0020000000000000)));
    Fn.I64And();
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.If();
      Fn.LocalGet(Sig);
      Fn.I64Const(1);
      Fn.I64ShrU();
      Fn.LocalSet(Sig);
      Fn.LocalGet(Exp);
      Fn.I64Const(1);
      Fn.I64Add();
      Fn.LocalSet(Exp);
    Fn.End();

    Fn.LocalGet(Se);
    Fn.I64Const(15);
    Fn.I64ShrU();
    Fn.I64Const(63);
    Fn.I64Shl();
    Fn.LocalGet(Exp);
    Fn.I64Const(15360);
    Fn.I64Sub();
    Fn.I64Const(52);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.I64Or();
    Fn.LocalSet(Bits);
    EmitPackScalar64Return(Fn, Bits);

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Op);
    Fn.LocalGet(Val);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80ToF32) {
    // (param 0: i64 frame, param 1: i32 op, param 2: v128 val) -> (result v128)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::V128}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Frame = 0, Op = 1, Val = 2;
    constexpr uint32_t Sig = 3, Se = 4, Exp = 5, Bits = 6;

    Require(Fn.Block(), "Wasm64 F80ToF32 miss block");
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80ToF32 extract sig");
    Fn.LocalSet(Sig);
    Fn.LocalGet(Val);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 F80ToF32 extract se");
    Fn.I64Const(0xFFFF);
    Fn.I64And();
    Fn.LocalTee(Se);
    Fn.I64Const(0x7FFF);
    Fn.I64And();
    Fn.LocalTee(Exp);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(Sig);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 F80ToF32 denormal fallback");
      Fn.LocalGet(Se);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.I64Const(31);
      Fn.I64Shl();
      Fn.LocalSet(Bits);
      EmitPackScalar64Return(Fn, Bits);
    Fn.End();

    // Fast path 1: Exact 24-bit normal in f32 range (zero rounding, works for all FCW).
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x800000FFFFFFFFFF)));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.I64Eq();
    Fn.LocalGet(Exp);
    Fn.I64Const(16257);
    Fn.I64Sub();
    Fn.I64Const(253);
    Fn.I64LeU();
    Fn.I32And();
    Fn.If();
      Fn.LocalGet(Se);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.I64Const(31);
      Fn.I64Shl();
      Fn.LocalGet(Exp);
      Fn.I64Const(16256);
      Fn.I64Sub();
      Fn.I64Const(23);
      Fn.I64Shl();
      Fn.I64Or();
      Fn.LocalGet(Sig);
      Fn.I64Const(40);
      Fn.I64ShrU();
      Fn.I64Const(0x7FFFFF);
      Fn.I64And();
      Fn.I64Or();
      Fn.LocalSet(Bits);
      EmitPackScalar64Return(Fn, Bits);
    Fn.End();

    // Fast path 2: Exact 53-bit normal rounded to f32 via f32.demote_f64 when RN + masked + sticky PE set.
    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(PEFlagOffset), "Wasm64 F80ToF32 load PE");
    Fn.I32Eqz();
    Fn.LocalGet(Frame);
    Require(Fn.I32Load16U(FCWOffset), "Wasm64 F80ToF32 load FCW");
    Fn.I32Const(0x0C3F);
    Fn.I32And();
    Fn.I32Const(0x003F);
    Fn.I32Ne();
    Fn.I32Or();
    Fn.LocalGet(Sig);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x80000000000007FF)));
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.I64Ne();
    Fn.I32Or();
    Fn.LocalGet(Exp);
    Fn.I64Const(16257);
    Fn.I64Sub();
    Fn.I64Const(252);
    Fn.I64GtU();
    Fn.I32Or();
    BranchIfMiss(Fn, 0, "Wasm64 F80ToF32 slow fallback");

    Fn.LocalGet(Se);
    Fn.I64Const(15);
    Fn.I64ShrU();
    Fn.I64Const(63);
    Fn.I64Shl();
    Fn.LocalGet(Exp);
    Fn.I64Const(15360);
    Fn.I64Sub();
    Fn.I64Const(52);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalGet(Sig);
    Fn.I64Const(11);
    Fn.I64ShrU();
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.I64Or();
    Fn.F64ReinterpretI64();
    Fn.F32DemoteF64();
    Fn.I32ReinterpretF32();
    Fn.I64ExtendI32U();
    Fn.LocalSet(Bits);
    EmitPackScalar64Return(Fn, Bits);

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Op);
    Fn.LocalGet(Val);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (Kind == WasmFastMemKind::F80Cmp) {
    // (param 0: i64 frame, param 1: i32 quiet, param 2: v128 lhs, param 3: v128 rhs) -> (result i64)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
       CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Frame = 0, Quiet = 1, Lhs = 2, Rhs = 3;
    constexpr uint32_t SigA = 4, SeA = 5, ExpA = 6, SigB = 7, SeB = 8, ExpB = 9;
    constexpr int64_t FlagEq = int64_t {1} << IR::FCMP_FLAG_EQ;
    constexpr int64_t FlagLt = int64_t {1} << IR::FCMP_FLAG_LT;

    Require(Fn.Block(), "Wasm64 F80Cmp miss block");
    Fn.LocalGet(Lhs);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80Cmp extract SigA");
    Fn.LocalSet(SigA);
    Fn.LocalGet(Lhs);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 F80Cmp extract SeA");
    Fn.I64Const(0xFFFF);
    Fn.I64And();
    Fn.LocalTee(SeA);
    Fn.I64Const(0x7FFF);
    Fn.I64And();
    Fn.LocalSet(ExpA);

    Fn.LocalGet(Rhs);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 F80Cmp extract SigB");
    Fn.LocalSet(SigB);
    Fn.LocalGet(Rhs);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 F80Cmp extract SeB");
    Fn.I64Const(0xFFFF);
    Fn.I64And();
    Fn.LocalTee(SeB);
    Fn.I64Const(0x7FFF);
    Fn.I64And();
    Fn.LocalSet(ExpB);

    // Require both operands to be either +-0 (Exp==0 && Sig==0) or normal (1 <= Exp <= 32766 && Sig.bit63==1).
    auto CheckNormalOrZero = [&](uint32_t ExpL, uint32_t SigL) {
      Fn.LocalGet(ExpL);
      Fn.I64Const(0x7FFF);
      Fn.I64Eq();
      BranchIfMiss(Fn, 0, "Wasm64 F80Cmp inf/nan fallback");
      Fn.LocalGet(ExpL);
      Fn.I64Eqz();
      Fn.If();
        Fn.LocalGet(SigL);
        Fn.I64Eqz();
        Fn.I32Eqz();
        BranchIfMiss(Fn, 1, "Wasm64 F80Cmp denormal fallback");
      Fn.Else();
        Fn.LocalGet(SigL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64And();
        Fn.I64Eqz();
        BranchIfMiss(Fn, 1, "Wasm64 F80Cmp unnormal fallback");
      Fn.End();
    };
    CheckNormalOrZero(ExpA, SigA);
    CheckNormalOrZero(ExpB, SigB);

    // Both zero -> EQ (+0.0 == -0.0)
    Fn.LocalGet(ExpA);
    Fn.LocalGet(ExpB);
    Fn.I64Or();
    Fn.I64Eqz();
    Fn.If();
      Fn.I64Const(FlagEq);
      Fn.Return();
    Fn.End();

    // Canonicalize zero signs to 0: SeA = (ExpA == 0) ? 0 : (SeA >> 15)
    Fn.LocalGet(ExpA);
    Fn.I64Eqz();
    Fn.If();
      Fn.I64Const(0);
      Fn.LocalSet(SeA);
    Fn.Else();
      Fn.LocalGet(SeA);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.LocalSet(SeA);
    Fn.End();

    Fn.LocalGet(ExpB);
    Fn.I64Eqz();
    Fn.If();
      Fn.I64Const(0);
      Fn.LocalSet(SeB);
    Fn.Else();
      Fn.LocalGet(SeB);
      Fn.I64Const(15);
      Fn.I64ShrU();
      Fn.LocalSet(SeB);
    Fn.End();

    // Different signs: A < B iff A is negative (SeA != 0)
    Fn.LocalGet(SeA);
    Fn.LocalGet(SeB);
    Fn.I64Ne();
    Fn.If();
      Fn.LocalGet(SeA);
      Fn.I64Eqz();
      Fn.If();
        Fn.I64Const(0);
        Fn.Return();
      Fn.Else();
        Fn.I64Const(FlagLt);
        Fn.Return();
      Fn.End();
    Fn.End();

    // Same sign: check exact equality first
    Fn.LocalGet(ExpA);
    Fn.LocalGet(ExpB);
    Fn.I64Eq();
    Fn.LocalGet(SigA);
    Fn.LocalGet(SigB);
    Fn.I64Eq();
    Fn.I32And();
    Fn.If();
      Fn.I64Const(FlagEq);
      Fn.Return();
    Fn.End();

    // magLt = (ExpA < ExpB) || (ExpA == ExpB && SigA < SigB)
    // Positive (SeA == 0): A < B iff magLt; Negative (SeA != 0): A < B iff !magLt
    Fn.LocalGet(ExpA);
    Fn.LocalGet(ExpB);
    Fn.I64LtU();
    Fn.LocalGet(ExpA);
    Fn.LocalGet(ExpB);
    Fn.I64Eq();
    Fn.LocalGet(SigA);
    Fn.LocalGet(SigB);
    Fn.I64LtU();
    Fn.I32And();
    Fn.I32Or();
    Fn.LocalGet(SeA);
    Fn.I32WrapI64();
    Fn.I32Xor();
    Fn.If();
      Fn.I64Const(FlagLt);
      Fn.Return();
    Fn.End();
    Fn.I64Const(0);
    Fn.Return();

    Fn.End(); // miss
    Fn.LocalGet(Frame);
    Fn.LocalGet(Quiet);
    Fn.LocalGet(Lhs);
    Fn.LocalGet(Rhs);
    Fn.Call(FallbackLocalImport);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  // Binary arithmetic: F80Add, F80Sub, F80Mul, F80Div
  // (param 0: i64 frame, param 1: i32 op, param 2: v128 lhs, param 3: v128 rhs) -> (result v128)
  CodeEmitter::FunctionType Type {
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128},
    {CodeEmitter::ValType::V128}};
  CodeEmitter::FunctionEmitter Fn {
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I32, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128},
    {CodeEmitter::ValType::I32, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
  constexpr uint32_t Frame = 0, Op = 1, Lhs = 2, Rhs = 3;
  constexpr uint32_t FCW = 4;
  constexpr uint32_t SigA = 5, SeA = 6, ExpA = 7;
  constexpr uint32_t SigB = 8, SeB = 9, ExpB = 10;
  constexpr uint32_t BitsA = 11, BitsB = 12, ResBits = 13;
  constexpr uint32_t Bits32A = 14, Bits32B = 15, ResBits32 = 16;
  constexpr uint32_t T0 = 17, T1 = 18, T2 = 19, T3 = 20, T4 = 21, T5 = 22;

  Require(Fn.Block(), "Wasm64 F80Bin miss block");

  // Require sticky PE already set + RN rounding + all 6 x87 exceptions masked.
  Fn.LocalGet(Frame);
  Require(Fn.I32Load8U(PEFlagOffset), "Wasm64 F80Bin load PE");
  Fn.I32Eqz();
  Fn.LocalGet(Frame);
  Require(Fn.I32Load16U(FCWOffset), "Wasm64 F80Bin load FCW");
  Fn.LocalTee(FCW);
  Fn.I32Const(0x0C3F);
  Fn.I32And();
  Fn.I32Const(0x003F);
  Fn.I32Ne();
  Fn.I32Or();
  BranchIfMiss(Fn, 0, "Wasm64 F80Bin FCW/PE mismatch");

  Fn.LocalGet(Lhs);
  Require(Fn.I64x2ExtractLane(0), "Wasm64 F80Bin SigA");
  Fn.LocalSet(SigA);
  Fn.LocalGet(Lhs);
  Require(Fn.I64x2ExtractLane(1), "Wasm64 F80Bin SeA");
  Fn.I64Const(0xFFFF);
  Fn.I64And();
  Fn.LocalTee(SeA);
  Fn.I64Const(0x7FFF);
  Fn.I64And();
  Fn.LocalSet(ExpA);

  Fn.LocalGet(Rhs);
  Require(Fn.I64x2ExtractLane(0), "Wasm64 F80Bin SigB");
  Fn.LocalSet(SigB);
  Fn.LocalGet(Rhs);
  Require(Fn.I64x2ExtractLane(1), "Wasm64 F80Bin SeB");
  Fn.I64Const(0xFFFF);
  Fn.I64And();
  Fn.LocalTee(SeB);
  Fn.I64Const(0x7FFF);
  Fn.I64And();
  Fn.LocalSet(ExpB);

  if (Kind == WasmFastMemKind::F80Div) {
    Fn.LocalGet(ExpB);
    Fn.I64Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 F80Div zero/denormal divisor fallback");
  }

  // Extract PC = (FCW >> 8) & 3 into FCW.
  Fn.LocalGet(FCW);
  Fn.I32Const(8);
  Fn.I32ShrU();
  Fn.I32Const(3);
  Fn.I32And();
  Fn.LocalSet(FCW);

  // Case 1: PC == 2 (53-bit double precision — Windows MSVCRT default).
  Fn.LocalGet(FCW);
  Fn.I32Const(2);
  Fn.I32Eq();
  Fn.If();
    auto EmitLoadExactF64Bits = [&](uint32_t ExpL, uint32_t SigL, uint32_t SeL, uint32_t OutBitsL) {
      Fn.LocalGet(ExpL);
      Fn.I64Eqz();
      Fn.If();
        Fn.LocalGet(SigL);
        Fn.I64Eqz();
        Fn.I32Eqz();
        BranchIfMiss(Fn, 2, "Wasm64 F80Bin f64 denormal fallback");
        Fn.LocalGet(SeL);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(63);
        Fn.I64Shl();
        Fn.LocalSet(OutBitsL);
      Fn.Else();
        Fn.LocalGet(SigL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x80000000000007FF)));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Ne();
        Fn.LocalGet(ExpL);
        Fn.I64Const(15983);
        Fn.I64Sub();
        Fn.I64Const(800);
        Fn.I64GtU();
        Fn.I32Or();
        BranchIfMiss(Fn, 2, "Wasm64 F80Bin f64 range/prec fallback");
        Fn.LocalGet(SeL);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(63);
        Fn.I64Shl();
        Fn.LocalGet(ExpL);
        Fn.I64Const(15360);
        Fn.I64Sub();
        Fn.I64Const(52);
        Fn.I64Shl();
        Fn.I64Or();
        Fn.LocalGet(SigL);
        Fn.I64Const(11);
        Fn.I64ShrU();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
        Fn.I64And();
        Fn.I64Or();
        Fn.LocalSet(OutBitsL);
      Fn.End();
    };
    EmitLoadExactF64Bits(ExpA, SigA, SeA, BitsA);
    EmitLoadExactF64Bits(ExpB, SigB, SeB, BitsB);

    Fn.LocalGet(BitsA);
    Fn.F64ReinterpretI64();
    Fn.LocalGet(BitsB);
    Fn.F64ReinterpretI64();
    switch (Kind) {
    case WasmFastMemKind::F80Add: Fn.F64Add(); break;
    case WasmFastMemKind::F80Sub: Fn.F64Sub(); break;
    case WasmFastMemKind::F80Mul: Fn.F64Mul(); break;
    case WasmFastMemKind::F80Div: Fn.F64Div(); break;
    default: Require(false, "Wasm64 unexpected x87 binary kind"); break;
    }
    Fn.I64ReinterpretF64();
    Fn.LocalTee(ResBits);
    Fn.I64Const(52);
    Fn.I64ShrU();
    Fn.I64Const(0x7FF);
    Fn.I64And();
    Fn.LocalSet(ExpA);

    Fn.LocalGet(ResBits);
    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x000FFFFFFFFFFFFF)));
    Fn.I64And();
    Fn.LocalSet(SigA);

    Fn.LocalGet(ResBits);
    Fn.I64Const(63);
    Fn.I64ShrU();
    Fn.I64Const(15);
    Fn.I64Shl();
    Fn.LocalSet(SeA);

    Fn.LocalGet(ExpA);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(SigA);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 2, "Wasm64 F80Bin f64 subnormal result fallback");
      EmitPackExt80Return(Fn, SigA, SeA);
    Fn.End();

    Fn.LocalGet(ExpA);
    Fn.I64Const(0x7FF);
    Fn.I64Eq();
    BranchIfMiss(Fn, 1, "Wasm64 F80Bin f64 inf/nan result fallback");

    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.LocalGet(SigA);
    Fn.I64Const(11);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalSet(SigA);

    Fn.LocalGet(SeA);
    Fn.LocalGet(ExpA);
    Fn.I64Const(15360);
    Fn.I64Add();
    Fn.I64Or();
    Fn.LocalSet(SeA);
    EmitPackExt80Return(Fn, SigA, SeA);
  Fn.End();

  // Case 2: PC == 0 (24-bit single precision — Direct3D 9 default).
  Fn.LocalGet(FCW);
  Fn.I32Eqz();
  Fn.If();
    auto EmitLoadExactF32Bits = [&](uint32_t ExpL, uint32_t SigL, uint32_t SeL, uint32_t OutBitsL) {
      Fn.LocalGet(ExpL);
      Fn.I64Eqz();
      Fn.If();
        Fn.LocalGet(SigL);
        Fn.I64Eqz();
        Fn.I32Eqz();
        BranchIfMiss(Fn, 2, "Wasm64 F80Bin f32 denormal fallback");
        Fn.LocalGet(SeL);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(31);
        Fn.I64Shl();
        Fn.I32WrapI64();
        Fn.LocalSet(OutBitsL);
      Fn.Else();
        Fn.LocalGet(SigL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x800000FFFFFFFFFF)));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Ne();
        Fn.LocalGet(ExpL);
        Fn.I64Const(16333);
        Fn.I64Sub();
        Fn.I64Const(100);
        Fn.I64GtU();
        Fn.I32Or();
        BranchIfMiss(Fn, 2, "Wasm64 F80Bin f32 range/prec fallback");
        Fn.LocalGet(SeL);
        Fn.I64Const(15);
        Fn.I64ShrU();
        Fn.I64Const(31);
        Fn.I64Shl();
        Fn.LocalGet(ExpL);
        Fn.I64Const(16256);
        Fn.I64Sub();
        Fn.I64Const(23);
        Fn.I64Shl();
        Fn.I64Or();
        Fn.LocalGet(SigL);
        Fn.I64Const(40);
        Fn.I64ShrU();
        Fn.I64Const(0x7FFFFF);
        Fn.I64And();
        Fn.I64Or();
        Fn.I32WrapI64();
        Fn.LocalSet(OutBitsL);
      Fn.End();
    };
    EmitLoadExactF32Bits(ExpA, SigA, SeA, Bits32A);
    EmitLoadExactF32Bits(ExpB, SigB, SeB, Bits32B);

    Fn.LocalGet(Bits32A);
    Fn.F32ReinterpretI32();
    Fn.LocalGet(Bits32B);
    Fn.F32ReinterpretI32();
    switch (Kind) {
    case WasmFastMemKind::F80Add: Fn.F32Add(); break;
    case WasmFastMemKind::F80Sub: Fn.F32Sub(); break;
    case WasmFastMemKind::F80Mul: Fn.F32Mul(); break;
    case WasmFastMemKind::F80Div: Fn.F32Div(); break;
    default: Require(false, "Wasm64 unexpected x87 binary kind"); break;
    }
    Fn.I32ReinterpretF32();
    Fn.LocalTee(ResBits32);
    Fn.I32Const(23);
    Fn.I32ShrU();
    Fn.I32Const(0xFF);
    Fn.I32And();
    Fn.I64ExtendI32U();
    Fn.LocalSet(ExpA);

    Fn.LocalGet(ResBits32);
    Fn.I32Const(0x7FFFFF);
    Fn.I32And();
    Fn.I64ExtendI32U();
    Fn.LocalSet(SigA);

    Fn.LocalGet(ResBits32);
    Fn.I32Const(31);
    Fn.I32ShrU();
    Fn.I32Const(15);
    Fn.I32Shl();
    Fn.I64ExtendI32U();
    Fn.LocalSet(SeA);

    Fn.LocalGet(ExpA);
    Fn.I64Eqz();
    Fn.If();
      Fn.LocalGet(SigA);
      Fn.I64Eqz();
      Fn.I32Eqz();
      BranchIfMiss(Fn, 2, "Wasm64 F80Bin f32 subnormal result fallback");
      EmitPackExt80Return(Fn, SigA, SeA);
    Fn.End();

    Fn.LocalGet(ExpA);
    Fn.I64Const(0xFF);
    Fn.I64Eq();
    BranchIfMiss(Fn, 1, "Wasm64 F80Bin f32 inf/nan result fallback");

    Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
    Fn.LocalGet(SigA);
    Fn.I64Const(40);
    Fn.I64Shl();
    Fn.I64Or();
    Fn.LocalSet(SigA);

    Fn.LocalGet(SeA);
    Fn.LocalGet(ExpA);
    Fn.I64Const(16256);
    Fn.I64Add();
    Fn.I64Or();
    Fn.LocalSet(SeA);
    EmitPackExt80Return(Fn, SigA, SeA);
  Fn.End();

  // Case 3: PC == 3 (64-bit extended precision — Linux default).
  if (Kind == WasmFastMemKind::F80Mul || Kind == WasmFastMemKind::F80Add || Kind == WasmFastMemKind::F80Sub) {
    Fn.LocalGet(FCW);
    Fn.I32Const(3);
    Fn.I32Eq();
    Fn.If();
      // Require both operands to be normalized finite non-zero numbers:
      // 1 <= Exp <= 0x7FFE and integer bit (1<<63) set in Sig.
      Fn.LocalGet(ExpA);
      Fn.I64Const(1);
      Fn.I64Sub();
      Fn.I64Const(0x7FFD);
      Fn.I64GtU();

      Fn.LocalGet(ExpB);
      Fn.I64Const(1);
      Fn.I64Sub();
      Fn.I64Const(0x7FFD);
      Fn.I64GtU();
      Fn.I32Or();

      Fn.LocalGet(SigA);
      Fn.LocalGet(SigB);
      Fn.I64And();
      Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
      Fn.I64And();
      Fn.I64Eqz();
      Fn.I32Or();
      BranchIfMiss(Fn, 1, "Wasm64 F80Bin ext80 non-normal fallback");

      auto EmitExt80RNERound = [&](uint32_t SigL, uint32_t RemL, uint32_t ExpL) {
        // RoundUp = (Rem > 0x8000000000000000) | ((Rem == 0x8000000000000000) & (Sig & 1))
        Fn.LocalGet(RemL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64GtU();
        Fn.LocalGet(RemL);
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
        Fn.I64Eq();
        Fn.LocalGet(SigL);
        Fn.I32WrapI64();
        Fn.I32Const(1);
        Fn.I32And();
        Fn.I32And();
        Fn.I32Or();
        Fn.If();
          Fn.LocalGet(SigL);
          Fn.I64Const(1);
          Fn.I64Add();
          Fn.LocalTee(SigL);
          Fn.I64Eqz();
          Fn.If();
            Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
            Fn.LocalSet(SigL);
            Fn.LocalGet(ExpL);
            Fn.I64Const(1);
            Fn.I64Add();
            Fn.LocalSet(ExpL);
          Fn.End();
        Fn.End();
      };

      if (Kind == WasmFastMemKind::F80Mul) {
        // Sign = (SeA ^ SeB) & 0x8000 -> T5
        Fn.LocalGet(SeA);
        Fn.LocalGet(SeB);
        Fn.I64Xor();
        Fn.I64Const(0x8000);
        Fn.I64And();
        Fn.LocalSet(T5);

        // ExpRes = ExpA + ExpB - 16383 -> ExpA
        Fn.LocalGet(ExpA);
        Fn.LocalGet(ExpB);
        Fn.I64Add();
        Fn.I64Const(16383);
        Fn.I64Sub();
        Fn.LocalSet(ExpA);

        // 64x64 -> 128: A0=BitsA, A1=BitsB, B0=ResBits, B1=T0
        Fn.LocalGet(SigA);
        Fn.I64Const(0xFFFFFFFF);
        Fn.I64And();
        Fn.LocalSet(BitsA);
        Fn.LocalGet(SigA);
        Fn.I64Const(32);
        Fn.I64ShrU();
        Fn.LocalSet(BitsB);
        Fn.LocalGet(SigB);
        Fn.I64Const(0xFFFFFFFF);
        Fn.I64And();
        Fn.LocalSet(ResBits);
        Fn.LocalGet(SigB);
        Fn.I64Const(32);
        Fn.I64ShrU();
        Fn.LocalSet(T0);

        // P00 -> T1, P01 -> T2, P10 -> T3, P11 -> T4
        Fn.LocalGet(BitsA); Fn.LocalGet(ResBits); Fn.I64Mul(); Fn.LocalSet(T1);
        Fn.LocalGet(BitsA); Fn.LocalGet(T0); Fn.I64Mul(); Fn.LocalSet(T2);
        Fn.LocalGet(BitsB); Fn.LocalGet(ResBits); Fn.I64Mul(); Fn.LocalSet(T3);
        Fn.LocalGet(BitsB); Fn.LocalGet(T0); Fn.I64Mul(); Fn.LocalSet(T4);

        // Mid = (P00 >> 32) + (P01 & 0xFFFFFFFF) + (P10 & 0xFFFFFFFF) -> BitsA
        Fn.LocalGet(T1); Fn.I64Const(32); Fn.I64ShrU();
        Fn.LocalGet(T2); Fn.I64Const(0xFFFFFFFF); Fn.I64And(); Fn.I64Add();
        Fn.LocalGet(T3); Fn.I64Const(0xFFFFFFFF); Fn.I64And(); Fn.I64Add();
        Fn.LocalSet(BitsA);

        // Lo = (P00 & 0xFFFFFFFF) | (Mid << 32) -> SigB
        Fn.LocalGet(T1); Fn.I64Const(0xFFFFFFFF); Fn.I64And();
        Fn.LocalGet(BitsA); Fn.I64Const(32); Fn.I64Shl();
        Fn.I64Or();
        Fn.LocalSet(SigB);

        // Hi = P11 + (P01 >> 32) + (P10 >> 32) + (Mid >> 32) -> SigA
        Fn.LocalGet(T4);
        Fn.LocalGet(T2); Fn.I64Const(32); Fn.I64ShrU(); Fn.I64Add();
        Fn.LocalGet(T3); Fn.I64Const(32); Fn.I64ShrU(); Fn.I64Add();
        Fn.LocalGet(BitsA); Fn.I64Const(32); Fn.I64ShrU(); Fn.I64Add();
        Fn.LocalTee(SigA);

        // If Hi < 0 (i.e. bit 63 set): ExpA += 1; else shift (Hi, Lo) left by 1.
        Fn.I64Const(0);
        Fn.I64LtS();
        Fn.If();
          Fn.LocalGet(ExpA);
          Fn.I64Const(1);
          Fn.I64Add();
          Fn.LocalSet(ExpA);
        Fn.Else();
          Fn.LocalGet(SigA); Fn.I64Const(1); Fn.I64Shl();
          Fn.LocalGet(SigB); Fn.I64Const(63); Fn.I64ShrU();
          Fn.I64Or();
          Fn.LocalSet(SigA);
          Fn.LocalGet(SigB); Fn.I64Const(1); Fn.I64Shl();
          Fn.LocalSet(SigB);
        Fn.End();

        EmitExt80RNERound(SigA, SigB, ExpA);

        Fn.LocalGet(ExpA);
        Fn.I64Const(1);
        Fn.I64Sub();
        Fn.I64Const(0x7FFD);
        Fn.I64GtU();
        BranchIfMiss(Fn, 1, "Wasm64 F80Mul ext80 range fallback");

        Fn.LocalGet(T5);
        Fn.LocalGet(ExpA);
        Fn.I64Or();
        Fn.LocalSet(SeA);
        EmitPackExt80Return(Fn, SigA, SeA);
      } else {
        if (Kind == WasmFastMemKind::F80Sub) {
          Fn.LocalGet(SeB);
          Fn.I64Const(0x8000);
          Fn.I64Xor();
          Fn.LocalSet(SeB);
        }

        // Ensure |A| >= |B| by swapping if ExpA < ExpB || (ExpA == ExpB && SigA < SigB).
        Fn.LocalGet(ExpA);
        Fn.LocalGet(ExpB);
        Fn.I64LtU();
        Fn.LocalGet(ExpA);
        Fn.LocalGet(ExpB);
        Fn.I64Eq();
        Fn.LocalGet(SigA);
        Fn.LocalGet(SigB);
        Fn.I64LtU();
        Fn.I32And();
        Fn.I32Or();
        Fn.If();
          Fn.LocalGet(ExpA); Fn.LocalGet(ExpB); Fn.LocalSet(ExpA); Fn.LocalSet(ExpB);
          Fn.LocalGet(SigA); Fn.LocalGet(SigB); Fn.LocalSet(SigA); Fn.LocalSet(SigB);
          Fn.LocalGet(SeA); Fn.LocalGet(SeB); Fn.LocalSet(SeA); Fn.LocalSet(SeB);
        Fn.End();

        // Diff = ExpA - ExpB -> T0
        Fn.LocalGet(ExpA);
        Fn.LocalGet(ExpB);
        Fn.I64Sub();
        Fn.LocalSet(T0);

        // Align B into (T1 = SigB_aligned, T2 = Rem).
        Fn.LocalGet(T0);
        Fn.I64Eqz();
        Fn.If();
          Fn.LocalGet(SigB); Fn.LocalSet(T1);
          Fn.I64Const(0); Fn.LocalSet(T2);
        Fn.Else();
          Fn.LocalGet(T0);
          Fn.I64Const(64);
          Fn.I64LtU();
          Fn.If();
            Fn.LocalGet(SigB); Fn.LocalGet(T0); Fn.I64ShrU(); Fn.LocalSet(T1);
            Fn.LocalGet(SigB); Fn.I64Const(64); Fn.LocalGet(T0); Fn.I64Sub(); Fn.I64Shl(); Fn.LocalSet(T2);
          Fn.Else();
            Fn.I64Const(0); Fn.LocalSet(T1);
            Fn.LocalGet(T0);
            Fn.I64Const(64);
            Fn.I64Eq();
            Fn.If();
              Fn.LocalGet(SigB); Fn.LocalSet(T2);
            Fn.Else();
              Fn.I64Const(1); Fn.LocalSet(T2);
            Fn.End();
          Fn.End();
        Fn.End();

        // Same sign vs opposite sign:
        Fn.LocalGet(SeA);
        Fn.LocalGet(SeB);
        Fn.I64Xor();
        Fn.I64Const(0x8000);
        Fn.I64And();
        Fn.I64Eqz();
        Fn.If();
          // Same sign: Sum = SigA + T1 -> T3; Carry = (Sum < SigA)
          Fn.LocalGet(SigA);
          Fn.LocalGet(T1);
          Fn.I64Add();
          Fn.LocalTee(T3);
          Fn.LocalGet(SigA);
          Fn.I64LtU();
          Fn.If();
            // Rem = (T3 << 63) | (T2 >> 1) | (T2 != 0)
            Fn.LocalGet(T3); Fn.I64Const(63); Fn.I64Shl();
            Fn.LocalGet(T2); Fn.I64Const(1); Fn.I64ShrU(); Fn.I64Or();
            Fn.LocalGet(T2); Fn.I64Eqz(); Fn.I32Eqz(); Fn.I64ExtendI32U(); Fn.I64Or();
            Fn.LocalSet(T2);
            Fn.LocalGet(T3); Fn.I64Const(1); Fn.I64ShrU();
            Fn.I64Const(static_cast<int64_t>(UINT64_C(0x8000000000000000)));
            Fn.I64Or();
            Fn.LocalSet(T3);
            Fn.LocalGet(ExpA); Fn.I64Const(1); Fn.I64Add(); Fn.LocalSet(ExpA);
          Fn.End();
          Fn.LocalGet(T3); Fn.LocalSet(SigA);
        Fn.Else();
          // Opposite sign: exact cancellation -> fallback
          Fn.LocalGet(T0);
          Fn.I64Eqz();
          Fn.LocalGet(SigA);
          Fn.LocalGet(SigB);
          Fn.I64Eq();
          Fn.I32And();
          BranchIfMiss(Fn, 2, "Wasm64 F80Add/Sub exact cancellation fallback");

          // Borrow = (T2 != 0), Sub = SigA - T1 - Borrow -> SigA; Rem = 0 - T2 -> T2
          Fn.LocalGet(SigA);
          Fn.LocalGet(T1);
          Fn.I64Sub();
          Fn.LocalGet(T2);
          Fn.I64Eqz();
          Fn.I32Eqz();
          Fn.I64ExtendI32U();
          Fn.I64Sub();
          Fn.LocalTee(SigA);

          Fn.I64Eqz();
          BranchIfMiss(Fn, 2, "Wasm64 F80Add/Sub zero mantissa fallback");

          Fn.I64Const(0);
          Fn.LocalGet(T2);
          Fn.I64Sub();
          Fn.LocalSet(T2);

          // Normalize via clz(SigA) -> T4
          Fn.LocalGet(SigA);
          Fn.I64Clz();
          Fn.LocalTee(T4);
          Fn.I64Eqz();
          Fn.I32Eqz();
          Fn.If();
            Fn.LocalGet(T4);
            Fn.LocalGet(ExpA);
            Fn.I64GeU();
            BranchIfMiss(Fn, 3, "Wasm64 F80Add/Sub subnormal fallback");

            Fn.LocalGet(ExpA);
            Fn.LocalGet(T4);
            Fn.I64Sub();
            Fn.LocalSet(ExpA);

            Fn.LocalGet(SigA); Fn.LocalGet(T4); Fn.I64Shl();
            Fn.LocalGet(T2); Fn.I64Const(64); Fn.LocalGet(T4); Fn.I64Sub(); Fn.I64ShrU();
            Fn.I64Or();
            Fn.LocalSet(SigA);

            Fn.LocalGet(T2); Fn.LocalGet(T4); Fn.I64Shl();
            Fn.LocalSet(T2);
          Fn.End();
        Fn.End();

        EmitExt80RNERound(SigA, T2, ExpA);

        Fn.LocalGet(ExpA);
        Fn.I64Const(1);
        Fn.I64Sub();
        Fn.I64Const(0x7FFD);
        Fn.I64GtU();
        BranchIfMiss(Fn, 1, "Wasm64 F80Add/Sub ext80 range fallback");

        Fn.LocalGet(SeA);
        Fn.I64Const(0x8000);
        Fn.I64And();
        Fn.LocalGet(ExpA);
        Fn.I64Or();
        Fn.LocalSet(SeA);
        EmitPackExt80Return(Fn, SigA, SeA);
      }
    Fn.End();
  }

  Fn.End(); // miss
  Fn.LocalGet(Frame);
  Fn.LocalGet(Op);
  Fn.LocalGet(Lhs);
  Fn.LocalGet(Rhs);
  Fn.Call(FallbackLocalImport);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

WasmCompiledInternalHelper BuildFlushDeferredR11Helper() {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64};
  Type.Results = {CodeEmitter::ValType::I64};

  CodeEmitter::FunctionEmitter Fn(Type.Params, {CodeEmitter::ValType::I64});
  constexpr uint32_t State = 0;
  constexpr uint32_t PackedSysFlags = 1;
  constexpr uint32_t RawDeferred = 2;
  constexpr uint32_t Tmp = 3;
  constexpr uint32_t R11Offset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_R11]);

  Fn.LocalGet(PackedSysFlags);

  // Extract NZCV (bits 32..63).
  Fn.LocalGet(RawDeferred);
  Fn.I64Const(32);
  Fn.I64ShrU();
  Fn.LocalTee(Tmp);
  Fn.I64Const(0xC0000000LL);
  Fn.I64And();
  Fn.I64Const(24);
  Fn.I64ShrU();
  Fn.I64Or();
  Fn.LocalGet(Tmp);
  Fn.I64Const(0x10000000LL);
  Fn.I64And();
  Fn.I64Const(17);
  Fn.I64ShrU();
  Fn.I64Or();
  Fn.LocalGet(Tmp);
  Fn.I64Const(29);
  Fn.I64ShrU();
  Fn.I64Const(1);
  Fn.I64Xor();
  Fn.I64Const(1);
  Fn.I64And();
  Fn.I64Or();

  // Extract PF (bits 8..15).
  Fn.LocalGet(RawDeferred);
  Fn.I64Const(8);
  Fn.I64ShrU();
  Fn.I64Const(0xFF);
  Fn.I64And();
  Fn.I64Popcnt();
  Fn.I64Const(1);
  Fn.I64Xor();
  Fn.I64Const(1);
  Fn.I64And();
  Fn.I64Const(2);
  Fn.I64Shl();
  Fn.I64Or();

  // Extract AF (bit 4).
  Fn.LocalGet(RawDeferred);
  Fn.I64Const(16);
  Fn.I64And();
  Fn.I64Or();

  Fn.LocalSet(Tmp);
  Fn.LocalGet(State);
  Fn.LocalGet(Tmp);
  Require(Fn.I64Store(R11Offset), "Wasm64 helper could not store deferred syscall R11");
  Fn.LocalGet(Tmp);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size)};
}

WasmCompiledInternalHelper BuildFastMemHelper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat);

const WasmCompiledInternalHelper& GetCachedFastMemHelper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat) {
  thread_local fextl::unordered_map<uint64_t, WasmCompiledInternalHelper> Cache;
  const uint64_t Key = (static_cast<uint64_t>(Kind) << 33) |
                       (static_cast<uint64_t>(Is32BitFlat ? 1u : 0u) << 32) |
                       static_cast<uint64_t>(FallbackLocalImport);
  if (auto It = Cache.find(Key); It != Cache.end()) {
    return It->second;
  }
  auto [It, Inserted] = Cache.emplace(Key, BuildFastMemHelper(Kind, FallbackLocalImport, Is32BitFlat));
  (void)Inserted;
  return It->second;
}

WasmCompiledInternalHelper BuildFastMemHelper(WasmFastMemKind Kind, uint32_t FallbackLocalImport, bool Is32BitFlat) {
  if (Kind == WasmFastMemKind::FlushDeferredR11) {
    return BuildFlushDeferredR11Helper();
  }
  if (IsFastX87Kind(Kind)) {
    return BuildFastX87Helper(Kind, FallbackLocalImport);
  }
  const bool ProbeSpan = Kind == WasmFastMemKind::ProbeReadSpan || Kind == WasmFastMemKind::ProbeWriteSpan;
  Require(!ProbeSpan || !Is32BitFlat, "Wasm64 memory spans require the 64-bit page cache");
  const uint32_t Width = ProbeSpan ? 0 : FastMemWidth(Kind);
  const bool IsLoad = Kind == WasmFastMemKind::ProbeReadSpan || (!ProbeSpan && FastMemIsLoad(Kind));
  const bool IsVector = (Width == 16);
  const CodeEmitter::ValType ValType = IsVector ? CodeEmitter::ValType::V128 : CodeEmitter::ValType::I64;

  constexpr uint32_t FlatReadPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadStopHandlerSpillSRA);
  constexpr uint32_t FlatWritePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchSyscallHandler);
  constexpr uint32_t FlatDirtyFlagsPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTop);

  auto BranchIfMiss = [](CodeEmitter::FunctionEmitter& Fn, uint32_t Depth, const char* Msg) {
    Require(Fn.BrIfUnlikely(Depth), Msg);
  };

  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);

  // All fast-path pointers are published only while WasmGuestMemoryJitReadScope
  // holds this thread's reader stripe on GlobalGuestMemoryRWLock, so no writer
  // can mutate mappings, Flat32 tables, or dirty/SMC page state concurrently.
  // Neither loads nor stores need per-access atomics or LOCK XADD here.
  if (Is32BitFlat) {
    auto EmitAddressMiss = [Width](CodeEmitter::FunctionEmitter& Fn, uint32_t Addr) {
      Fn.LocalGet(Addr);
      if (Width == 1) {
        Fn.I64Const(static_cast<int64_t>(UINT64_C(0x100000000)));
        Fn.I64GeU();
      } else {
        // Discard only the Flat32 page index. High bits still reject addresses
        // outside 4 GiB, and the page offset checks the full access width.
        constexpr uint64_t HighAndOffset = UINT64_C(0xffffffff00000000) | WasmMemoryPageMask;
        Fn.I64Const(std::bit_cast<int64_t>(HighAndOffset));
        Fn.I64And();
        Fn.I64Const(static_cast<int64_t>(WasmMemoryPageSize - Width));
        Fn.I64GtU();
      }
    };
    if (IsLoad) {
      // (param 0: i64 addr, param 1: i64 frame) -> (result i64|v128 val, i32 fault)
      CodeEmitter::FunctionType Type {
        {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
        {ValType, CodeEmitter::ValType::I32}};
      CodeEmitter::FunctionEmitter Fn {
        {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
        {CodeEmitter::ValType::I64}};
      constexpr uint32_t Addr = 0;
      constexpr uint32_t Frame = 1;
      constexpr uint32_t TableOrHostPage = 2;

      Require(Fn.Block(), "Wasm64 Flat32 load could not open miss block");

      // FlatReadPages[0] is guaranteed 0, so Addr < 4096 naturally misses on null HostPage.
      Fn.LocalGet(Frame);
      Require(Fn.I64Load(FlatReadPtrOffset), "Wasm64 Flat32 load could not load FlatReadPtr");
      Fn.LocalTee(TableOrHostPage);
      Fn.I64Eqz();
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 load could not branch on null FlatReadPtr");

      EmitAddressMiss(Fn, Addr);
      BranchIfMiss(Fn, 0, "Wasm64 Flat32 load could not branch on precondition miss");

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
      Fn.I32Const(0);
      Fn.Return();

      Fn.End(); // miss

      Fn.LocalGet(Addr);
      Fn.LocalGet(Frame);
      Fn.I32Const(static_cast<int32_t>(Width));
      Fn.Call(FallbackLocalImport);
      Fn.LocalGet(Frame);
      Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 Flat32 load could not read fault flag");
      Fn.Return();

      const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
      return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
    }

    // Flat32 Store: (param 0: i64 addr, param 1: i64|v128 val, param 2: i64 frame) -> (result i32 fault)
    CodeEmitter::FunctionType Type {{CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64}, {CodeEmitter::ValType::I32}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64},
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64}};
    constexpr uint32_t Addr = 0;
    constexpr uint32_t Val = 1;
    constexpr uint32_t Frame = 2;
    constexpr uint32_t TableOrHostPage = 3;
    constexpr uint32_t DirtyFlagAddr = 4;

    Require(Fn.Block(), "Wasm64 Flat32 store could not open miss block");

    // FlatWritePages[0] is guaranteed 0, so Addr < 4096 naturally misses on null HostPage.
    Fn.LocalGet(Frame);
    Require(Fn.I64Load(FlatWritePtrOffset), "Wasm64 Flat32 store could not load FlatWritePtr");
    Fn.LocalTee(TableOrHostPage);
    Fn.I64Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 Flat32 store could not branch on null FlatWritePtr");

    EmitAddressMiss(Fn, Addr);
    BranchIfMiss(Fn, 0, "Wasm64 Flat32 store could not branch on precondition miss");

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

    // Bit 0 tags a single-observer Vulkan-tracked dirty page: mark FlatDirtyFlags[Addr >> 12] = 1
    // inline without leaving Wasm, then strip Bit 0 to obtain the 4KB-aligned HostPage.
    Fn.LocalGet(TableOrHostPage);
    Fn.I32WrapI64();
    Fn.I32Const(static_cast<int32_t>(FlatWritePageTrackedBit));
    Fn.I32And();
    Fn.IfUnlikely();
      Fn.LocalGet(Frame);
      Require(Fn.I64Load(FlatDirtyFlagsPtrOffset), "Wasm64 Flat32 store could not load FlatDirtyFlagsPtr");
      Fn.LocalTee(DirtyFlagAddr);
      Fn.I64Eqz();
      BranchIfMiss(Fn, 1, "Wasm64 Flat32 store could not branch on null FlatDirtyFlagsPtr");

      Fn.LocalGet(DirtyFlagAddr);
      Fn.LocalGet(Addr);
      Fn.I64Const(static_cast<int64_t>(WasmMemoryPageShift));
      Fn.I64ShrU();
      Fn.I64Add();
      Fn.LocalTee(DirtyFlagAddr);
      Require(Fn.I32Load8U(0, 0), "Wasm64 Flat32 store could not load FlatDirtyFlag byte");
      Fn.I32Eqz();
      Fn.If();
        Fn.LocalGet(DirtyFlagAddr);
        Fn.I32Const(1);
        Require(Fn.I32Store8(0, 0), "Wasm64 Flat32 store could not mark FlatDirtyFlag byte");
      Fn.End();

      Fn.LocalGet(TableOrHostPage);
      Fn.I64Const(static_cast<int64_t>(~FlatWritePageTrackedBit));
      Fn.I64And();
      Fn.LocalSet(TableOrHostPage);
    Fn.End();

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
    Fn.I32Const(0);
    Fn.Return();

    Fn.End(); // miss

    Fn.LocalGet(Addr);
    Fn.LocalGet(Val);
    Fn.LocalGet(Frame);
    Fn.I32Const(static_cast<int32_t>(Width));
    Fn.Call(FallbackLocalImport);
    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 Flat32 store could not read fault flag");
    Fn.Return();

    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  // The 64-bit helpers receive hoisted PageCachePtr and SeqReadTag = ((*SeqPtr) << 32) | Read.
  // Leave the host address on the stack on a hit and preserve the original operands for the miss path.
  auto EmitPageCacheAddress = [&](CodeEmitter::FunctionEmitter& Fn, uint32_t CacheOrEntry, uint32_t SeqReadTag) {
    constexpr uint32_t Addr = 0;
    Fn.LocalGet(CacheOrEntry);
    Fn.I64Eqz();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem could not branch on missing cache");

    // WasmMemoryPageCache::Index scaled by 32 bytes directly via shifts (zero multiply).
    // Both shifts depend only on Addr. Fold the table base into memarg offsets.
    constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
    constexpr uint32_t Scale = 5;
    constexpr uint32_t Unit = 1u << Scale;
    static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
    Fn.LocalGet(CacheOrEntry);
    Fn.LocalGet(Addr);
    Fn.I64Const(WasmMemoryPageShift - Scale);
    Fn.I64ShrU();
    Fn.LocalGet(Addr);
    Fn.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
    Fn.I64ShrU();
    Fn.I64Xor();
    Fn.I64Const((WasmMemoryPageCacheSize - 1) * Unit);
    Fn.I64And();
    Fn.I64Add();
    Fn.LocalTee(CacheOrEntry);

    // Wasm loads are little-endian. Check the entry epoch and the one
    // required permission with a single load under the JIT read scope.
    static_assert(WasmGuestAddressSpace::Read == 1 && WasmGuestAddressSpace::Write == 2);
    static_assert(offsetof(WasmMemoryPageCacheEntry, EntryEpoch) == offsetof(WasmMemoryPageCacheEntry, Perms) + sizeof(uint32_t));
    const bool RequireReadAndWrite = (Kind == WasmFastMemKind::ProbeWriteSpan);
    const uint32_t RequiredPerm =
      RequireReadAndWrite ? (WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write) :
                            (IsLoad ? WasmGuestAddressSpace::Read : WasmGuestAddressSpace::Write);
    constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
    Require(Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)), "Wasm64 FastMem could not load permission and epoch");
    Fn.I64Const(std::bit_cast<int64_t>(EpochMask | RequiredPerm));
    Fn.I64And();
    Fn.LocalGet(SeqReadTag);
    if (RequireReadAndWrite) {
      Fn.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Write));
      Fn.I64Or();
    } else if (!IsLoad) {
      Fn.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Read ^ WasmGuestAddressSpace::Write));
      Fn.I64Xor();
    }
    Fn.I64Ne();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem could not branch on permission or epoch mismatch");

    // Every valid entry has GuestPage >= 4096, so unsigned subtraction also rejects Addr < 4096.
    Fn.LocalGet(Addr);
    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage)), "Wasm64 FastMem could not load GuestPage");
    Fn.I64Sub();
    if (ProbeSpan) {
      Fn.LocalGet(1); // Last legal starting offset, computed at translation time.
    } else {
      Fn.I64Const(WasmMemoryPageSize - Width);
    }
    Fn.I64GtU();
    BranchIfMiss(Fn, 0, "Wasm64 FastMem could not branch on page or width mismatch");

    Fn.LocalGet(Addr);
    Fn.LocalGet(CacheOrEntry);
    Require(Fn.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta)), "Wasm64 FastMem could not load HostDelta");
    Fn.I64Add();
  };

  if (ProbeSpan) {
    // (addr, lastOffset, cachePtr, seqReadTag) -> translated address or zero. Never fill the
    // cache or raise a speculative fault. Misses execute the original loads.
    using VT = CodeEmitter::ValType;
    CodeEmitter::FunctionType Type {{VT::I64, VT::I64, VT::I64, VT::I64}, {VT::I64}};
    CodeEmitter::FunctionEmitter Fn {{VT::I64, VT::I64, VT::I64, VT::I64}, {}};
    Require(Fn.Block(), "Wasm64 read span could not open miss block");
    EmitPageCacheAddress(Fn, 2, 3);
    Fn.Return();
    Fn.End();
    Fn.I64Const(0);
    Fn.Return();
    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  if (IsLoad) {
    // (param 0: i64 addr, param 1: i64 frame, param 2: i64 cachePtr, param 3: i64 seqReadTag) -> (result i64|v128 val, i32 fault)
    CodeEmitter::FunctionType Type {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {ValType, CodeEmitter::ValType::I32}};
    CodeEmitter::FunctionEmitter Fn {
      {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
      {}};
    constexpr uint32_t Addr = 0;
    constexpr uint32_t Frame = 1;
    Require(Fn.Block(), "Wasm64 FastMem load could not open miss block");
    EmitPageCacheAddress(Fn, 2, 3);
    switch (Width) {
    case 1: Require(Fn.I64Load8U(0, 0), "Wasm64 FastMem load8"); break;
    case 2: Require(Fn.I64Load16U(0, 0), "Wasm64 FastMem load16"); break;
    case 4: Require(Fn.I64Load32U(0, 0), "Wasm64 FastMem load32"); break;
    case 8: Require(Fn.I64Load(0, 0), "Wasm64 FastMem load64"); break;
    case 16: Require(Fn.V128Load(0, 0), "Wasm64 FastMem load128"); break;
    }
    Fn.I32Const(0);
    Fn.Return();

    Fn.End(); // miss

    Fn.LocalGet(Addr);
    Fn.LocalGet(Frame);
    Fn.I32Const(static_cast<int32_t>(Width));
    Fn.Call(FallbackLocalImport);
    Fn.LocalGet(Frame);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 FastMem load could not read fault flag");
    Fn.Return();

    const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
    return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
  }

  // 64-bit PageCache Store: (param 0: i64 addr, param 1: i64|v128 val, param 2: i64 frame, param 3: i64 cachePtr, param 4: i64 seqReadTag) -> (result i32 fault)
  CodeEmitter::FunctionType Type {
    {CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
    {CodeEmitter::ValType::I32}};
  CodeEmitter::FunctionEmitter Fn {
    {CodeEmitter::ValType::I64, ValType, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64},
    {}};
  constexpr uint32_t Addr = 0;
  constexpr uint32_t Val = 1;
  constexpr uint32_t Frame = 2;
  Require(Fn.Block(), "Wasm64 FastMem store could not open miss block");
  EmitPageCacheAddress(Fn, 3, 4);
  Fn.LocalGet(Val);
  switch (Width) {
  case 1: Require(Fn.I64Store8(0, 0), "Wasm64 FastMem store8"); break;
  case 2: Require(Fn.I64Store16(0, 0), "Wasm64 FastMem store16"); break;
  case 4: Require(Fn.I64Store32(0, 0), "Wasm64 FastMem store32"); break;
  case 8: Require(Fn.I64Store(0, 0), "Wasm64 FastMem store64"); break;
  case 16: Require(Fn.V128Store(0, 0), "Wasm64 FastMem store128"); break;
  }
  Fn.I32Const(0);
  Fn.Return();

  Fn.End(); // miss

  Fn.LocalGet(Addr);
  Fn.LocalGet(Val);
  Fn.LocalGet(Frame);
  Fn.I32Const(static_cast<int32_t>(Width));
  Fn.Call(FallbackLocalImport);
  Fn.LocalGet(Frame);
  Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 FastMem store could not read fault flag");
  Fn.Return();

  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}
} // namespace

void EmitFlushLocalBudget(CodeEmitter::FunctionEmitter& Function) {
  constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmBudgetLocal);
  Require(Function.I64Store32(BudgetOffset), "Wasm64 could not flush local cooperative dispatch budget");
}

void EmitFlushDeferredSyscallR11(CodeEmitter::FunctionEmitter& Function, WasmFastMemTracker* FastMem) {
  constexpr uint32_t R11Offset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_R11]);
  Function.LocalGet(WasmMruWriteDeltaLocal);
  Function.I64Eqz();
  Function.I32Eqz();
  Function.If();
  if (FastMem != nullptr) {
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmPackedSysFlagsLocal);
    Function.LocalGet(WasmMruWriteDeltaLocal);
    FastMem->EmitCall(Function, WasmFastMemKind::FlushDeferredR11, 0);
    Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_R11);
    Function.I64Const(0);
    Function.LocalSet(WasmMruWriteDeltaLocal);
    Function.End();
    return;
  }
  Function.LocalGet(WasmPackedSysFlagsLocal);

  // Extract NZCV (bits 32..63).
  Function.LocalGet(WasmMruWriteDeltaLocal);
  Function.I64Const(32);
  Function.I64ShrU();
  Function.LocalTee(WasmScratchLocal0);
  Function.I64Const(0xC0000000LL);
  Function.I64And();
  Function.I64Const(24);
  Function.I64ShrU();
  Function.I64Or();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(0x10000000LL);
  Function.I64And();
  Function.I64Const(17);
  Function.I64ShrU();
  Function.I64Or();
  Function.LocalGet(WasmScratchLocal0);
  Function.I64Const(29);
  Function.I64ShrU();
  Function.I64Const(1);
  Function.I64Xor();
  Function.I64Const(1);
  Function.I64And();
  Function.I64Or();

  // Extract PF (bits 8..15).
  Function.LocalGet(WasmMruWriteDeltaLocal);
  Function.I64Const(8);
  Function.I64ShrU();
  Function.I64Const(0xFF);
  Function.I64And();
  Function.I64Popcnt();
  Function.I64Const(1);
  Function.I64Xor();
  Function.I64Const(1);
  Function.I64And();
  Function.I64Const(2);
  Function.I64Shl();
  Function.I64Or();

  // Extract AF (bit 4).
  Function.LocalGet(WasmMruWriteDeltaLocal);
  Function.I64Const(16);
  Function.I64And();
  Function.I64Or();

  Function.LocalTee(WasmScratchLocal0);
  Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_R11);
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmScratchLocal0);
  Require(Function.I64Store(R11Offset), "Wasm64 could not store deferred syscall R11");
  Function.I64Const(0);
  Function.LocalSet(WasmMruWriteDeltaLocal);
  Function.End();
}

void EmitDirectReturnDispatch(CodeEmitter::FunctionEmitter& Function,
                              std::span<const WasmDirectModuleTarget> Targets,
                              uint32_t StateParam,
                              uint32_t RipLocal) {
  if (Targets.empty()) {
    return;
  }
  if (Targets.size() <= 3) {
    for (const auto& Target : Targets) {
      Function.LocalGet(RipLocal);
      Function.I64Const(std::bit_cast<int64_t>(Target.GuestRIP));
      Function.I64Eq();
      Function.If();
      Function.LocalGet(StateParam);
      Function.ReturnCall(Target.WasmFuncIndex);
      Function.End();
    }
    return;
  }
  const size_t Mid = Targets.size() / 2;
  Function.LocalGet(RipLocal);
  Function.I64Const(std::bit_cast<int64_t>(Targets[Mid].GuestRIP));
  Function.I64LtU();
  Function.If();
  EmitDirectReturnDispatch(Function, Targets.subspan(0, Mid), StateParam, RipLocal);
  Function.Else();
  EmitDirectReturnDispatch(Function, Targets.subspan(Mid), StateParam, RipLocal);
  Function.End();
}

void EmitTailExitSequence(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask,
                          const WasmSystemImports* SystemImports, WasmImportTracker* ImportTracker,
                          bool CheckCsIdx, bool Is64BitGuest, std::optional<uint64_t> ConstNewRIP,
                          uint64_t GuestEntry, fextl::vector<size_t>* SelfReturnCallRelocs,
                          bool HasLocalBudget, bool HasDeferredSyscallR11, WasmFastMemTracker* FastMem,
                          bool IsReturnExit) {
  if (HasDeferredSyscallR11) {
    EmitFlushDeferredSyscallR11(Function, FastMem);
  }
  EmitMaterializeGuestRegisters(Function, Mask);
  if (HasLocalBudget) {
    EmitFlushLocalBudget(Function);
  }
  if (SystemImports && SystemImports->ResolveTailTarget && SystemImports->TailBlockType) {
    const bool Pure64Bit = Is64BitGuest && !CheckCsIdx;
    const std::optional<uint32_t> DirectModuleTarget =
      (Pure64Bit && ConstNewRIP && SystemImports) ? SystemImports->FindDirectModuleTarget(*ConstNewRIP) : std::nullopt;
    if (Pure64Bit && SystemImports->OmitDirectModuleEpochCheck) {
      if (ConstNewRIP) {
        if (*ConstNewRIP == GuestEntry && SelfReturnCallRelocs != nullptr) {
          Function.LocalGet(WasmStateParameter);
          SelfReturnCallRelocs->push_back(Function.ReturnCallPlaceholder1Byte());
          return;
        }
        if (DirectModuleTarget.has_value()) {
          Function.LocalGet(WasmStateParameter);
          Function.ReturnCall(*DirectModuleTarget);
          return;
        }
      } else {
        const auto DirectDynamicTargets =
          IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets;
        if (!DirectDynamicTargets.empty()) {
          EmitDirectReturnDispatch(Function, DirectDynamicTargets, WasmStateParameter, WasmScratchLocal1);
        }
      }
    }

    // Inline WasmTailCache probe (WasmScratchLocal1 already holds NewRIP from Op_ExitFunction):
    //   WasmScratchLocal0 = TailCachePtr (Pointers.L2Pointer), then Slot on hit
    //   WasmScratchLocal1 = NewRIP -> CacheKey
    //   WasmScratchLocal2 = GlobalTailEpochPtr -> EntryPtr
    Require(Function.Block(), "Wasm64 could not open TailCache miss block");
    constexpr uint32_t TailCachePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.L2Pointer);
    constexpr uint32_t GlobalTailEpochPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.MonoBackpatcherWrite);
    constexpr uint32_t CompatTagOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadPauseHandlerSpillSRA);
    constexpr uint32_t ExpectedCsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopFillSRA);
    constexpr uint32_t CsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.cs_idx);

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(TailCachePtrOffset), "Wasm64 could not load TailCache pointer at tail exit");
    Function.LocalTee(WasmScratchLocal0);
    Function.I64Eqz();
    Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on null TailCache pointer");

    if (CheckCsIdx) {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load16U(CsIdxOffset), "Wasm64 could not load cs_idx at tail exit");
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load(ExpectedCsIdxOffset), "Wasm64 could not load expected cs_idx at tail exit");
      Function.I32Ne();
      Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on cs_idx mismatch");
    }

    constexpr uint32_t Entries = offsetof(WasmTailCache, Entries);
    if (Pure64Bit && ConstNewRIP && *ConstNewRIP == GuestEntry && SelfReturnCallRelocs != nullptr) {
      // Self-call fast path: check full 64-bit LocalEpoch == *GlobalTailEpochPtr, then tail-call self directly.
      Function.LocalGet(WasmScratchLocal0);
      Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load TailCache LocalEpoch");
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
      Require(Function.I64Load(0), "Wasm64 could not load global TailCache epoch");
      Function.I64Ne();
      Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on TailCache epoch mismatch");

      Function.LocalGet(WasmStateParameter);
      SelfReturnCallRelocs->push_back(Function.ReturnCallPlaceholder1Byte());
    } else if (DirectModuleTarget.has_value()) {
      // Cross-region direct call/jump within the same Wasm module (epoch-checked for SMC safety).
      Function.LocalGet(WasmScratchLocal0);
      Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load TailCache LocalEpoch");
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
      Require(Function.I64Load(0), "Wasm64 could not load global TailCache epoch");
      Function.I64Ne();
      Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on TailCache epoch mismatch");

      Function.LocalGet(WasmStateParameter);
      Function.ReturnCall(*DirectModuleTarget);
    } else {
      const auto DirectDynamicTargets =
        IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets;
      if (Pure64Bit && !ConstNewRIP && !DirectDynamicTargets.empty() &&
          !SystemImports->OmitDirectModuleEpochCheck) {
        Function.LocalGet(WasmScratchLocal0);
        Require(Function.I64Load(offsetof(WasmTailCache, LocalEpoch)), "Wasm64 could not load TailCache LocalEpoch");
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
        Require(Function.I64Load(0), "Wasm64 could not load global TailCache epoch");
        Function.I64Eq();
        Function.IfLikely();
        EmitDirectReturnDispatch(Function, DirectDynamicTargets, WasmStateParameter, WasmScratchLocal1);
        Function.End();
      }
      if (Pure64Bit && ConstNewRIP) {
        // Constant-RIP TailCache probe: skip Compat32Tag and runtime hash math.
        // Check GuestRIP first so misses skip the dependent GlobalTailEpochPtr load.
        const uint32_t EntryByteOff = static_cast<uint32_t>(
          Entries + WasmTailCache::Index(*ConstNewRIP) * sizeof(WasmTailCacheEntry));
        Function.LocalGet(WasmScratchLocal0);
        Require(Function.I64Load(EntryByteOff + offsetof(WasmTailCacheEntry, GuestRIP)),
                "Wasm64 could not load constant-RIP TailCache entry GuestRIP");
        Function.I64Const(std::bit_cast<int64_t>(*ConstNewRIP));
        Function.I64Ne();
        Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on constant-RIP TailCache GuestRIP miss");

        Function.LocalGet(WasmScratchLocal0);
        Require(Function.I64Load(EntryByteOff + offsetof(WasmTailCacheEntry, Slot)),
                "Wasm64 could not load constant-RIP TailCache slot/epoch");
        Function.LocalTee(WasmScratchLocal1);
        Function.I64Const(32);
        Function.I64ShrU();
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
        Require(Function.I64Load32U(0), "Wasm64 could not load global TailCache epoch");
        Function.I64Ne();
        Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on constant-RIP TailCache entry epoch miss");

        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmScratchLocal1);
        Function.I32WrapI64();
        Function.I64ExtendI32U();
        Function.ReturnCallIndirect(*SystemImports->TailBlockType);
      } else {
        if (!Pure64Bit) {
          // CacheKey = NewRIP | Compat32Tag
          Function.LocalGet(WasmScratchLocal1);
          Function.LocalGet(WasmStateParameter);
          Require(Function.I64Load(CompatTagOffset), "Wasm64 could not load compat32 tag at tail exit");
          Function.I64Or();
          Function.LocalTee(WasmScratchLocal1);

          // Mixed = CacheKey ^ (CacheKey >> 16) ^ (CacheKey >> 48)
          Function.LocalGet(WasmScratchLocal1);
          Function.I64Const(16);
          Function.I64ShrU();
          Function.I64Xor();
          Function.LocalGet(WasmScratchLocal1);
          Function.I64Const(48);
          Function.I64ShrU();
          Function.I64Xor();
          Function.I64Const(static_cast<int64_t>(WasmTailCacheSize - 1));
          Function.I64And();
          Function.I64Const(4);
          Function.I64Shl();
        } else {
          // Shift-only pure-64 hash: ((NewRIP << 4) ^ (NewRIP >> 12)) & ((Size - 1) << 4)
          Function.LocalGet(WasmScratchLocal1);
          Function.I64Const(4);
          Function.I64Shl();
          Function.LocalGet(WasmScratchLocal1);
          Function.I64Const(12);
          Function.I64ShrU();
          Function.I64Xor();
          Function.I64Const(static_cast<int64_t>((WasmTailCacheSize - 1) << 4));
          Function.I64And();
        }
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Add();
        Function.LocalTee(WasmScratchLocal2);

        // Check GuestRIP first so misses skip the dependent GlobalTailEpochPtr load.
        Require(Function.I64Load(Entries + offsetof(WasmTailCacheEntry, GuestRIP)),
                "Wasm64 could not load TailCache entry GuestRIP");
        Function.LocalGet(WasmScratchLocal1);
        Function.I64Ne();
        Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on TailCache GuestRIP miss");

        Function.LocalGet(WasmScratchLocal2);
        Require(Function.I64Load(Entries + offsetof(WasmTailCacheEntry, Slot)),
                "Wasm64 could not load TailCache slot/epoch");
        Function.LocalTee(WasmScratchLocal1);
        Function.I64Const(32);
        Function.I64ShrU();
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(GlobalTailEpochPtrOffset), "Wasm64 could not load global TailCache epoch pointer");
        Require(Function.I64Load32U(0), "Wasm64 could not load global TailCache epoch");
        Function.I64Ne();
        Require(Function.BrIfUnlikely(0), "Wasm64 could not branch on TailCache entry epoch miss");

        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmScratchLocal1);
        Function.I32WrapI64();
        Function.I64ExtendI32U();
        Function.ReturnCallIndirect(*SystemImports->TailBlockType);
      }
    }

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
  } else if (Is64BitGuest && !CheckCsIdx && SystemImports) {
    if (ConstNewRIP) {
      if (const auto DirectTarget = SystemImports->FindDirectModuleTarget(*ConstNewRIP); DirectTarget.has_value()) {
        Function.LocalGet(WasmStateParameter);
        Function.ReturnCall(*DirectTarget);
      }
    } else {
      const auto DirectDynamicTargets =
        IsReturnExit ? SystemImports->DirectModuleReturnTargets : SystemImports->DirectModuleIndirectTargets;
      if (!DirectDynamicTargets.empty()) {
        EmitDirectReturnDispatch(Function, DirectDynamicTargets, WasmStateParameter, WasmScratchLocal1);
      }
    }
  }
  Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
  Function.Return();
}

struct DeferredSelfLoopTail {
  size_t CondJumpIdx = 0;
  IR::OpSize CompareSize = IR::OpSize::i64Bit;
  IR::OrderedNodeWrapper Cmp1 {};
  IR::OrderedNodeWrapper Cmp2 {};
  IR::CondClass EffectiveCond = IR::CondClass::AL;
  bool FirstOpIsGuestOpcode = false;
  fextl::vector<size_t> SkipIndices;
  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> ReplayNodes;

  bool ShouldSkip(size_t Idx) const {
    for (size_t Skip : SkipIndices) {
      if (Skip == Idx) {
        return true;
      }
    }
    return false;
  }
};

static std::optional<IR::CondClass> NormalizeDeferredSelfLoopCond(IR::CondClass Cond, uint32_t CarryInvertCount) {
  switch (Cond) {
  case IR::CondClass::FLU: Cond = IR::CondClass::SLT; break;
  case IR::CondClass::FGE: Cond = IR::CondClass::SGE; break;
  case IR::CondClass::FLEU: Cond = IR::CondClass::SLE; break;
  case IR::CondClass::FGT: Cond = IR::CondClass::SGT; break;
  case IR::CondClass::FU:
  case IR::CondClass::FNU:
  case IR::CondClass::AL:
  case IR::CondClass::VS:
  case IR::CondClass::VC:
    return std::nullopt;
  default:
    break;
  }
  switch (Cond) {
  case IR::CondClass::EQ:
  case IR::CondClass::NEQ:
  case IR::CondClass::SGE:
  case IR::CondClass::SLT:
  case IR::CondClass::SGT:
  case IR::CondClass::SLE:
  case IR::CondClass::MI:
  case IR::CondClass::PL:
    return Cond;
  case IR::CondClass::UGE:
  case IR::CondClass::ULT:
  case IR::CondClass::UGT:
  case IR::CondClass::ULE:
    if ((CarryInvertCount & 1u) != 0) {
      switch (Cond) {
      case IR::CondClass::UGE: return IR::CondClass::ULT;
      case IR::CondClass::ULT: return IR::CondClass::UGE;
      case IR::CondClass::UGT: return IR::CondClass::ULT;
      case IR::CondClass::ULE: return IR::CondClass::UGE;
      default: break;
      }
    }
    return Cond;
  default:
    return std::nullopt;
  }
}

static bool IsInlineValueWrapper(const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
  if (Value.IsInvalid() || Value.IsImmediate()) {
    return false;
  }
  const auto Op = IR.GetOp<IR::IROp_Header>(Value)->Op;
  return Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
}

static std::optional<IR::PhysicalRegister> PhysicalRegForValue(const IR::IRListView& IR, IR::OrderedNodeWrapper Value) {
  if (Value.IsInvalid() || IsInlineValueWrapper(IR, Value)) {
    return std::nullopt;
  }
  return Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
}

static std::optional<DeferredSelfLoopTail> MatchDeferredSelfLoopTail(const IR::IRListView& IR, IR::Ref BlockNode,
                                                                     const IR::IROp_Header* SelfLoopBranch) {
  if (!SelfLoopBranch) {
    return std::nullopt;
  }
  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> Ops;
  std::optional<size_t> CondJumpIdxOpt;
  for (auto [CodeNode, IROp] : IR.GetCode(BlockNode)) {
    Ops.push_back({CodeNode, IROp});
    if (IROp == SelfLoopBranch) {
      CondJumpIdxOpt = Ops.size() - 1;
      break;
    }
  }
  if (!CondJumpIdxOpt.has_value() || *CondJumpIdxOpt == 0) {
    return std::nullopt;
  }
  const size_t CondJumpIdx = *CondJumpIdxOpt;
  const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Ops[CondJumpIdx].first);
  if (!Jump) {
    return std::nullopt;
  }
  if (!Jump->FromNZCV) {
    // Direct compare-and-branch self-loops (e.g. riscv64 bne/blt/bge or folded x86_64 CondJump)
    // already carry their compare operands and condition directly on CondJump.
    if (Jump->CompareSize != IR::OpSize::i32Bit && Jump->CompareSize != IR::OpSize::i64Bit) {
      return std::nullopt;
    }
    if (Jump->Cmp1.IsInvalid() || Jump->Cmp2.IsInvalid()) {
      return std::nullopt;
    }
    const auto EffectiveCond = NormalizeDeferredSelfLoopCond(Jump->Cond, 0);
    if (!EffectiveCond.has_value()) {
      return std::nullopt;
    }
    for (size_t Idx = 0; Idx < CondJumpIdx; ++Idx) {
      switch (Ops[Idx].second->Op) {
      case IR::IROps::OP_SYSCALL:
      case IR::IROps::OP_WASMSYSCALL:
      case IR::IROps::OP_THUNK:
      case IR::IROps::OP_BREAK:
      case IR::IROps::OP_EXITFUNCTION:
      case IR::IROps::OP_CALLBACKRETURN:
      case IR::IROps::OP_JUMP:
      case IR::IROps::OP_CONDJUMP:
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED:
      case IR::IROps::OP_CONTEXTCLEAR:
        return std::nullopt;
      default:
        break;
      }
    }
    DeferredSelfLoopTail Result;
    Result.CondJumpIdx = CondJumpIdx;
    Result.CompareSize = Jump->CompareSize;
    Result.Cmp1 = Jump->Cmp1;
    Result.Cmp2 = Jump->Cmp2;
    Result.EffectiveCond = *EffectiveCond;
    for (size_t Idx = 0; Idx < Ops.size(); ++Idx) {
      if (Ops[Idx].second->Op != IR::IROps::OP_BEGINBLOCK) {
        Result.FirstOpIsGuestOpcode = (Ops[Idx].second->Op == IR::IROps::OP_GUESTOPCODE);
        break;
      }
    }
    return Result;
  }

  auto IsIgnorableMeta = [](IR::IROps Op) {
    return Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INVALIDATEFLAGS ||
           Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_CONSTANT;
  };

  uint32_t CarryInvertCount = 0;
  fextl::vector<size_t> CarryInvertIndices;
  ssize_t StorePFIdx = -1;
  ssize_t StoreAFIdx = -1;
  ssize_t CompareIdx = -1;

  for (ssize_t Idx = static_cast<ssize_t>(CondJumpIdx) - 1; Idx >= 0; --Idx) {
    const auto Op = Ops[Idx].second->Op;
    if (IsIgnorableMeta(Op) || Op == IR::IROps::OP_STOREREGISTER || Op == IR::IROps::OP_COPY ||
        Op == IR::IROps::OP_BFE) {
      continue;
    }
    if (Op == IR::IROps::OP_STORECONTEXT) {
      const auto* Store = IR.GetOp<IR::IROp_StoreContext>(Ops[Idx].first);
      const uint32_t Bytes = ContextAccessBytes(Ops[Idx].second->Size);
      constexpr uint32_t NZCVOff = offsetof(FEXCore::Core::CPUState, flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
      const bool OverlapsNZCV = Store->Offset < NZCVOff + sizeof(uint32_t) && Store->Offset + Bytes > NZCVOff;
      if (!ContextAccessOverlapsRawFlags(Store->Offset, Bytes) && !OverlapsNZCV) {
        continue;
      }
      return std::nullopt;
    }
    if (Op == IR::IROps::OP_CARRYINVERT) {
      ++CarryInvertCount;
      CarryInvertIndices.push_back(static_cast<size_t>(Idx));
      continue;
    }
    if (Op == IR::IROps::OP_STOREPF && StorePFIdx < 0) {
      StorePFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_STOREAF && StoreAFIdx < 0) {
      StoreAFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_SUBWITHFLAGS || Op == IR::IROps::OP_SUBNZCV) {
      CompareIdx = Idx;
      break;
    }
    return std::nullopt;
  }
  if (CompareIdx < 0) {
    return std::nullopt;
  }

  const auto EffectiveCond = NormalizeDeferredSelfLoopCond(Jump->Cond, CarryInvertCount);
  if (!EffectiveCond.has_value()) {
    return std::nullopt;
  }

  const auto [CompareNode, CompareHeader] = Ops[CompareIdx];
  if (CompareHeader->Size != IR::OpSize::i32Bit && CompareHeader->Size != IR::OpSize::i64Bit) {
    return std::nullopt;
  }
  IR::OrderedNodeWrapper Cmp1 {};
  IR::OrderedNodeWrapper Cmp2 {};
  std::optional<IR::PhysicalRegister> CompareDest;
  if (CompareHeader->Op == IR::IROps::OP_SUBWITHFLAGS) {
    const IR::PhysicalRegister Dest(CompareNode);
    if (Dest.IsInvalid() ||
        !(Dest.AsRegClass() == IR::RegClass::GPR ||
          (Dest.AsRegClass() == IR::RegClass::GPRFixed && Dest.Reg == GuestPFRegister))) {
      return std::nullopt;
    }
    CompareDest = Dest;
    const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(CompareNode);
    Cmp1 = Sub->Src1;
    Cmp2 = Sub->Src2;
  } else {
    const auto* Sub = IR.GetOp<IR::IROp_SubNZCV>(CompareNode);
    Cmp1 = Sub->Src1;
    Cmp2 = Sub->Src2;
  }
  if (Cmp1.IsInvalid() || Cmp2.IsInvalid()) {
    return std::nullopt;
  }

  if (StoreAFIdx < 0) {
    ssize_t ScanIdx = CompareIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[ScanIdx].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 && Ops[ScanIdx].second->Op == IR::IROps::OP_STOREAF) {
      StoreAFIdx = ScanIdx;
    }
  }
  ssize_t AfHelperIdx = -1;
  std::optional<IR::PhysicalRegister> AfHelperDest;
  if (StoreAFIdx >= 0) {
    const ssize_t FirstFlagIdx = (StoreAFIdx < CompareIdx) ? StoreAFIdx : CompareIdx;
    ssize_t ScanIdx = FirstFlagIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[ScanIdx].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 &&
        (Ops[ScanIdx].second->Op == IR::IROps::OP_XOR || Ops[ScanIdx].second->Op == IR::IROps::OP_NOT) &&
        Ops[ScanIdx].second->Size <= IR::OpSize::i64Bit) {
      const IR::PhysicalRegister HelperDest(Ops[ScanIdx].first);
      const auto* StoreAF = IR.GetOp<IR::IROp_StoreAF>(Ops[StoreAFIdx].first);
      const auto StoreAFValReg = PhysicalRegForValue(IR, StoreAF->Value);
      if (!HelperDest.IsInvalid() &&
          (HelperDest.AsRegClass() == IR::RegClass::GPR ||
           (HelperDest.AsRegClass() == IR::RegClass::GPRFixed && HelperDest.Reg == GuestAFRegister)) &&
          StoreAFValReg.has_value() && *StoreAFValReg == HelperDest) {
        AfHelperIdx = ScanIdx;
        AfHelperDest = HelperDest;
      }
    }
  }

  fextl::vector<size_t> DeferredIndices;
  if (AfHelperIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(AfHelperIdx));
  }
  DeferredIndices.push_back(static_cast<size_t>(CompareIdx));
  if (StoreAFIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(StoreAFIdx));
  }
  if (StorePFIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(StorePFIdx));
  }
  for (size_t Idx : CarryInvertIndices) {
    DeferredIndices.push_back(Idx);
  }
  std::sort(DeferredIndices.begin(), DeferredIndices.end());
  const size_t StartIdx = DeferredIndices.front();

  auto IsDeferredIdx = [&](size_t Idx) {
    for (size_t D : DeferredIndices) {
      if (D == Idx) {
        return true;
      }
    }
    return false;
  };

  // Collect all input registers read by deferred ops and fused compare.
  fextl::vector<IR::PhysicalRegister> DeferredInputRegs;
  auto AddInputReg = [&](IR::OrderedNodeWrapper Val) {
    if (auto R = PhysicalRegForValue(IR, Val)) {
      DeferredInputRegs.push_back(*R);
    }
  };
  AddInputReg(Cmp1);
  AddInputReg(Cmp2);
  if (AfHelperIdx >= 0) {
    const auto [HNode, HOp] = Ops[AfHelperIdx];
    if (HOp->Op == IR::IROps::OP_XOR) {
      const auto* Xor = IR.GetOp<IR::IROp_Xor>(HNode);
      AddInputReg(Xor->Src1);
      AddInputReg(Xor->Src2);
    } else {
      const auto* Not = IR.GetOp<IR::IROp_Not>(HNode);
      AddInputReg(Not->Src);
    }
  } else if (StoreAFIdx >= 0) {
    AddInputReg(IR.GetOp<IR::IROp_StoreAF>(Ops[StoreAFIdx].first)->Value);
  }
  if (StorePFIdx >= 0) {
    const auto PFVal = IR.GetOp<IR::IROp_StorePF>(Ops[StorePFIdx].first)->Value;
    const auto PFReg = PhysicalRegForValue(IR, PFVal);
    if (!CompareDest.has_value() || !PFReg.has_value() || *PFReg != *CompareDest) {
      AddInputReg(PFVal);
    }
  }

  fextl::vector<IR::PhysicalRegister> DeferredWrittenRegs;
  if (CompareDest.has_value()) {
    DeferredWrittenRegs.push_back(*CompareDest);
  }
  if (AfHelperDest.has_value()) {
    DeferredWrittenRegs.push_back(*AfHelperDest);
    const auto Cmp1Reg = PhysicalRegForValue(IR, Cmp1);
    const auto Cmp2Reg = PhysicalRegForValue(IR, Cmp2);
    if ((Cmp1Reg.has_value() && *Cmp1Reg == *AfHelperDest) ||
        (Cmp2Reg.has_value() && *Cmp2Reg == *AfHelperDest)) {
      return std::nullopt;
    }
    if (StorePFIdx >= 0) {
      const auto PFReg = PhysicalRegForValue(IR, IR.GetOp<IR::IROp_StorePF>(Ops[StorePFIdx].first)->Value);
      if (PFReg.has_value() && *PFReg == *AfHelperDest) {
        return std::nullopt;
      }
    }
  }

  auto RegInList = [](const fextl::vector<IR::PhysicalRegister>& List, IR::PhysicalRegister Reg) {
    for (const auto& Item : List) {
      if (Item == Reg) {
        return true;
      }
    }
    return false;
  };

  // Verify Cmp1/Cmp2 are not defined/clobbered inside [StartIdx, CompareIdx - 1]
  // and that all non-deferred ops in [StartIdx, CondJumpIdx) have no data hazards.
  for (size_t Idx = StartIdx; Idx < CondJumpIdx; ++Idx) {
    if (IsDeferredIdx(Idx)) {
      continue;
    }
    const auto [Node, Header] = Ops[Idx];
    if (IsIgnorableMeta(Header->Op)) {
      continue;
    }
    IR::OrderedNodeWrapper SrcWrapper {};
    bool HasDstReg = true;
    if (Header->Op == IR::IROps::OP_STOREREGISTER) {
      SrcWrapper = IR.GetOp<IR::IROp_StoreRegister>(Node)->Value;
    } else if (Header->Op == IR::IROps::OP_STORECONTEXT) {
      SrcWrapper = IR.GetOp<IR::IROp_StoreContext>(Node)->Value;
      HasDstReg = false;
    } else if (Header->Op == IR::IROps::OP_COPY) {
      SrcWrapper = IR.GetOp<IR::IROp_Copy>(Node)->Source;
    } else if (Header->Op == IR::IROps::OP_BFE) {
      SrcWrapper = IR.GetOp<IR::IROp_Bfe>(Node)->Src;
    } else {
      return std::nullopt;
    }
    const auto SrcReg = PhysicalRegForValue(IR, SrcWrapper);
    if (SrcReg.has_value() && RegInList(DeferredWrittenRegs, *SrcReg)) {
      return std::nullopt;
    }
    if (HasDstReg) {
      const IR::PhysicalRegister DstReg(Node);
      if (RegInList(DeferredInputRegs, DstReg) || RegInList(DeferredWrittenRegs, DstReg)) {
        return std::nullopt;
      }
    }
  }

  // Verify no instruction in [0, StartIdx - 1] reads or observes guest flags.
  for (size_t Idx = 0; Idx < StartIdx; ++Idx) {
    const auto [Node, Header] = Ops[Idx];
    switch (Header->Op) {
    case IR::IROps::OP_LOADNZCV:
    case IR::IROps::OP_LOADPF:
    case IR::IROps::OP_LOADAF:
    case IR::IROps::OP_SELECT:
    case IR::IROps::OP_NZCVSELECT:
    case IR::IROps::OP_NZCVSELECTINCREMENT:
    case IR::IROps::OP_NZCVSELECTV:
    case IR::IROps::OP_NEG:
    case IR::IROps::OP_ADC:
    case IR::IROps::OP_SBB:
    case IR::IROps::OP_ADCZERO:
    case IR::IROps::OP_ADCWITHFLAGS:
    case IR::IROps::OP_SBBWITHFLAGS:
    case IR::IROps::OP_ADCZEROWITHFLAGS:
    case IR::IROps::OP_ADCNZCV:
    case IR::IROps::OP_SBBNZCV:
    case IR::IROps::OP_SHIFTFLAGS:
    case IR::IROps::OP_ROTATEFLAGS:
    case IR::IROps::OP_CARRYINVERT:
    case IR::IROps::OP_CONDSUBNZCV:
    case IR::IROps::OP_CONDADDNZCV:
    case IR::IROps::OP_RMIFNZCV:
    case IR::IROps::OP_SETSMALLNZV:
    case IR::IROps::OP_AXFLAG:
    case IR::IROps::OP_PARITY:
    case IR::IROps::OP_SYSCALL:
    case IR::IROps::OP_WASMSYSCALL:
    case IR::IROps::OP_THUNK:
    case IR::IROps::OP_BREAK:
    case IR::IROps::OP_EXITFUNCTION:
    case IR::IROps::OP_CALLBACKRETURN:
    case IR::IROps::OP_JUMP:
    case IR::IROps::OP_CONDJUMP:
    case IR::IROps::OP_LOADCONTEXTINDEXED:
    case IR::IROps::OP_STORECONTEXTINDEXED:
    case IR::IROps::OP_CONTEXTCLEAR:
      return std::nullopt;
    case IR::IROps::OP_LOADCONTEXT: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
      if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size))) {
        return std::nullopt;
      }
      break;
    }
    case IR::IROps::OP_LOADCONTEXTPAIR: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(Node);
      if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size) * 2)) {
        return std::nullopt;
      }
      break;
    }
    default:
      break;
    }
  }

  DeferredSelfLoopTail Result;
  Result.CondJumpIdx = CondJumpIdx;
  Result.CompareSize = CompareHeader->Size;
  Result.Cmp1 = Cmp1;
  Result.Cmp2 = Cmp2;
  Result.EffectiveCond = *EffectiveCond;
  Result.SkipIndices = std::move(DeferredIndices);
  for (size_t Idx = 0; Idx < Ops.size(); ++Idx) {
    if (Ops[Idx].second->Op != IR::IROps::OP_BEGINBLOCK) {
      Result.FirstOpIsGuestOpcode = (Ops[Idx].second->Op == IR::IROps::OP_GUESTOPCODE);
      break;
    }
  }
  for (size_t Idx : Result.SkipIndices) {
    Result.ReplayNodes.push_back(Ops[Idx]);
  }
  return Result;
}

enum FlagLiveBits : uint8_t {
  FlagBit_NZCV = 1 << 0,
  FlagBit_PF = 1 << 1,
  FlagBit_AF = 1 << 2,
  FlagBit_All = FlagBit_NZCV | FlagBit_PF | FlagBit_AF,
};

struct DeferredCondJumpTail {
  enum class CompareKind : uint8_t {
    Sub,
    Add,
    Test,
    SubCondSub,
  };
  CompareKind Kind = CompareKind::Sub;
  size_t TriggerIdx {};
  size_t CondJumpIdx {};
  IR::Ref CondJumpNode {};
  IR::Ref CompareNode {nullptr};
  const IR::IROp_Header* CompareOp {nullptr};
  IR::OpSize CompareSize {};
  IR::OrderedNodeWrapper Cmp1 {};
  IR::OrderedNodeWrapper Cmp2 {};
  IR::CondClass EffectiveCond {};
  IR::OpSize FirstCompareSize {};
  IR::OrderedNodeWrapper FirstCmp1 {};
  IR::OrderedNodeWrapper FirstCmp2 {};
  IR::CondClass GateCond {};
  bool FallbackCondResult {false};
  bool EmitCompareNoFlagsOnDeadNZCV {false};
  uint8_t ReplayMaskOnTrue {0};
  uint8_t ReplayMaskOnFalse {0};
  uint8_t DeferExtRetOnTrue {0};
  uint8_t DeferExtRetOnFalse {0};
  fextl::vector<size_t> SkipIndices;
  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> ReplayNodes;

  [[nodiscard]] bool ShouldSkip(size_t Idx) const {
    for (size_t SkipIdx : SkipIndices) {
      if (SkipIdx == Idx) {
        return true;
      }
    }
    return false;
  }
};

template<typename BlockVec>
fextl::vector<uint8_t> ComputeFlagsLiveIn(
  const IR::IRListView& IR, const BlockVec& Blocks, const FastBlockMap& BlockIndexByNode,
  const fextl::vector<int32_t>& InternalExitTarget, std::span<const OpPair> AllOps,
  const fextl::vector<fextl::vector<LoweringContext::EntryPointTarget>>* ReturnTargetsByBlock = nullptr) {
  const size_t N = Blocks.size();
  fextl::vector<uint8_t> Gen(N, 0);
  fextl::vector<uint8_t> Kill(N, 0);
  fextl::vector<uint8_t> FixedLiveOut(N, 0);
  fextl::vector<std::pair<int32_t, int32_t>> Succs(N, {-1, -1});
  fextl::vector<uint8_t> UseReturnSuccs(ReturnTargetsByBlock != nullptr ? N : 0, 0);

  auto LookupBlock = [&](IR::OrderedNodeWrapper Target) -> int32_t {
    if (Target.IsInvalid()) {
      return -1;
    }
    return BlockIndexByNode.Find(Target.ID().Value);
  };

  for (size_t Bi = 0; Bi < N; ++Bi) {
    const std::span<const OpPair> Ops = AllOps.subspan(Blocks[Bi].OpStart, Blocks[Bi].OpTermLen);
    uint8_t BlockGen = 0;
    uint8_t BlockKill = 0;
    bool SawTerminator = false;
    for (size_t Rev = Ops.size(); Rev-- > 0;) {
      const auto [Node, Header] = Ops[Rev];
      uint8_t ReadMask = 0;
      uint8_t DefMask = 0;
      switch (Header->Op) {
      case IR::IROps::OP_JUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_Jump>(Node);
        int32_t Target = LookupBlock(Jump->TargetBlock);
        Succs[Bi] = {Target, -1};
        if (Target < 0) {
          FixedLiveOut[Bi] = FlagBit_All;
        }
        SawTerminator = true;
        break;
      }
      case IR::IROps::OP_CONDJUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Node);
        int32_t T = LookupBlock(Jump->TrueBlock);
        int32_t F = LookupBlock(Jump->FalseBlock);
        Succs[Bi] = {T, F};
        if (T < 0 || F < 0) {
          FixedLiveOut[Bi] = FlagBit_All;
        }
        if (Jump->FromNZCV) {
          ReadMask = FlagBit_NZCV;
        }
        SawTerminator = true;
        break;
      }
      case IR::IROps::OP_EXITFUNCTION:
        if (InternalExitTarget[Bi] >= 0) {
          Succs[Bi] = {InternalExitTarget[Bi], -1};
        } else if (ReturnTargetsByBlock != nullptr && !(*ReturnTargetsByBlock)[Bi].empty() &&
                   IR.GetOp<IR::IROp_ExitFunction>(Node)->Hint == IR::BranchHint::Return) {
          UseReturnSuccs[Bi] = 1;
        } else {
          FixedLiveOut[Bi] = FlagBit_All;
          ReadMask = FlagBit_All;
        }
        SawTerminator = true;
        break;
      case IR::IROps::OP_BREAK:
      case IR::IROps::OP_CPUID:
      case IR::IROps::OP_CALLBACKRETURN:
      case IR::IROps::OP_SYSCALL:
      case IR::IROps::OP_WASMSYSCALL:
      case IR::IROps::OP_THUNK:
        FixedLiveOut[Bi] = FlagBit_All;
        ReadMask = FlagBit_All;
        SawTerminator = true;
        break;
      case IR::IROps::OP_MEMSET:
      case IR::IROps::OP_MEMCPY:
      case IR::IROps::OP_WASMREPMEMSET32:
      case IR::IROps::OP_WASMREPMEMCPY32:
      case IR::IROps::OP_RMWHANDLE:
      case IR::IROps::OP_ATOMICSWAP:
      case IR::IROps::OP_ATOMICFETCHADD:
      case IR::IROps::OP_ATOMICFETCHSUB:
      case IR::IROps::OP_ATOMICFETCHAND:
      case IR::IROps::OP_ATOMICFETCHCLR:
      case IR::IROps::OP_ATOMICFETCHOR:
      case IR::IROps::OP_ATOMICFETCHXOR:
      case IR::IROps::OP_ATOMICFETCHNEG:
      case IR::IROps::OP_DIV:
      case IR::IROps::OP_UDIV:
        ReadMask = FlagBit_All;
        break;
      case IR::IROps::OP_SUBNZCV:
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_TESTZ:
      case IR::IROps::OP_ANDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_STORENZCV:
      case IR::IROps::OP_FCMP:
        DefMask = FlagBit_NZCV;
        break;
      case IR::IROps::OP_STOREPF:
        DefMask = FlagBit_PF;
        break;
      case IR::IROps::OP_STOREAF:
        DefMask = FlagBit_AF;
        break;
      case IR::IROps::OP_CARRYINVERT:
      case IR::IROps::OP_ADCNZCV:
      case IR::IROps::OP_SBBNZCV:
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_CONDSUBNZCV:
      case IR::IROps::OP_CONDADDNZCV:
      case IR::IROps::OP_RMIFNZCV:
      case IR::IROps::OP_SETSMALLNZV:
      case IR::IROps::OP_AXFLAG:
      case IR::IROps::OP_CMPPAIRZ:
        ReadMask = FlagBit_NZCV;
        DefMask = FlagBit_NZCV;
        break;
      case IR::IROps::OP_LOADNZCV:
      case IR::IROps::OP_SELECT:
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_NZCVSELECTINCREMENT:
      case IR::IROps::OP_NZCVSELECTV:
      case IR::IROps::OP_NEG:
      case IR::IROps::OP_ADC:
      case IR::IROps::OP_SBB:
      case IR::IROps::OP_ADCZERO:
      case IR::IROps::OP_ADCZEROWITHFLAGS:
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS:
        ReadMask = FlagBit_NZCV;
        break;
      case IR::IROps::OP_LOADPF:
      case IR::IROps::OP_PARITY:
        ReadMask = FlagBit_PF;
        break;
      case IR::IROps::OP_LOADAF:
        ReadMask = FlagBit_AF;
        break;
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED:
      case IR::IROps::OP_CONTEXTCLEAR:
        ReadMask = FlagBit_All;
        break;
      case IR::IROps::OP_LOADCONTEXT: {
        const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
        if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size))) {
          ReadMask = FlagBit_All;
        }
        break;
      }
      case IR::IROps::OP_LOADCONTEXTPAIR: {
        const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(Node);
        if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size) * 2)) {
          ReadMask = FlagBit_All;
        }
        break;
      }
      default:
        break;
      }
      if (DefMask) {
        BlockGen = static_cast<uint8_t>(BlockGen & ~DefMask);
        BlockKill = static_cast<uint8_t>(BlockKill | DefMask);
      }
      if (ReadMask) {
        BlockGen = static_cast<uint8_t>(BlockGen | ReadMask);
        BlockKill = static_cast<uint8_t>(BlockKill & ~ReadMask);
      }
    }
    if (!SawTerminator) {
      FixedLiveOut[Bi] = FlagBit_All;
    }
    Gen[Bi] = BlockGen;
    Kill[Bi] = BlockKill;
  }

  fextl::vector<uint8_t> LiveIn(N, 0);
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (size_t Bi = N; Bi-- > 0;) {
      uint8_t LiveOut = FixedLiveOut[Bi];
      if (Succs[Bi].first >= 0) {
        LiveOut = static_cast<uint8_t>(LiveOut | LiveIn[Succs[Bi].first]);
      }
      if (Succs[Bi].second >= 0) {
        LiveOut = static_cast<uint8_t>(LiveOut | LiveIn[Succs[Bi].second]);
      }
      if (!UseReturnSuccs.empty() && UseReturnSuccs[Bi]) {
        for (const auto& T : (*ReturnTargetsByBlock)[Bi]) {
          LiveOut = static_cast<uint8_t>(LiveOut | (T.BlockIndex < N ? LiveIn[T.BlockIndex] : FlagBit_All));
        }
      }
      const uint8_t NewIn = static_cast<uint8_t>(Gen[Bi] | (LiveOut & ~Kill[Bi]));
      if (NewIn != LiveIn[Bi]) {
        LiveIn[Bi] = NewIn;
        Changed = true;
      }
    }
  }
  return LiveIn;
}

uint32_t TempGPRBit(IR::PhysicalRegister Reg) noexcept {
  return (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount)
           ? (uint32_t {1} << Reg.Reg)
           : 0u;
}

uint32_t TempGPRMaskForWrapper(const IR::IRListView& IR, IR::OrderedNodeWrapper W) noexcept {
  if (W.IsInvalid()) {
    return 0u;
  }
  if (!W.IsImmediate()) {
    const auto* H = IR.GetOp<IR::IROp_Header>(W);
    if (H->Op == IR::IROps::OP_INLINECONSTANT || H->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
      return 0u;
    }
  }
  const IR::PhysicalRegister Reg = W.IsImmediate() ? IR::PhysicalRegister(W) : IR::PhysicalRegister(IR.GetNode(W));
  return TempGPRBit(Reg);
}

uint32_t ReadTempGPRMask(const IR::IRListView& IR, IR::Ref Node, const IR::IROp_Header* Header) noexcept {
  uint32_t Mask = 0u;
  const uint8_t NumArgs = IR::GetRAArgs(Header->Op);
  for (uint8_t i = 0; i < NumArgs; ++i) {
    Mask |= TempGPRMaskForWrapper(IR, Header->Args[i]);
  }
  switch (Header->Op) {
  case IR::IROps::OP_PUSHTWO:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_PushTwo>(Node)->Addr);
    break;
  case IR::IROps::OP_POP:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_Pop>(Node)->InoutAddr);
    break;
  case IR::IROps::OP_POPTWO:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_PopTwo>(Node)->InoutAddr);
    break;
  case IR::IROps::OP_LOADMEMPAIR:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_LoadMemPair>(Node)->Addr);
    break;
  case IR::IROps::OP_STOREMEMPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_StoreMemPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->Addr);
    Mask |= TempGPRMaskForWrapper(IR, Op->Value1);
    Mask |= TempGPRMaskForWrapper(IR, Op->Value2);
    break;
  }
  case IR::IROps::OP_STORECONTEXTPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_StoreContextPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->Value1);
    Mask |= TempGPRMaskForWrapper(IR, Op->Value2);
    break;
  }
  default:
    break;
  }
  return Mask;
}

uint32_t DefTempGPRMask(const IR::IRListView& IR, IR::Ref Node, const IR::IROp_Header* Header) noexcept {
  uint32_t Mask = 0u;
  if (IR::GetHasDest(Header->Op)) {
    Mask |= TempGPRBit(IR::PhysicalRegister(Node));
  }
  switch (Header->Op) {
  case IR::IROps::OP_PUSHTWO:
    Mask |= TempGPRMaskForWrapper(IR, IR.GetOp<IR::IROp_PushTwo>(Node)->Addr);
    break;
  case IR::IROps::OP_POP: {
    const auto* Op = IR.GetOp<IR::IROp_Pop>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->InoutAddr) | TempGPRMaskForWrapper(IR, Op->OutValue);
    break;
  }
  case IR::IROps::OP_POPTWO: {
    const auto* Op = IR.GetOp<IR::IROp_PopTwo>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->InoutAddr) |
            TempGPRMaskForWrapper(IR, Op->OutValue1) |
            TempGPRMaskForWrapper(IR, Op->OutValue2);
    break;
  }
  case IR::IROps::OP_CASPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_CASPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutLo) | TempGPRMaskForWrapper(IR, Op->OutHi);
    break;
  }
  case IR::IROps::OP_LOADMEMPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_LoadMemPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutValue1) | TempGPRMaskForWrapper(IR, Op->OutValue2);
    break;
  }
  case IR::IROps::OP_LOADCONTEXTPAIR: {
    const auto* Op = IR.GetOp<IR::IROp_LoadContextPair>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutValue1) | TempGPRMaskForWrapper(IR, Op->OutValue2);
    break;
  }
  case IR::IROps::OP_DIV: {
    const auto* Op = IR.GetOp<IR::IROp_Div>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutQuotient) | TempGPRMaskForWrapper(IR, Op->OutRemainder);
    break;
  }
  case IR::IROps::OP_UDIV: {
    const auto* Op = IR.GetOp<IR::IROp_UDiv>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutQuotient) | TempGPRMaskForWrapper(IR, Op->OutRemainder);
    break;
  }
  case IR::IROps::OP_XGETBV: {
    const auto* Op = IR.GetOp<IR::IROp_XGetBV>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutEAX) | TempGPRMaskForWrapper(IR, Op->OutEDX);
    break;
  }
  case IR::IROps::OP_F64SINCOS: {
    const auto* Op = IR.GetOp<IR::IROp_F64SINCOS>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutSin) | TempGPRMaskForWrapper(IR, Op->OutCos);
    break;
  }
  case IR::IROps::OP_F80SINCOS: {
    const auto* Op = IR.GetOp<IR::IROp_F80SINCOS>(Node);
    Mask |= TempGPRMaskForWrapper(IR, Op->OutSin) | TempGPRMaskForWrapper(IR, Op->OutCos);
    break;
  }
  default:
    break;
  }
  return Mask;
}

template<typename BlockVec, typename DirectJumpTableVec>
fextl::vector<uint32_t> ComputeTempGPRLiveOut(
  const IR::IRListView& IR,
  const BlockVec& Blocks,
  const FastBlockMap& BlockIndexByNode,
  const fextl::vector<int32_t>& InternalExitTarget,
  std::span<const OpPair> AllOps,
  const fextl::vector<fextl::vector<LoweringContext::EntryPointTarget>>& ReturnTargetsByBlock,
  const DirectJumpTableVec& DirectJumpTables) {
  const size_t N = Blocks.size();
  fextl::vector<uint32_t> Gen(N, 0);
  fextl::vector<uint32_t> Kill(N, 0);
  fextl::vector<uint32_t> FixedLiveOut(N, 0);
  fextl::vector<std::pair<int32_t, int32_t>> Succs(N, {-1, -1});
  fextl::vector<uint8_t> UseReturnSuccs(N, 0);

  auto LookupBlock = [&](IR::OrderedNodeWrapper Target) -> int32_t {
    if (Target.IsInvalid()) {
      return -1;
    }
    return BlockIndexByNode.Find(Target.ID().Value);
  };

  for (size_t Bi = 0; Bi < N; ++Bi) {
    const std::span<const OpPair> Ops = AllOps.subspan(Blocks[Bi].OpStart, Blocks[Bi].OpTermLen);
    uint32_t BlockGen = 0;
    uint32_t BlockKill = 0;
    bool SawTerminator = false;
    for (size_t Rev = Ops.size(); Rev-- > 0;) {
      const auto [Node, Header] = Ops[Rev];
      switch (Header->Op) {
      case IR::IROps::OP_JUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_Jump>(Node);
        const int32_t Target = LookupBlock(Jump->TargetBlock);
        Succs[Bi] = {Target, -1};
        if (Target < 0) {
          FixedLiveOut[Bi] = ~0u;
        }
        SawTerminator = true;
        break;
      }
      case IR::IROps::OP_CONDJUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Node);
        const int32_t T = LookupBlock(Jump->TrueBlock);
        const int32_t F = LookupBlock(Jump->FalseBlock);
        Succs[Bi] = {T, F};
        if (T < 0 || F < 0) {
          FixedLiveOut[Bi] = ~0u;
        }
        SawTerminator = true;
        break;
      }
      case IR::IROps::OP_EXITFUNCTION:
        if (InternalExitTarget[Bi] >= 0) {
          Succs[Bi] = {InternalExitTarget[Bi], -1};
        } else if (!ReturnTargetsByBlock[Bi].empty() &&
                   IR.GetOp<IR::IROp_ExitFunction>(Node)->Hint == IR::BranchHint::Return) {
          UseReturnSuccs[Bi] = 1;
        }
        SawTerminator = true;
        break;
      case IR::IROps::OP_BREAK:
      case IR::IROps::OP_CPUID:
      case IR::IROps::OP_CALLBACKRETURN:
      case IR::IROps::OP_SYSCALL:
      case IR::IROps::OP_WASMSYSCALL:
      case IR::IROps::OP_THUNK:
        SawTerminator = true;
        break;
      default:
        break;
      }
      const uint32_t DefMask = DefTempGPRMask(IR, Node, Header);
      const uint32_t ReadMask = ReadTempGPRMask(IR, Node, Header);
      if (DefMask) {
        BlockGen &= ~DefMask;
        BlockKill |= DefMask;
      }
      if (ReadMask) {
        BlockGen |= ReadMask;
        BlockKill &= ~ReadMask;
      }
    }
    if (!SawTerminator || DirectJumpTables[Bi].has_value()) {
      FixedLiveOut[Bi] = ~0u;
    }
    Gen[Bi] = BlockGen;
    Kill[Bi] = BlockKill;
  }

  fextl::vector<uint32_t> LiveIn(N, 0);
  fextl::vector<uint32_t> LiveOut(N, 0);
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (size_t Bi = N; Bi-- > 0;) {
      uint32_t Out = FixedLiveOut[Bi];
      if (Succs[Bi].first >= 0) {
        Out |= LiveIn[Succs[Bi].first];
      }
      if (Succs[Bi].second >= 0) {
        Out |= LiveIn[Succs[Bi].second];
      }
      if (UseReturnSuccs[Bi]) {
        for (const auto& T : ReturnTargetsByBlock[Bi]) {
          Out |= (T.BlockIndex < N ? LiveIn[T.BlockIndex] : ~0u);
        }
      }
      LiveOut[Bi] = Out;
      const uint32_t NewIn = Gen[Bi] | (Out & ~Kill[Bi]);
      if (NewIn != LiveIn[Bi]) {
        LiveIn[Bi] = NewIn;
        Changed = true;
      }
    }
  }
  return LiveOut;
}

std::optional<DeferredCondJumpTail> MatchDeferredCondJumpTailOps(const IR::IRListView& IR, std::span<const OpPair> Ops) {
  if (Ops.empty()) {
    return std::nullopt;
  }

  ssize_t CondJumpIdx = -1;
  for (size_t Idx = 0; Idx < Ops.size(); ++Idx) {
    const auto Op = Ops[Idx].second->Op;
    if (Op == IR::IROps::OP_CONDJUMP) {
      CondJumpIdx = static_cast<ssize_t>(Idx);
      break;
    }
    if (Op == IR::IROps::OP_JUMP || Op == IR::IROps::OP_EXITFUNCTION || Op == IR::IROps::OP_SYSCALL ||
        Op == IR::IROps::OP_WASMSYSCALL || Op == IR::IROps::OP_BREAK || Op == IR::IROps::OP_CPUID ||
        Op == IR::IROps::OP_CALLBACKRETURN) {
      return std::nullopt;
    }
  }
  if (CondJumpIdx <= 0) {
    return std::nullopt;
  }
  const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Ops[CondJumpIdx].first);
  if (!Jump->FromNZCV || Jump->TrueBlock == Jump->FalseBlock) {
    return std::nullopt;
  }

  auto IsIgnorableMeta = [](IR::IROps Op) {
    return Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INVALIDATEFLAGS || Op == IR::IROps::OP_BEGINBLOCK ||
           Op == IR::IROps::OP_ENDBLOCK || Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_CONSTANT ||
           Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
  };

  ssize_t CompareIdx = -1;
  ssize_t CondSubIdx = -1;
  ssize_t StorePFIdx = -1;
  ssize_t StoreAFIdx = -1;
  uint32_t CarryInvertCount = 0;
  fextl::vector<size_t> CarryInvertIndices;

  for (ssize_t Idx = CondJumpIdx - 1; Idx >= 0; --Idx) {
    const auto Op = Ops[Idx].second->Op;
    if (IsIgnorableMeta(Op) || Op == IR::IROps::OP_STOREREGISTER || Op == IR::IROps::OP_COPY ||
        Op == IR::IROps::OP_BFE) {
      continue;
    }
    if (Op == IR::IROps::OP_STORECONTEXT) {
      const auto* Store = IR.GetOp<IR::IROp_StoreContext>(Ops[Idx].first);
      const uint32_t Bytes = ContextAccessBytes(Ops[Idx].second->Size);
      constexpr uint32_t NZCVOff = offsetof(FEXCore::Core::CPUState, flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
      const bool OverlapsNZCV = Store->Offset < NZCVOff + sizeof(uint32_t) && Store->Offset + Bytes > NZCVOff;
      if (!ContextAccessOverlapsRawFlags(Store->Offset, Bytes) && !OverlapsNZCV) {
        continue;
      }
      return std::nullopt;
    }
    if (Op == IR::IROps::OP_CONDSUBNZCV && CondSubIdx < 0 && CarryInvertCount == 0 && StorePFIdx < 0 && StoreAFIdx < 0) {
      CondSubIdx = Idx;
      continue;
    }
    if (CondSubIdx >= 0) {
      if (Op == IR::IROps::OP_SUBNZCV) {
        CompareIdx = Idx;
        break;
      }
      return std::nullopt;
    }
    if (Op == IR::IROps::OP_CARRYINVERT) {
      ++CarryInvertCount;
      CarryInvertIndices.push_back(static_cast<size_t>(Idx));
      continue;
    }
    if (Op == IR::IROps::OP_STOREPF && StorePFIdx < 0) {
      StorePFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_STOREAF && StoreAFIdx < 0) {
      StoreAFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_SUBWITHFLAGS || Op == IR::IROps::OP_SUBNZCV ||
        Op == IR::IROps::OP_ADDWITHFLAGS || Op == IR::IROps::OP_ADDNZCV ||
        Op == IR::IROps::OP_ANDWITHFLAGS || Op == IR::IROps::OP_TESTNZ || Op == IR::IROps::OP_TESTZ) {
      CompareIdx = Idx;
      break;
    }
    return std::nullopt;
  }
  if (CompareIdx < 0) {
    return std::nullopt;
  }

  if (false && CondSubIdx >= 0) {
    const auto [FirstNode, FirstHeader] = Ops[CompareIdx];
    const auto [CondSubNode, CondSubHeader] = Ops[CondSubIdx];
    if (FirstHeader->Op != IR::IROps::OP_SUBNZCV ||
        (FirstHeader->Size != IR::OpSize::i32Bit && FirstHeader->Size != IR::OpSize::i64Bit) ||
        (CondSubHeader->Size != IR::OpSize::i32Bit && CondSubHeader->Size != IR::OpSize::i64Bit)) {
      return std::nullopt;
    }
    const auto* FirstSub = IR.GetOp<IR::IROp_SubNZCV>(FirstNode);
    const auto* CondSub = IR.GetOp<IR::IROp_CondSubNZCV>(CondSubNode);
    const auto GateCond = NormalizeDeferredSelfLoopCond(CondSub->Cond, 0);
    const auto BranchCond = NormalizeDeferredSelfLoopCond(Jump->Cond, 0);
    auto EvalConstNZCVCond = [](IR::CondClass C, uint8_t Nzcv4) -> std::optional<bool> {
      const bool N = ((Nzcv4 >> 3) & 1u) != 0;
      const bool Z = ((Nzcv4 >> 2) & 1u) != 0;
      const bool CBit = ((Nzcv4 >> 1) & 1u) != 0;
      const bool V = (Nzcv4 & 1u) != 0;
      switch (C) {
      case IR::CondClass::EQ: return Z;
      case IR::CondClass::NEQ: return !Z;
      case IR::CondClass::UGE: return CBit;
      case IR::CondClass::ULT: return !CBit;
      case IR::CondClass::UGT: return CBit && !Z;
      case IR::CondClass::ULE: return !CBit || Z;
      case IR::CondClass::MI: return N;
      case IR::CondClass::PL: return !N;
      case IR::CondClass::VS: return V;
      case IR::CondClass::VC: return !V;
      case IR::CondClass::SGE: return N == V;
      case IR::CondClass::SLT: return N != V;
      case IR::CondClass::SGT: return !Z && (N == V);
      case IR::CondClass::SLE: return Z || (N != V);
      case IR::CondClass::AL: return true;
      default: return std::nullopt;
      }
    };
    if (!GateCond.has_value() || !BranchCond.has_value() ||
        FirstSub->Src1.IsInvalid() || FirstSub->Src2.IsInvalid() ||
        CondSub->Src1.IsInvalid() || CondSub->Src2.IsInvalid()) {
      return std::nullopt;
    }
    const auto FallbackResult = EvalConstNZCVCond(*BranchCond, CondSub->FalseNZCV);
    if (!FallbackResult.has_value()) {
      return std::nullopt;
    }
    const auto F1Reg = PhysicalRegForValue(IR, FirstSub->Src1);
    const auto F2Reg = PhysicalRegForValue(IR, FirstSub->Src2);
    const auto S1Reg = PhysicalRegForValue(IR, CondSub->Src1);
    const auto S2Reg = PhysicalRegForValue(IR, CondSub->Src2);
    for (size_t Idx = static_cast<size_t>(CompareIdx) + 1; Idx < static_cast<size_t>(CondJumpIdx); ++Idx) {
      if (Idx == static_cast<size_t>(CondSubIdx)) {
        continue;
      }
      const auto [Node, Header] = Ops[Idx];
      if (IsIgnorableMeta(Header->Op) || Header->Op == IR::IROps::OP_STORECONTEXT) {
        continue;
      }
      if (Header->Op != IR::IROps::OP_STOREREGISTER && Header->Op != IR::IROps::OP_COPY &&
          Header->Op != IR::IROps::OP_BFE) {
        return std::nullopt;
      }
      const IR::PhysicalRegister DstReg(Node);
      if ((F1Reg.has_value() && *F1Reg == DstReg) || (F2Reg.has_value() && *F2Reg == DstReg) ||
          (Idx > static_cast<size_t>(CondSubIdx) &&
           ((S1Reg.has_value() && *S1Reg == DstReg) || (S2Reg.has_value() && *S2Reg == DstReg)))) {
        return std::nullopt;
      }
    }
    DeferredCondJumpTail Result;
    Result.Kind = DeferredCondJumpTail::CompareKind::SubCondSub;
    Result.TriggerIdx = static_cast<size_t>(CondSubIdx);
    Result.CondJumpIdx = static_cast<size_t>(CondJumpIdx);
    Result.CondJumpNode = Ops[CondJumpIdx].first;
    Result.CompareSize = CondSubHeader->Size;
    Result.Cmp1 = CondSub->Src1;
    Result.Cmp2 = CondSub->Src2;
    Result.EffectiveCond = *BranchCond;
    Result.FirstCompareSize = FirstHeader->Size;
    Result.FirstCmp1 = FirstSub->Src1;
    Result.FirstCmp2 = FirstSub->Src2;
    Result.GateCond = *GateCond;
    Result.FallbackCondResult = *FallbackResult;
    Result.SkipIndices = {static_cast<size_t>(CompareIdx), static_cast<size_t>(CondSubIdx)};
    Result.ReplayNodes = {Ops[CompareIdx], Ops[CondSubIdx]};
    return Result;
  }

  const auto [CompareNode, CompareHeader] = Ops[CompareIdx];
  const bool IsTestOp = CompareHeader->Op == IR::IROps::OP_ANDWITHFLAGS ||
                        CompareHeader->Op == IR::IROps::OP_TESTNZ ||
                        CompareHeader->Op == IR::IROps::OP_TESTZ;
  const bool IsAddOp = CompareHeader->Op == IR::IROps::OP_ADDWITHFLAGS ||
                       CompareHeader->Op == IR::IROps::OP_ADDNZCV;
  if (IsAddOp) {
    if (CarryInvertCount != 0 ||
        (CompareHeader->Size != IR::OpSize::i32Bit && CompareHeader->Size != IR::OpSize::i64Bit)) {
      return std::nullopt;
    }
  } else if (CompareHeader->Size != IR::OpSize::i8Bit && CompareHeader->Size != IR::OpSize::i16Bit &&
             CompareHeader->Size != IR::OpSize::i32Bit && CompareHeader->Size != IR::OpSize::i64Bit) {
    return std::nullopt;
  }

  std::optional<IR::CondClass> EffectiveCond;
  if (IsAddOp) {
    switch (Jump->Cond) {
    case IR::CondClass::EQ:
    case IR::CondClass::NEQ:
    case IR::CondClass::MI:
    case IR::CondClass::PL:
    case IR::CondClass::UGE:
    case IR::CondClass::ULT:
    case IR::CondClass::UGT:
    case IR::CondClass::ULE:
      EffectiveCond = Jump->Cond;
      break;
    default:
      break;
    }
  } else if (!IsTestOp) {
    EffectiveCond = NormalizeDeferredSelfLoopCond(Jump->Cond, CarryInvertCount);
  } else {
    IR::CondClass TestCond = Jump->Cond;
    switch (TestCond) {
    case IR::CondClass::FLU: TestCond = IR::CondClass::SLT; break;
    case IR::CondClass::FGE: TestCond = IR::CondClass::SGE; break;
    case IR::CondClass::FLEU: TestCond = IR::CondClass::SLE; break;
    case IR::CondClass::FGT: TestCond = IR::CondClass::SGT; break;
    default: break;
    }
    if (CompareHeader->Op == IR::IROps::OP_TESTZ) {
      if (TestCond == IR::CondClass::EQ || TestCond == IR::CondClass::NEQ) {
        EffectiveCond = TestCond;
      }
    } else {
      switch (TestCond) {
      case IR::CondClass::EQ:
      case IR::CondClass::NEQ:
      case IR::CondClass::MI:
      case IR::CondClass::PL:
      case IR::CondClass::SLT:
      case IR::CondClass::SGE:
      case IR::CondClass::SLE:
      case IR::CondClass::SGT:
        EffectiveCond = TestCond;
        break;
      default:
        break;
      }
    }
  }
  if (!EffectiveCond.has_value()) {
    return std::nullopt;
  }

  IR::OrderedNodeWrapper Cmp1 {};
  IR::OrderedNodeWrapper Cmp2 {};
  std::optional<IR::PhysicalRegister> CompareDest;
  if (CompareHeader->Op == IR::IROps::OP_SUBWITHFLAGS) {
    const IR::PhysicalRegister Dest(CompareNode);
    if (Dest.IsInvalid() ||
        !(Dest.AsRegClass() == IR::RegClass::GPR ||
          (Dest.AsRegClass() == IR::RegClass::GPRFixed &&
           (Dest.Reg < GuestGPRCount || Dest.Reg == GuestPFRegister)))) {
      return std::nullopt;
    }
    CompareDest = Dest;
    const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(CompareNode);
    Cmp1 = Sub->Src1;
    Cmp2 = Sub->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_SUBNZCV) {
    const auto* Sub = IR.GetOp<IR::IROp_SubNZCV>(CompareNode);
    Cmp1 = Sub->Src1;
    Cmp2 = Sub->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_ADDWITHFLAGS) {
    const IR::PhysicalRegister Dest(CompareNode);
    if (Dest.IsInvalid() ||
        !(Dest.AsRegClass() == IR::RegClass::GPR ||
          (Dest.AsRegClass() == IR::RegClass::GPRFixed &&
           (Dest.Reg < GuestGPRCount || Dest.Reg == GuestPFRegister)))) {
      return std::nullopt;
    }
    CompareDest = Dest;
    const auto* Add = IR.GetOp<IR::IROp_AddWithFlags>(CompareNode);
    Cmp1 = Add->Src1;
    Cmp2 = Add->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_ADDNZCV) {
    const auto* Add = IR.GetOp<IR::IROp_AddNZCV>(CompareNode);
    Cmp1 = Add->Src1;
    Cmp2 = Add->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_ANDWITHFLAGS) {
    const IR::PhysicalRegister Dest(CompareNode);
    if (Dest.IsInvalid() ||
        !(Dest.AsRegClass() == IR::RegClass::GPR ||
          (Dest.AsRegClass() == IR::RegClass::GPRFixed && Dest.Reg == GuestPFRegister))) {
      return std::nullopt;
    }
    CompareDest = Dest;
    const auto* And = IR.GetOp<IR::IROp_AndWithFlags>(CompareNode);
    Cmp1 = And->Src1;
    Cmp2 = And->Src2;
  } else if (CompareHeader->Op == IR::IROps::OP_TESTNZ) {
    const auto* Test = IR.GetOp<IR::IROp_TestNZ>(CompareNode);
    Cmp1 = Test->Src1;
    Cmp2 = Test->Src2;
  } else {
    const auto* Test = IR.GetOp<IR::IROp_TestZ>(CompareNode);
    Cmp1 = Test->Src1;
    Cmp2 = Test->Src2;
  }
  if (Cmp1.IsInvalid() || Cmp2.IsInvalid()) {
    return std::nullopt;
  }

  if (StoreAFIdx < 0) {
    ssize_t ScanIdx = CompareIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[ScanIdx].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 && Ops[ScanIdx].second->Op == IR::IROps::OP_STOREAF) {
      StoreAFIdx = ScanIdx;
    }
  }
  ssize_t AfHelperIdx = -1;
  std::optional<IR::PhysicalRegister> AfHelperDest;
  if (StoreAFIdx >= 0) {
    const ssize_t FirstFlagIdx = (StoreAFIdx < CompareIdx) ? StoreAFIdx : CompareIdx;
    ssize_t ScanIdx = FirstFlagIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[ScanIdx].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 &&
        (Ops[ScanIdx].second->Op == IR::IROps::OP_XOR || Ops[ScanIdx].second->Op == IR::IROps::OP_NOT) &&
        Ops[ScanIdx].second->Size <= IR::OpSize::i64Bit) {
      const IR::PhysicalRegister HelperDest(Ops[ScanIdx].first);
      const auto* StoreAF = IR.GetOp<IR::IROp_StoreAF>(Ops[StoreAFIdx].first);
      const auto StoreAFValReg = PhysicalRegForValue(IR, StoreAF->Value);
      if (!HelperDest.IsInvalid() &&
          (HelperDest.AsRegClass() == IR::RegClass::GPR ||
           (HelperDest.AsRegClass() == IR::RegClass::GPRFixed && HelperDest.Reg == GuestAFRegister)) &&
          StoreAFValReg.has_value() && *StoreAFValReg == HelperDest) {
        AfHelperIdx = ScanIdx;
        AfHelperDest = HelperDest;
      }
    }
  }

  fextl::vector<size_t> DeferredIndices;
  if (AfHelperIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(AfHelperIdx));
  }
  if (StoreAFIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(StoreAFIdx));
  }
  DeferredIndices.push_back(static_cast<size_t>(CompareIdx));
  if (StorePFIdx >= 0) {
    DeferredIndices.push_back(static_cast<size_t>(StorePFIdx));
  }
  for (auto It = CarryInvertIndices.rbegin(); It != CarryInvertIndices.rend(); ++It) {
    DeferredIndices.push_back(*It);
  }
  std::sort(DeferredIndices.begin(), DeferredIndices.end());

  const size_t StartIdx = DeferredIndices.front();
  auto IsDeferredIdx = [&](size_t Idx) {
    for (size_t DIdx : DeferredIndices) {
      if (DIdx == Idx) {
        return true;
      }
    }
    return false;
  };

  const auto Cmp1Reg = PhysicalRegForValue(IR, Cmp1);
  const auto Cmp2Reg = PhysicalRegForValue(IR, Cmp2);
  std::optional<IR::PhysicalRegister> StoreAFValReg;
  if (StoreAFIdx >= 0) {
    StoreAFValReg = PhysicalRegForValue(IR, IR.GetOp<IR::IROp_StoreAF>(Ops[StoreAFIdx].first)->Value);
  }
  std::optional<IR::PhysicalRegister> StorePFValReg;
  if (StorePFIdx >= 0) {
    StorePFValReg = PhysicalRegForValue(IR, IR.GetOp<IR::IROp_StorePF>(Ops[StorePFIdx].first)->Value);
  }

  fextl::vector<IR::PhysicalRegister> DeferredWrittenRegs;
  if (CompareDest.has_value()) {
    DeferredWrittenRegs.push_back(*CompareDest);
  }
  if (AfHelperDest.has_value()) {
    DeferredWrittenRegs.push_back(*AfHelperDest);
    if ((Cmp1Reg.has_value() && *Cmp1Reg == *AfHelperDest) ||
        (Cmp2Reg.has_value() && *Cmp2Reg == *AfHelperDest)) {
      return std::nullopt;
    }
    if (StorePFValReg.has_value() && *StorePFValReg == *AfHelperDest) {
      return std::nullopt;
    }
  }

  auto RegInList = [](const fextl::vector<IR::PhysicalRegister>& List, IR::PhysicalRegister Reg) {
    for (const auto& Item : List) {
      if (Item == Reg) {
        return true;
      }
    }
    return false;
  };

  for (size_t Idx = StartIdx; Idx < static_cast<size_t>(CondJumpIdx); ++Idx) {
    if (IsDeferredIdx(Idx)) {
      continue;
    }
    const auto [Node, Header] = Ops[Idx];
    if (IsIgnorableMeta(Header->Op)) {
      continue;
    }
    IR::OrderedNodeWrapper SrcWrapper {};
    bool HasDstReg = true;
    if (Header->Op == IR::IROps::OP_STOREREGISTER) {
      SrcWrapper = IR.GetOp<IR::IROp_StoreRegister>(Node)->Value;
    } else if (Header->Op == IR::IROps::OP_STORECONTEXT) {
      SrcWrapper = IR.GetOp<IR::IROp_StoreContext>(Node)->Value;
      HasDstReg = false;
    } else if (Header->Op == IR::IROps::OP_COPY) {
      SrcWrapper = IR.GetOp<IR::IROp_Copy>(Node)->Source;
    } else if (Header->Op == IR::IROps::OP_BFE) {
      SrcWrapper = IR.GetOp<IR::IROp_Bfe>(Node)->Src;
    } else {
      return std::nullopt;
    }
    const auto SrcReg = PhysicalRegForValue(IR, SrcWrapper);
    if (SrcReg.has_value() && RegInList(DeferredWrittenRegs, *SrcReg)) {
      const bool AllowCompareDestReadAfterTrigger =
          Idx > static_cast<size_t>(CompareIdx) && CompareDest.has_value() && *SrcReg == *CompareDest;
      if (!AllowCompareDestReadAfterTrigger) {
        return std::nullopt;
      }
    }
    if (HasDstReg) {
      const IR::PhysicalRegister DstReg(Node);
      if (RegInList(DeferredWrittenRegs, DstReg)) {
        return std::nullopt;
      }
      if (Idx < static_cast<size_t>(CompareIdx) &&
          ((Cmp1Reg.has_value() && *Cmp1Reg == DstReg) || (Cmp2Reg.has_value() && *Cmp2Reg == DstReg))) {
        return std::nullopt;
      }
      if (StoreAFIdx >= 0 && Idx < static_cast<size_t>(StoreAFIdx) && StoreAFValReg.has_value() && *StoreAFValReg == DstReg) {
        return std::nullopt;
      }
      if (StorePFIdx >= 0 && Idx < static_cast<size_t>(StorePFIdx) && StorePFValReg.has_value() && *StorePFValReg == DstReg) {
        return std::nullopt;
      }
    }
  }

  DeferredCondJumpTail Result;
  Result.Kind = IsTestOp
                    ? DeferredCondJumpTail::CompareKind::Test
                    : (IsAddOp ? DeferredCondJumpTail::CompareKind::Add : DeferredCondJumpTail::CompareKind::Sub);
  Result.TriggerIdx = static_cast<size_t>(CompareIdx);
  Result.CondJumpIdx = static_cast<size_t>(CondJumpIdx);
  Result.CondJumpNode = Ops[CondJumpIdx].first;
  Result.CompareNode = CompareNode;
  Result.CompareOp = CompareHeader;
  Result.EmitCompareNoFlagsOnDeadNZCV =
      CompareHeader->Op == IR::IROps::OP_SUBWITHFLAGS ||
      CompareHeader->Op == IR::IROps::OP_ADDWITHFLAGS ||
      CompareHeader->Op == IR::IROps::OP_ANDWITHFLAGS;
  Result.CompareSize = CompareHeader->Size;
  Result.Cmp1 = Cmp1;
  Result.Cmp2 = Cmp2;
  Result.EffectiveCond = *EffectiveCond;
  Result.SkipIndices = std::move(DeferredIndices);
  for (size_t Idx : Result.SkipIndices) {
    Result.ReplayNodes.push_back(Ops[Idx]);
  }
  return Result;
}

struct DeferredReturnFlagsPlan {
  size_t AluIdx = 0;
  IR::OrderedNodeWrapper Src1 {};
  IR::OrderedNodeWrapper Src2 {};
  IR::PhysicalRegister DestReg {IR::RegClass::Invalid, 0};
  IR::OpSize AluSize = IR::OpSize::i64Bit;
  LoweringContext::DeferredReturnFlagsState State {};
  fextl::vector<size_t> SkipIndices;

  bool ShouldSkip(size_t Idx) const {
    return std::find(SkipIndices.begin(), SkipIndices.end(), Idx) != SkipIndices.end();
  }
};

std::optional<DeferredReturnFlagsPlan> MatchDeferredReturnFlags(
  const IR::IRListView& IR, IR::Ref BlockNode,
  const fextl::vector<LoweringContext::EntryPointTarget>& ReturnTargets,
  const fextl::vector<uint8_t>& FlagsLiveIn, uint64_t GuestEntry) {
  if (ReturnTargets.empty() || FlagsLiveIn.empty()) {
    return std::nullopt;
  }
  uint8_t InternalRetLive = 0;
  for (const auto& T : ReturnTargets) {
    if (T.BlockIndex >= FlagsLiveIn.size()) {
      return std::nullopt;
    }
    InternalRetLive = static_cast<uint8_t>(InternalRetLive | FlagsLiveIn[T.BlockIndex]);
  }
  if ((InternalRetLive & FlagBit_NZCV) != 0) {
    return std::nullopt;
  }

  fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> Ops;
  for (auto [CodeNode, Header] : IR.GetCode(BlockNode)) {
    Ops.emplace_back(CodeNode, Header);
    if (Header->Op == IR::IROps::OP_JUMP || Header->Op == IR::IROps::OP_CONDJUMP ||
        Header->Op == IR::IROps::OP_EXITFUNCTION || Header->Op == IR::IROps::OP_BREAK ||
        Header->Op == IR::IROps::OP_CPUID || Header->Op == IR::IROps::OP_CALLBACKRETURN ||
        Header->Op == IR::IROps::OP_SYSCALL || Header->Op == IR::IROps::OP_WASMSYSCALL) {
      break;
    }
  }
  if (Ops.size() < 2 || Ops.back().second->Op != IR::IROps::OP_EXITFUNCTION) {
    return std::nullopt;
  }
  const size_t ExitIdx = Ops.size() - 1;
  const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(Ops[ExitIdx].first);
  uint64_t ConstRIP = 0;
  if (Exit->Hint != IR::BranchHint::Return || TryGetRIPConstant(IR, Exit->NewRIP, GuestEntry, ConstRIP)) {
    return std::nullopt;
  }

  auto IsIgnorableMeta = [](IR::IROps Op) noexcept {
    return Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INVALIDATEFLAGS || Op == IR::IROps::OP_BEGINBLOCK ||
           Op == IR::IROps::OP_ENDBLOCK || Op == IR::IROps::OP_INLINECONSTANT || Op == IR::IROps::OP_CONSTANT ||
           Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
  };

  ssize_t AluIdx = -1;
  ssize_t StorePFIdx = -1;
  ssize_t StoreAFIdx = -1;
  fextl::vector<size_t> CarryInvertIndices;
  IR::OrderedNodeWrapper Src1 {};
  IR::OrderedNodeWrapper Src2 {};
  IR::PhysicalRegister DestReg {IR::RegClass::Invalid, 0};
  IR::OpSize AluSize = IR::OpSize::i64Bit;
  bool IsSub = false;

  for (ssize_t Idx = static_cast<ssize_t>(ExitIdx) - 1; Idx >= 0; --Idx) {
    const auto [Node, Header] = Ops[static_cast<size_t>(Idx)];
    const auto Op = Header->Op;
    if (Op == IR::IROps::OP_CARRYINVERT) {
      CarryInvertIndices.push_back(static_cast<size_t>(Idx));
      continue;
    }
    if (Op == IR::IROps::OP_STOREPF) {
      if (StorePFIdx >= 0) {
        return std::nullopt;
      }
      StorePFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_STOREAF) {
      if (StoreAFIdx >= 0) {
        return std::nullopt;
      }
      StoreAFIdx = Idx;
      continue;
    }
    if (Op == IR::IROps::OP_ADDWITHFLAGS || Op == IR::IROps::OP_SUBWITHFLAGS) {
      if (Header->Size != IR::OpSize::i32Bit && Header->Size != IR::OpSize::i64Bit) {
        return std::nullopt;
      }
      const IR::PhysicalRegister DReg(Node);
      if (DReg.IsInvalid() ||
          !(DReg.AsRegClass() == IR::RegClass::GPR ||
            (DReg.AsRegClass() == IR::RegClass::GPRFixed && (DReg.Reg == GuestPFRegister || DReg.Reg == GuestAFRegister)))) {
        return std::nullopt;
      }
      if (Op == IR::IROps::OP_ADDWITHFLAGS) {
        const auto* Add = IR.GetOp<IR::IROp_AddWithFlags>(Node);
        Src1 = Add->Src1;
        Src2 = Add->Src2;
      } else {
        const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(Node);
        Src1 = Sub->Src1;
        Src2 = Sub->Src2;
        IsSub = true;
      }
      if (Src1.IsInvalid() || Src2.IsInvalid()) {
        return std::nullopt;
      }
      AluIdx = Idx;
      DestReg = DReg;
      AluSize = Header->Size;
      break;
    }
    switch (Op) {
    case IR::IROps::OP_ADDNZCV:
    case IR::IROps::OP_SUBNZCV:
    case IR::IROps::OP_ANDWITHFLAGS:
    case IR::IROps::OP_TESTNZ:
    case IR::IROps::OP_TESTZ:
    case IR::IROps::OP_STORENZCV:
    case IR::IROps::OP_AXFLAG:
    case IR::IROps::OP_LOADNZCV:
    case IR::IROps::OP_LOADPF:
    case IR::IROps::OP_LOADAF:
    case IR::IROps::OP_SELECT:
    case IR::IROps::OP_NZCVSELECT:
    case IR::IROps::OP_NZCVSELECTINCREMENT:
    case IR::IROps::OP_NZCVSELECTV:
    case IR::IROps::OP_CONDSUBNZCV:
    case IR::IROps::OP_CONDADDNZCV:
    case IR::IROps::OP_RMIFNZCV:
    case IR::IROps::OP_SETSMALLNZV:
    case IR::IROps::OP_SHIFTFLAGS:
    case IR::IROps::OP_ROTATEFLAGS:
    case IR::IROps::OP_ADC:
    case IR::IROps::OP_ADCNZCV:
    case IR::IROps::OP_ADCWITHFLAGS:
    case IR::IROps::OP_ADCZERO:
    case IR::IROps::OP_ADCZEROWITHFLAGS:
    case IR::IROps::OP_SBB:
    case IR::IROps::OP_SBBNZCV:
    case IR::IROps::OP_SBBWITHFLAGS:
    case IR::IROps::OP_NEG:
    case IR::IROps::OP_PARITY:
    case IR::IROps::OP_LOADCONTEXTINDEXED:
    case IR::IROps::OP_STORECONTEXTINDEXED:
    case IR::IROps::OP_CONTEXTCLEAR:
    case IR::IROps::OP_DIV:
    case IR::IROps::OP_UDIV:
    case IR::IROps::OP_ATOMICSWAP:
    case IR::IROps::OP_ATOMICFETCHADD:
    case IR::IROps::OP_ATOMICFETCHSUB:
    case IR::IROps::OP_ATOMICFETCHAND:
    case IR::IROps::OP_ATOMICFETCHCLR:
    case IR::IROps::OP_ATOMICFETCHOR:
    case IR::IROps::OP_ATOMICFETCHXOR:
    case IR::IROps::OP_ATOMICFETCHNEG:
    case IR::IROps::OP_SYSCALL:
    case IR::IROps::OP_WASMSYSCALL:
    case IR::IROps::OP_THUNK:
    case IR::IROps::OP_MEMSET:
    case IR::IROps::OP_MEMCPY:
    case IR::IROps::OP_WASMREPMEMSET32:
    case IR::IROps::OP_WASMREPMEMCPY32:
    case IR::IROps::OP_RMWHANDLE:
    case IR::IROps::OP_BREAK:
    case IR::IROps::OP_CPUID:
    case IR::IROps::OP_CALLBACKRETURN:
    case IR::IROps::OP_JUMP:
    case IR::IROps::OP_CONDJUMP:
      return std::nullopt;
    case IR::IROps::OP_LOADCONTEXT: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
      if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size))) {
        return std::nullopt;
      }
      break;
    }
    case IR::IROps::OP_LOADCONTEXTPAIR: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(Node);
      if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size) * 2)) {
        return std::nullopt;
      }
      break;
    }
    default:
      break;
    }
  }
  if (AluIdx < 0) {
    return std::nullopt;
  }

  auto OverwritesPhysicalReg = [&](size_t Idx, IR::PhysicalRegister Reg) noexcept -> bool {
    const auto [N, H] = Ops[Idx];
    if (!(IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER)) {
      return false;
    }
    if (!(IR::PhysicalRegister(N) == Reg)) {
      return false;
    }
    if (H->Op == IR::IROps::OP_LOADREGISTER) {
      const auto* LR = IR.GetOp<IR::IROp_LoadRegister>(N);
      if (LR->Class == IR::RegClass::GPR && Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg == LR->Reg) {
        return false;
      }
    }
    return true;
  };

  DeferredReturnFlagsPlan Plan;
  Plan.AluIdx = static_cast<size_t>(AluIdx);
  Plan.Src1 = Src1;
  Plan.Src2 = Src2;
  Plan.DestReg = DestReg;
  Plan.AluSize = AluSize;
  Plan.State.Width = (AluSize == IR::OpSize::i32Bit) ? 32u : 64u;
  Plan.State.IsSub = IsSub;
  Plan.State.ReplayCarryInvert = (CarryInvertIndices.size() & 1u) != 0;
  for (size_t CIdx : CarryInvertIndices) {
    Plan.SkipIndices.push_back(CIdx);
  }

  if (StorePFIdx >= 0 && (InternalRetLive & FlagBit_PF) == 0) {
    const auto* StorePF = IR.GetOp<IR::IROp_StorePF>(Ops[static_cast<size_t>(StorePFIdx)].first);
    bool MatchesAlu = !StorePF->Value.IsInvalid() && !StorePF->Value.IsImmediate() &&
                      StorePF->Value.ID() == IR.WrapNode(Ops[Plan.AluIdx].first).ID();
    if (!MatchesAlu) {
      const auto PFValReg = PhysicalRegForValue(IR, StorePF->Value);
      if (PFValReg.has_value() && *PFValReg == DestReg) {
        MatchesAlu = true;
        for (size_t K = Plan.AluIdx + 1; K < static_cast<size_t>(StorePFIdx); ++K) {
          if (OverwritesPhysicalReg(K, DestReg)) {
            MatchesAlu = false;
            break;
          }
        }
      }
    }
    if (MatchesAlu) {
      Plan.State.ReplayPF = true;
      Plan.SkipIndices.push_back(static_cast<size_t>(StorePFIdx));
    }
  }

  if (StoreAFIdx < 0) {
    ssize_t ScanIdx = AluIdx - 1;
    while (ScanIdx >= 0 && IsIgnorableMeta(Ops[static_cast<size_t>(ScanIdx)].second->Op)) {
      --ScanIdx;
    }
    if (ScanIdx >= 0 && Ops[static_cast<size_t>(ScanIdx)].second->Op == IR::IROps::OP_STOREAF) {
      StoreAFIdx = ScanIdx;
    }
  }
  if (StoreAFIdx >= 0 && (InternalRetLive & FlagBit_AF) == 0) {
    const auto* StoreAF = IR.GetOp<IR::IROp_StoreAF>(Ops[static_cast<size_t>(StoreAFIdx)].first);
    if (!StoreAF->Value.IsInvalid() && !StoreAF->Value.IsImmediate()) {
      const IR::Ref ValNode = IR.GetNode(StoreAF->Value);
      const auto* ValHeader = IR.GetOp<IR::IROp_Header>(StoreAF->Value);
      if (ValNode->GetUses() == 1 && ValHeader->Op == IR::IROps::OP_XOR &&
          (ValHeader->Size == IR::OpSize::i32Bit || ValHeader->Size == IR::OpSize::i64Bit)) {
        ssize_t AfHelperIdx = -1;
        const size_t Lo = StoreAFIdx > 16 ? static_cast<size_t>(StoreAFIdx) - 16 : 0;
        for (size_t Scan = static_cast<size_t>(StoreAFIdx); Scan-- > Lo;) {
          if (Ops[Scan].first == ValNode) {
            AfHelperIdx = static_cast<ssize_t>(Scan);
            break;
          }
        }
        if (AfHelperIdx >= 0) {
          const IR::PhysicalRegister HelperDest(ValNode);
          const auto Src1Reg = PhysicalRegForValue(IR, Src1);
          const auto Src2Reg = PhysicalRegForValue(IR, Src2);
          const bool HelperAliased =
            HelperDest.IsInvalid() ||
            !(HelperDest.AsRegClass() == IR::RegClass::GPR ||
              (HelperDest.AsRegClass() == IR::RegClass::GPRFixed && HelperDest.Reg == GuestAFRegister)) ||
            (Src1Reg.has_value() && *Src1Reg == HelperDest) ||
            (Src2Reg.has_value() && *Src2Reg == HelperDest);
          if (!HelperAliased) {
            const auto* Xor = IR.GetOp<IR::IROp_Xor>(ValNode);
            auto OperandMatches = [&](IR::OrderedNodeWrapper A, IR::OrderedNodeWrapper B) noexcept -> bool {
              if (A.IsInvalid() || B.IsInvalid()) {
                return false;
              }
              if (A.IsImmediate() || B.IsImmediate()) {
                uint64_t CA = 0;
                uint64_t CB = 0;
                return TryGetIntegerConstant(IR, A, CA) && TryGetIntegerConstant(IR, B, CB) && CA == CB;
              }
              if (A.ID() == B.ID()) {
                return true;
              }
              const auto RA = PhysicalRegForValue(IR, A);
              const auto RB = PhysicalRegForValue(IR, B);
              if (!RA.has_value() || !RB.has_value() || !(*RA == *RB)) {
                return false;
              }
              const size_t MinIdx = std::min(static_cast<size_t>(AfHelperIdx), Plan.AluIdx);
              const size_t MaxIdx = std::max(static_cast<size_t>(AfHelperIdx), Plan.AluIdx);
              for (size_t K = MinIdx + 1; K < MaxIdx; ++K) {
                if (OverwritesPhysicalReg(K, *RA)) {
                  return false;
                }
              }
              return true;
            };
            const bool MatchesOperands =
              (OperandMatches(Xor->Src1, Src1) && OperandMatches(Xor->Src2, Src2)) ||
              (OperandMatches(Xor->Src1, Src2) && OperandMatches(Xor->Src2, Src1));
            if (MatchesOperands) {
              Plan.State.ReplayAF = true;
              Plan.State.AfHelperSize = ValHeader->Size;
              Plan.SkipIndices.push_back(static_cast<size_t>(AfHelperIdx));
              Plan.SkipIndices.push_back(static_cast<size_t>(StoreAFIdx));
            }
          }
        }
      }
    }
  }

  std::sort(Plan.SkipIndices.begin(), Plan.SkipIndices.end());
  return Plan;
}
} // namespace FEXCore::CPU::Wasm64

namespace FEXCore::CPU {
Wasm64IRCompileResult CompileWasm64IR(const IR::IRListView& IR, uint64_t Entry, bool CheckTF, std::optional<uint32_t> ThunkImport,
                                      const WasmSystemImports& SystemImports, IR::OpSize GuestAddressSize,
                                      WasmReadOnlyMemoryReader ReadOnlyMemory) {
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
    const IR::IROp_Header* SelfLoopBranch {};
    uint32_t OpStart {0};
    uint32_t OpFullLen {0};
    uint32_t OpTermLen {0};
    IR::Ref TermNode {nullptr};
    IR::IROps TermOp {IR::IROps::OP_DUMMY};
    int32_t TermSyscallNextBlock {-1};
    bool TermExitHasConstRIP {false};
  };
  thread_local CompileScratch Scratch;
  Scratch.BeginCompile();
  fextl::vector<CompileBlock> Blocks;
  Blocks.reserve(ExpectedBlockCount);
  FastBlockMap BlockIndexByNode(Scratch);
  ActiveFastBlockMapGuard ActiveMapGuard(&BlockIndexByNode);
  fextl::vector<uint64_t> GuestEntries;
  GuestEntries.reserve(ExpectedBlockCount);
  fextl::vector<Wasm64::LoweringContext::EntryPointTarget> EntryPointTargets;
  EntryPointTargets.reserve(ExpectedBlockCount);
  fextl::vector<uint64_t> ExtraCodePages;
  uint32_t EntryBlockIndex = std::numeric_limits<uint32_t>::max();
  for (auto [Node, Header] : IR.GetBlocks()) {
    (void)Header;
    const auto* Block = IR.GetOp<IR::IROp_CodeBlock>(Node);
    Require(Block != nullptr, "Wasm64 JIT encountered null code block header");
    if (Block->EntryPoint) {
      Require(Block->GuestEntryOffset <= std::numeric_limits<uint64_t>::max() - Entry,
              "Wasm64 guest block entrypoint overflows for offset {}", Block->GuestEntryOffset);
    }
    Require(Blocks.size() < std::numeric_limits<uint32_t>::max(), "Wasm64 IR block count overflows uint32_t");

    const uint32_t Index = static_cast<uint32_t>(Blocks.size());
    const IR::NodeID NodeID = IR.WrapNode(Node).ID();
    const bool Inserted = BlockIndexByNode.Emplace(NodeID.Value, Index);
    Require(Inserted, "Wasm64 IR contains duplicate block node ID {}", NodeID.Value);
    Blocks.push_back({Node, NodeID, Block});

    // This is the same externally callable entry set published by the native
    // JIT. GuestBlockBoundary alone does not make a block a valid entry.
    if (Block->EntryPoint) {
      const uint64_t EntryRIP = Entry + Block->GuestEntryOffset;
      GuestEntries.push_back(EntryRIP);
      EntryPointTargets.push_back({EntryRIP, Index});
      if (Block->GuestEntryOffset == 0) {
        Require(EntryBlockIndex == std::numeric_limits<uint32_t>::max(), "Wasm64 IR contains multiple blocks at the original Compile Entry");
        EntryBlockIndex = Index;
      }
    }
  }
  Require(Blocks.size() == ExpectedBlockCount, "Wasm64 IR block count mismatch: header={}, iterated={}", ExpectedBlockCount, Blocks.size());
  Require(EntryBlockIndex != std::numeric_limits<uint32_t>::max(), "Wasm64 IR has no block at the original Compile Entry");

  // Reorder multi-entrypoint functions around a dominant loop header so the
  // header sits at block 0 and all non-header blocks form a forward DAG.
  if (Blocks.size() >= 3 && Blocks.size() <= 128 && GuestEntries.size() >= 2 && !CheckTF) {
    const size_t N = Blocks.size();
    fextl::vector<uint32_t> JumpInDegree(N, 0);
    fextl::vector<std::pair<int32_t, int32_t>> DirectSuccs(N, {-1, -1});
    fextl::vector<uint8_t> HasIndirectNoneExit(N, 0);
    bool HasAnySyscall = false;
    for (size_t Bi = 0; Bi < N && !HasAnySyscall; ++Bi) {
      for (auto [CodeNode, IROp] : IR.GetCode(Blocks[Bi].Node)) {
        if (IROp->Op == IR::IROps::OP_SYSCALL || IROp->Op == IR::IROps::OP_WASMSYSCALL) {
          HasAnySyscall = true;
          break;
        }
        if (IROp->Op == IR::IROps::OP_JUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
            DirectSuccs[Bi].first = Target;
            ++JumpInDegree[Target];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_CONDJUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
            DirectSuccs[Bi].first = Target;
            ++JumpInDegree[Target];
          }
          if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
            DirectSuccs[Bi].second = Target;
            ++JumpInDegree[Target];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
          const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
          if (Exit->Hint == IR::BranchHint::None) {
            HasIndirectNoneExit[Bi] = 1;
          }
          break;
        }
      }
    }
    if (!HasAnySyscall) {
      int32_t BestH = -1;
      uint32_t BestDeg = 1;
      for (size_t Bi = 0; Bi < N; ++Bi) {
        if ((Blocks[Bi].Header->EntryPoint || Blocks[Bi].Header->GuestBlockBoundary) && JumpInDegree[Bi] > BestDeg) {
          BestDeg = JumpInDegree[Bi];
          BestH = static_cast<int32_t>(Bi);
        }
      }
      if (BestH >= 0) {
        const uint32_t H = static_cast<uint32_t>(BestH);
        fextl::vector<fextl::vector<uint32_t>> DagSuccs(N);
        fextl::vector<uint32_t> DagInDeg(N, 0);
        auto AddDagEdge = [&](uint32_t U, uint32_t V) {
          if (V == H) {
            return;
          }
          DagSuccs[U].push_back(V);
          ++DagInDeg[V];
        };
        for (size_t Bi = 0; Bi < N; ++Bi) {
          if (DirectSuccs[Bi].first >= 0) {
            AddDagEdge(static_cast<uint32_t>(Bi), static_cast<uint32_t>(DirectSuccs[Bi].first));
          }
          if (DirectSuccs[Bi].second >= 0 && DirectSuccs[Bi].second != DirectSuccs[Bi].first) {
            AddDagEdge(static_cast<uint32_t>(Bi), static_cast<uint32_t>(DirectSuccs[Bi].second));
          }
          if (HasIndirectNoneExit[Bi] && EntryPointTargets.size() <= 64) {
            for (const auto& Target : EntryPointTargets) {
              AddDagEdge(static_cast<uint32_t>(Bi), Target.BlockIndex);
            }
          }
        }
        fextl::vector<uint32_t> Sorted;
        Sorted.reserve(N);
        fextl::vector<uint32_t> Queue;
        Queue.reserve(N);
        fextl::vector<uint8_t> Emitted(N, 0);
        Sorted.push_back(H);
        Emitted[H] = 1;
        for (const uint32_t V : DagSuccs[H]) {
          if (--DagInDeg[V] == 0 && !Emitted[V]) {
            Queue.push_back(V);
          }
        }
        for (uint32_t Bi = 0; Bi < N; ++Bi) {
          if (!Emitted[Bi] && DagInDeg[Bi] == 0 &&
              std::find(Queue.begin(), Queue.end(), Bi) == Queue.end()) {
            Queue.push_back(Bi);
          }
        }
        for (size_t QHead = 0; QHead < Queue.size(); ++QHead) {
          const uint32_t U = Queue[QHead];
          if (Emitted[U]) {
            continue;
          }
          Emitted[U] = 1;
          Sorted.push_back(U);
          for (const uint32_t V : DagSuccs[U]) {
            if (--DagInDeg[V] == 0 && !Emitted[V]) {
              Queue.push_back(V);
            }
          }
        }
        if (Sorted.size() == N && Sorted[0] == H) {
          bool Changed = false;
          for (size_t I = 0; I < N; ++I) {
            if (Sorted[I] != I) {
              Changed = true;
              break;
            }
          }
          if (Changed) {
            fextl::vector<CompileBlock> Reordered;
            Reordered.reserve(N);
            for (const uint32_t OldIdx : Sorted) {
              Reordered.push_back(Blocks[OldIdx]);
            }
            Blocks = std::move(Reordered);
            BlockIndexByNode.Clear();
            EntryPointTargets.clear();
            EntryBlockIndex = std::numeric_limits<uint32_t>::max();
            for (uint32_t Idx = 0; Idx < Blocks.size(); ++Idx) {
              BlockIndexByNode.Emplace(Blocks[Idx].NodeID.Value, Idx);
              if (Blocks[Idx].Header->EntryPoint) {
                const uint64_t EntryRIP = Entry + Blocks[Idx].Header->GuestEntryOffset;
                EntryPointTargets.push_back({EntryRIP, Idx});
                if (Blocks[Idx].Header->GuestEntryOffset == 0) {
                  EntryBlockIndex = Idx;
                }
              }
            }
          }
        }
      }
    }
  }

  // Place small contiguous single-caller callee chains right after their call
  // block (before RetBlock = B + 1) so call, body, and ret become forward jumps.
  if (Blocks.size() >= 3 && Blocks.size() <= 512 && GuestEntries.size() >= 2 && !CheckTF) {
    const size_t N = Blocks.size();
    enum class TermKind : uint8_t { Other, JumpNext, WasmSyscall, Call, Return };
    struct BlockEdgeInfo {
      TermKind Kind {TermKind::Other};
      int32_t CalleeStart {-1};
      int32_t RetBlock {-1};
      std::optional<uint64_t> SyscallNextRIP;
    };
    fextl::vector<BlockEdgeInfo> Info(N);
    fextl::vector<uint32_t> InDegree(N, 0);
    if (EntryBlockIndex < N) {
      ++InDegree[EntryBlockIndex];
    }

    auto ResolveEntryTarget = [&](uint64_t RIP) -> int32_t {
      for (const auto& Target : EntryPointTargets) {
        if (Target.GuestRIP == RIP) {
          return static_cast<int32_t>(Target.BlockIndex);
        }
      }
      return -1;
    };

    for (size_t Bi = 0; Bi < N; ++Bi) {
      Scratch.NodeConstVec.clear();
      std::array<std::optional<uint64_t>, 32> RegConst {};
      auto ResolveVal = [&](IR::OrderedNodeWrapper W, uint64_t& Out) -> bool {
        if (TryGetIntegerConstant(IR, W, Out)) {
          return true;
        }
        if (W.IsInvalid() || W.IsImmediate()) {
          return false;
        }
        const uint32_t WId = W.ID().Value;
        for (size_t K = Scratch.NodeConstVec.size(); K-- > 0;) {
          if (Scratch.NodeConstVec[K].first == WId) {
            Out = Scratch.NodeConstVec[K].second;
            return true;
          }
        }
        const auto Phys = IR::PhysicalRegister(IR.GetNode(W));
        if (Phys.AsRegClass() == IR::RegClass::GPR && Phys.Reg < RegConst.size() && RegConst[Phys.Reg].has_value()) {
          Out = *RegConst[Phys.Reg];
          return true;
        }
        return false;
      };

      for (auto [CodeNode, IROp] : IR.GetCode(Blocks[Bi].Node)) {
        const uint32_t NodeID = IR.WrapNode(CodeNode).ID().Value;
        std::optional<uint64_t> DefVal;
        if (IROp->Op == IR::IROps::OP_CONSTANT) {
          DefVal = IR.GetOp<IR::IROp_Constant>(CodeNode)->Constant;
        } else if (IROp->Op == IR::IROps::OP_ENTRYPOINTOFFSET) {
          const auto* EO = IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode);
          if (EO->Offset <= std::numeric_limits<uint64_t>::max() - Entry) {
            DefVal = Entry + EO->Offset;
          }
        } else if (IROp->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
          const auto* EO = IR.GetOp<IR::IROp_InlineEntrypointOffset>(CodeNode);
          if (EO->Offset <= std::numeric_limits<uint64_t>::max() - Entry) {
            DefVal = Entry + EO->Offset;
          }
        } else if (IROp->Op == IR::IROps::OP_COPY) {
          uint64_t V = 0;
          if (ResolveVal(IR.GetOp<IR::IROp_Copy>(CodeNode)->Source, V)) {
            DefVal = V;
          }
        } else if (IROp->Op == IR::IROps::OP_STOREREGISTER) {
          uint64_t V = 0;
          if (ResolveVal(IR.GetOp<IR::IROp_StoreRegister>(CodeNode)->Value, V)) {
            DefVal = V;
          }
        } else if (IROp->Op == IR::IROps::OP_STORECONTEXT) {
          const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
          if (Store->Class == IR::RegClass::GPR && IROp->Size == IR::OpSize::i64Bit &&
              Store->Offset == offsetof(FEXCore::Core::CpuStateFrame, State.rip)) {
            uint64_t V = 0;
            if (ResolveVal(Store->Value, V)) {
              Info[Bi].SyscallNextRIP = V;
            }
          }
        }
        if (DefVal.has_value()) {
          Scratch.NodeConstVec.emplace_back(NodeID, *DefVal);
        }
        if (IR::GetHasDest(IROp->Op) || IROp->Op == IR::IROps::OP_STOREREGISTER) {
          const auto Phys = IR::PhysicalRegister(CodeNode);
          if (Phys.AsRegClass() == IR::RegClass::GPR && Phys.Reg < RegConst.size()) {
            RegConst[Phys.Reg] = DefVal;
          }
        }

        if (IROp->Op == IR::IROps::OP_JUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
            ++InDegree[Target];
            if (static_cast<size_t>(Target) == Bi + 1) {
              Info[Bi].Kind = TermKind::JumpNext;
            }
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_CONDJUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
            ++InDegree[Target];
          }
          if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
            ++InDegree[Target];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_WASMSYSCALL) {
          Info[Bi].Kind = TermKind::WasmSyscall;
          int32_t NextIdx = -1;
          if (Info[Bi].SyscallNextRIP.has_value() && *Info[Bi].SyscallNextRIP <= std::numeric_limits<uint64_t>::max() - 2) {
            NextIdx = ResolveEntryTarget(*Info[Bi].SyscallNextRIP + 2);
          }
          if (NextIdx < 0 && Bi + 1 < N && Blocks[Bi + 1].Header->EntryPoint) {
            NextIdx = static_cast<int32_t>(Bi + 1);
          }
          if (NextIdx >= 0) {
            ++InDegree[NextIdx];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
          const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
          uint64_t ConstRIP = 0;
          const bool HasConstRIP = ResolveVal(Exit->NewRIP, ConstRIP);
          const int32_t TargetIdx = HasConstRIP ? ResolveEntryTarget(ConstRIP) : -1;
          if (Exit->Hint == IR::BranchHint::Call) {
            Info[Bi].Kind = TermKind::Call;
            Info[Bi].CalleeStart = TargetIdx;
            if (!Exit->CallReturnBlock.IsInvalid()) {
              if (const int32_t RetTarget = BlockIndexByNode.Find(Exit->CallReturnBlock.ID().Value); RetTarget >= 0) {
                Info[Bi].RetBlock = RetTarget;
              }
            }
            if (Info[Bi].RetBlock < 0 && !Exit->CallReturnAddress.IsInvalid()) {
              uint64_t RetRIP = 0;
              if (ResolveVal(Exit->CallReturnAddress, RetRIP)) {
                Info[Bi].RetBlock = ResolveEntryTarget(RetRIP);
              }
            }
            if (TargetIdx >= 0) {
              ++InDegree[TargetIdx];
            }
            if (Info[Bi].RetBlock >= 0) {
              ++InDegree[Info[Bi].RetBlock];
            }
          } else if (Exit->Hint == IR::BranchHint::Return) {
            Info[Bi].Kind = TermKind::Return;
          } else if (TargetIdx >= 0) {
            ++InDegree[TargetIdx];
          }
          break;
        }
        if (IROp->Op == IR::IROps::OP_SYSCALL || IROp->Op == IR::IROps::OP_BREAK ||
            IROp->Op == IR::IROps::OP_CPUID || IROp->Op == IR::IROps::OP_CALLBACKRETURN) {
          break;
        }
      }
    }

    {
      struct CalleeChain {
        uint32_t Caller;
        uint32_t Start;
        uint32_t End;
      };
      fextl::vector<CalleeChain> Chains;
      fextl::vector<uint8_t> Claimed(N, 0);
      for (uint32_t B = 0; B < N; ++B) {
        if (Info[B].Kind != TermKind::Call || Info[B].RetBlock != static_cast<int32_t>(B + 1)) {
          continue;
        }
        const int32_t Start = Info[B].CalleeStart;
        if (Start <= static_cast<int32_t>(B + 1) || static_cast<uint32_t>(Start) == EntryBlockIndex ||
            InDegree[Start] != 1 || Claimed[B]) {
          continue;
        }
        uint32_t Cur = static_cast<uint32_t>(Start);
        bool Valid = false;
        while (Cur < N && (Cur - static_cast<uint32_t>(Start)) < 8 && !Claimed[Cur]) {
          if (Cur != static_cast<uint32_t>(Start) && (Cur == EntryBlockIndex || InDegree[Cur] != 1)) {
            break;
          }
          if (Info[Cur].Kind == TermKind::Return) {
            Valid = true;
            break;
          }
          if (Info[Cur].Kind == TermKind::JumpNext) {
            ++Cur;
            continue;
          }
          if (Info[Cur].Kind == TermKind::WasmSyscall && Cur + 1 < N) {
            const uint64_t NextEntryRIP = Entry + Blocks[Cur + 1].Header->GuestEntryOffset;
            const bool MatchesNext =
              (Info[Cur].SyscallNextRIP.has_value() && *Info[Cur].SyscallNextRIP + 2 == NextEntryRIP) ||
              (!Info[Cur].SyscallNextRIP.has_value() && Blocks[Cur + 1].Header->EntryPoint);
            if (MatchesNext) {
              ++Cur;
              continue;
            }
          }
          break;
        }
        if (Valid && Cur < N) {
          bool Overlap = false;
          for (uint32_t k = static_cast<uint32_t>(Start); k <= Cur; ++k) {
            if (Claimed[k]) {
              Overlap = true;
              break;
            }
          }
          if (!Overlap) {
            Claimed[B] = 1;
            for (uint32_t k = static_cast<uint32_t>(Start); k <= Cur; ++k) {
              Claimed[k] = 1;
            }
            Chains.push_back({B, static_cast<uint32_t>(Start), Cur});
          }
        }
      }

      if (!Chains.empty()) {
        fextl::vector<uint8_t> IsMoved(N, 0);
        fextl::vector<int32_t> ChainAfterCaller(N, -1);
        for (size_t c = 0; c < Chains.size(); ++c) {
          ChainAfterCaller[Chains[c].Caller] = static_cast<int32_t>(c);
          for (uint32_t k = Chains[c].Start; k <= Chains[c].End; ++k) {
            IsMoved[k] = 1;
          }
        }
        fextl::vector<uint32_t> Sorted;
        Sorted.reserve(N);
        for (uint32_t i = 0; i < N; ++i) {
          if (IsMoved[i]) {
            continue;
          }
          Sorted.push_back(i);
          if (ChainAfterCaller[i] >= 0) {
            const auto& C = Chains[ChainAfterCaller[i]];
            for (uint32_t k = C.Start; k <= C.End; ++k) {
              Sorted.push_back(k);
            }
          }
        }
        if (Sorted.size() == N) {
          fextl::vector<CompileBlock> Reordered;
          Reordered.reserve(N);
          for (const uint32_t OldIdx : Sorted) {
            Reordered.push_back(Blocks[OldIdx]);
          }
          Blocks = std::move(Reordered);
          BlockIndexByNode.Clear();
          EntryPointTargets.clear();
          EntryBlockIndex = std::numeric_limits<uint32_t>::max();
          for (uint32_t Idx = 0; Idx < Blocks.size(); ++Idx) {
            BlockIndexByNode.Emplace(Blocks[Idx].NodeID.Value, Idx);
            if (Blocks[Idx].Header->EntryPoint) {
              const uint64_t EntryRIP = Entry + Blocks[Idx].Header->GuestEntryOffset;
              EntryPointTargets.push_back({EntryRIP, Idx});
              if (Blocks[Idx].Header->GuestEntryOffset == 0) {
                EntryBlockIndex = Idx;
              }
            }
          }
        }
      }
    }
  }

  const uint64_t GuestEntry = Entry;

  // Local zero is the frame parameter. Size the fixed part once, including
  // the last flag local. Spills are appended below in allocation order.
  using CodeEmitter::ValType;
  fextl::vector<ValType> Locals(WasmDeferredRetKindLocal + 1 - WasmGPRLocalBase, ValType::I64);
  std::fill(Locals.begin() + (WasmFPRLocalBase - WasmGPRLocalBase),
            Locals.begin() + (WasmMemFastAddrLocal - WasmGPRLocalBase), ValType::V128);
  Locals[WasmMemFastVecLocal - WasmGPRLocalBase] = ValType::V128;
  Locals[WasmNZCVLocal - WasmGPRLocalBase] = ValType::I32;
  std::fill(Locals.begin() + (WasmExtVecLocalBase - WasmGPRLocalBase),
            Locals.begin() + (WasmExtVecLocalBase + GuestExtVecCount - WasmGPRLocalBase), ValType::V128);
  SpillLocalMap SpillLocals;
  uint32_t SHA256LocalBase = 0;
  GuestRegisterMask UsedRegisters {0u, false, false, false, 0u};
  GuestRegisterMask DirtyRegisters {0u, false, false, false, 0u};
  auto MarkPhysicalRegisterInto = [](GuestRegisterMask& Mask, IR::PhysicalRegister Register) {
    if (Register.AsRegClass() == IR::RegClass::GPRFixed) {
      if (Register.Reg < GuestGPRCount) {
        Mask.GPRMask |= (1u << Register.Reg);
      } else if (Register.Reg == GuestPFRegister) {
        Mask.PF = true;
      } else if (Register.Reg == GuestAFRegister) {
        Mask.AF = true;
      }
    } else if (Register.AsRegClass() == IR::RegClass::FPRFixed) {
      if (Register.Reg < XMMRegisterCount) {
        Mask.XMMMask |= (1u << Register.Reg);
      }
    }
  };
  auto MarkPhysicalRegister = [&](IR::PhysicalRegister Register) {
    MarkPhysicalRegisterInto(UsedRegisters, Register);
  };
  auto MarkDirtyPhysicalRegister = [&](IR::PhysicalRegister Register) {
    MarkPhysicalRegisterInto(UsedRegisters, Register);
    MarkPhysicalRegisterInto(DirtyRegisters, Register);
  };
  auto MarkContextOverlapInto = [](GuestRegisterMask& Mask, uint32_t Offset, uint64_t Bytes) {
    const uint64_t Start = Offset;
    const uint64_t End = Start + Bytes;
    constexpr uint64_t GPRStart = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
    for (uint32_t Register = 0; Register < GuestGPRCount; ++Register) {
      const uint64_t RegStart = GPRStart + Register * sizeof(uint64_t);
      if (Start < RegStart + sizeof(uint64_t) && RegStart < End) {
        Mask.GPRMask |= (1u << Register);
      }
    }
    constexpr uint64_t PFStart = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
    constexpr uint64_t AFStart = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
    constexpr uint64_t NZCVStart = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
    if ((Start < PFStart + sizeof(uint32_t) && PFStart < End) ||
        (Start < AFStart + sizeof(uint32_t) && AFStart < End)) {
      Mask.PF = true;
      Mask.AF = true;
    }
    if (Start < NZCVStart + sizeof(uint32_t) && NZCVStart < End) {
      Mask.NZCV = true;
    }
    constexpr uint64_t XMMStart = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data);
    for (uint32_t Register = 0; Register < XMMRegisterCount; ++Register) {
      const uint64_t RegStart = XMMStart + Register * VectorRegisterBytes;
      if (Start < RegStart + VectorRegisterBytes && RegStart < End) {
        Mask.XMMMask |= (1u << Register);
      }
    }
  };
  bool WritesCsIdx = false;
  auto MarkContextOverlap = [&](uint32_t Offset, uint64_t Bytes, bool IsStore) {
    MarkContextOverlapInto(UsedRegisters, Offset, Bytes);
    if (IsStore) {
      MarkContextOverlapInto(DirtyRegisters, Offset, Bytes);
      constexpr uint64_t CsStart = offsetof(FEXCore::Core::CpuStateFrame, State.cs_idx);
      if (Offset < CsStart + sizeof(uint16_t) && CsStart < static_cast<uint64_t>(Offset) + Bytes) {
        WritesCsIdx = true;
      }
    }
  };
  auto MarkDirtyWrapper = [&](IR::OrderedNodeWrapper Wrapper) {
    if (Wrapper.IsInvalid()) {
      return;
    }
    if (Wrapper.IsImmediate()) {
      MarkDirtyPhysicalRegister(IR::PhysicalRegister(Wrapper));
    } else {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Wrapper);
      if (Header->Op != IR::IROps::OP_INLINECONSTANT && Header->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
        MarkDirtyPhysicalRegister(IR::PhysicalRegister(IR.GetNode(Wrapper)));
      }
    }
  };
  auto IsNonMemoryOp = [](IR::IROps Op) noexcept -> bool {
    switch (Op) {
    case IR::IROps::OP_BEGINBLOCK:
    case IR::IROps::OP_ENDBLOCK:
    case IR::IROps::OP_CODEBLOCK:
    case IR::IROps::OP_GUESTOPCODE:
    case IR::IROps::OP_INVALIDATEFLAGS:
    case IR::IROps::OP_JUMP:
    case IR::IROps::OP_CONDJUMP:
    case IR::IROps::OP_EXITFUNCTION:
    case IR::IROps::OP_LOADCONTEXT:
    case IR::IROps::OP_STORECONTEXT:
    case IR::IROps::OP_LOADCONTEXTPAIR:
    case IR::IROps::OP_STORECONTEXTPAIR:
    case IR::IROps::OP_SPILLREGISTER:
    case IR::IROps::OP_FILLREGISTER:
    case IR::IROps::OP_CONSTANT:
    case IR::IROps::OP_INLINECONSTANT:
    case IR::IROps::OP_INLINEENTRYPOINTOFFSET:
    case IR::IROps::OP_ENTRYPOINTOFFSET:
    case IR::IROps::OP_COPY:
    case IR::IROps::OP_LOADREGISTER:
    case IR::IROps::OP_STOREREGISTER:
    case IR::IROps::OP_LOADPF:
    case IR::IROps::OP_STOREPF:
    case IR::IROps::OP_LOADAF:
    case IR::IROps::OP_STOREAF:
    case IR::IROps::OP_LOADNZCV:
    case IR::IROps::OP_STORENZCV:
    case IR::IROps::OP_ADD:
    case IR::IROps::OP_SUB:
    case IR::IROps::OP_ADDWITHFLAGS:
    case IR::IROps::OP_SUBWITHFLAGS:
    case IR::IROps::OP_ADDNZCV:
    case IR::IROps::OP_SUBNZCV:
    case IR::IROps::OP_ADDSHIFT:
    case IR::IROps::OP_SUBSHIFT:
    case IR::IROps::OP_AND:
    case IR::IROps::OP_OR:
    case IR::IROps::OP_XOR:
    case IR::IROps::OP_ANDN:
    case IR::IROps::OP_ANDWITHFLAGS:
    case IR::IROps::OP_TESTNZ:
    case IR::IROps::OP_TESTZ:
    case IR::IROps::OP_LSHL:
    case IR::IROps::OP_LSHR:
    case IR::IROps::OP_ASHR:
    case IR::IROps::OP_ROR:
    case IR::IROps::OP_NEG:
    case IR::IROps::OP_NOT:
    case IR::IROps::OP_MUL:
    case IR::IROps::OP_UMUL:
    case IR::IROps::OP_WASMMADD:
    case IR::IROps::OP_WASMADDRSCALEADD:
    case IR::IROps::OP_WASMBITFIELDANDSHIFT:
    case IR::IROps::OP_WASMROTXOR:
    case IR::IROps::OP_WASMXORMUL:
    case IR::IROps::OP_WASMMASKALU:
    case IR::IROps::OP_WASMSHIFTALU:
    case IR::IROps::OP_WASMBITSELECT:
    case IR::IROps::OP_WASMEXTENDALU:
    case IR::IROps::OP_WASMMINMAX:
    case IR::IROps::OP_WASMABS:
    case IR::IROps::OP_WASMTHREEWAYCMP:
    case IR::IROps::OP_BFE:
    case IR::IROps::OP_SBFE:
    case IR::IROps::OP_BFI:
    case IR::IROps::OP_SELECT:
    case IR::IROps::OP_NZCVSELECT:
    case IR::IROps::OP_ADC:
    case IR::IROps::OP_SBB:
    case IR::IROps::OP_ADCZERO:
    case IR::IROps::OP_ADCWITHFLAGS:
    case IR::IROps::OP_SBBWITHFLAGS:
    case IR::IROps::OP_ADCZEROWITHFLAGS:
    case IR::IROps::OP_ADCNZCV:
    case IR::IROps::OP_SBBNZCV:
    case IR::IROps::OP_CARRYINVERT:
    case IR::IROps::OP_RMIFNZCV:
    case IR::IROps::OP_SETSMALLNZV:
    case IR::IROps::OP_SHIFTFLAGS:
    case IR::IROps::OP_ROTATEFLAGS:
    case IR::IROps::OP_CONDADDNZCV:
    case IR::IROps::OP_CONDSUBNZCV:
    case IR::IROps::OP_CMPPAIRZ:
    case IR::IROps::OP_NZCVSELECTINCREMENT:
    case IR::IROps::OP_NZCVSELECTV:
    case IR::IROps::OP_SYSCALL:
    case IR::IROps::OP_WASMSYSCALL:
      return true;
    default:
      return false;
    }
  };
  struct PreScanConstTracker {
    const IR::IRListView& IR;
    uint64_t Entry;
    std::array<std::optional<uint64_t>, Wasm64AllocatedGPRCount> KnownGPR {};
    std::array<std::optional<uint64_t>, Wasm64FixedGPRCount> KnownFixed {};
    std::optional<uint64_t> LastConstantRIP;

    void Reset() {
      KnownGPR.fill(std::nullopt);
      KnownFixed.fill(std::nullopt);
      LastConstantRIP.reset();
    }

    bool Resolve(IR::OrderedNodeWrapper Value, uint64_t& Out) const {
      if (TryGetRIPConstant(IR, Value, Entry, Out)) {
        return true;
      }
      if (Value.IsInvalid()) {
        return false;
      }
      const IR::PhysicalRegister Reg = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
      if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount && KnownGPR[Reg.Reg].has_value()) {
        Out = *KnownGPR[Reg.Reg];
        return true;
      }
      if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount && KnownFixed[Reg.Reg].has_value()) {
        Out = *KnownFixed[Reg.Reg];
        return true;
      }
      return false;
    }

    void ClearReg(IR::PhysicalRegister Reg) {
      if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
        KnownGPR[Reg.Reg].reset();
      } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
        KnownFixed[Reg.Reg].reset();
      }
    }

    void ClearWrapper(IR::OrderedNodeWrapper Wrapper) {
      if (Wrapper.IsInvalid()) {
        return;
      }
      if (Wrapper.IsImmediate()) {
        ClearReg(IR::PhysicalRegister(Wrapper));
      } else {
        const auto* Header = IR.GetOp<IR::IROp_Header>(Wrapper);
        if (Header->Op != IR::IROps::OP_INLINECONSTANT && Header->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
          ClearReg(IR::PhysicalRegister(IR.GetNode(Wrapper)));
        }
      }
    }

    void SetDest(IR::Ref CodeNode, uint64_t Value) {
      const IR::PhysicalRegister Reg(CodeNode);
      if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < Wasm64AllocatedGPRCount) {
        KnownGPR[Reg.Reg] = Value;
      } else if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < Wasm64FixedGPRCount) {
        KnownFixed[Reg.Reg] = Value;
      }
    }

    void Observe(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
      if (IR::GetHasDest(IROp->Op)) {
        ClearReg(IR::PhysicalRegister(CodeNode));
      }
      switch (IROp->Op) {
      case IR::IROps::OP_STOREREGISTER:
        ClearReg(IR::PhysicalRegister(CodeNode));
        break;
      case IR::IROps::OP_PUSHTWO:
        ClearWrapper(IR.GetOp<IR::IROp_PushTwo>(CodeNode)->Addr);
        break;
      case IR::IROps::OP_POP: {
        const auto* Op = IR.GetOp<IR::IROp_Pop>(CodeNode);
        ClearWrapper(Op->InoutAddr);
        ClearWrapper(Op->OutValue);
        break;
      }
      case IR::IROps::OP_POPTWO: {
        const auto* Op = IR.GetOp<IR::IROp_PopTwo>(CodeNode);
        ClearWrapper(Op->InoutAddr);
        ClearWrapper(Op->OutValue1);
        ClearWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_CASPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_CASPair>(CodeNode);
        ClearWrapper(Op->OutLo);
        ClearWrapper(Op->OutHi);
        break;
      }
      case IR::IROps::OP_LOADMEMPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
        ClearWrapper(Op->OutValue1);
        ClearWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_DIV: {
        const auto* Op = IR.GetOp<IR::IROp_Div>(CodeNode);
        ClearWrapper(Op->OutQuotient);
        ClearWrapper(Op->OutRemainder);
        break;
      }
      case IR::IROps::OP_UDIV: {
        const auto* Op = IR.GetOp<IR::IROp_UDiv>(CodeNode);
        ClearWrapper(Op->OutQuotient);
        ClearWrapper(Op->OutRemainder);
        break;
      }
      case IR::IROps::OP_CPUID: {
        Reset();
        break;
      }
      case IR::IROps::OP_XGETBV: {
        const auto* Op = IR.GetOp<IR::IROp_XGetBV>(CodeNode);
        ClearWrapper(Op->OutEAX);
        ClearWrapper(Op->OutEDX);
        break;
      }
      case IR::IROps::OP_MEMCPY: {
        const auto* Op = IR.GetOp<IR::IROp_MemCpy>(CodeNode);
        ClearWrapper(Op->OutDstAddress);
        ClearWrapper(Op->OutSrcAddress);
        KnownFixed[FEXCore::X86State::REG_RCX].reset();
        KnownFixed[FEXCore::X86State::REG_RSI].reset();
        KnownFixed[FEXCore::X86State::REG_RDI].reset();
        break;
      }
      case IR::IROps::OP_WASMREPMEMCPY32: {
        const auto* Op = IR.GetOp<IR::IROp_WasmRepMemCpy32>(CodeNode);
        ClearWrapper(Op->OutDstAddress);
        ClearWrapper(Op->OutSrcAddress);
        KnownFixed[FEXCore::X86State::REG_RCX].reset();
        KnownFixed[FEXCore::X86State::REG_RSI].reset();
        KnownFixed[FEXCore::X86State::REG_RDI].reset();
        break;
      }
      case IR::IROps::OP_MEMSET:
      case IR::IROps::OP_WASMREPMEMSET32:
        KnownFixed[FEXCore::X86State::REG_RCX].reset();
        KnownFixed[FEXCore::X86State::REG_RDI].reset();
        break;
      case IR::IROps::OP_LOADCONTEXTPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_LoadContextPair>(CodeNode);
        ClearWrapper(Op->OutValue1);
        ClearWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_CONTEXTCLEAR:
      case IR::IROps::OP_THUNK:
        KnownGPR.fill(std::nullopt);
        KnownFixed.fill(std::nullopt);
        LastConstantRIP.reset();
        break;
      case IR::IROps::OP_CONSTANT:
        SetDest(CodeNode, IR.GetOp<IR::IROp_Constant>(CodeNode)->Constant);
        break;
      case IR::IROps::OP_ENTRYPOINTOFFSET:
        SetDest(CodeNode, Entry + IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode)->Offset);
        break;
      case IR::IROps::OP_COPY: {
        const auto* Op = IR.GetOp<IR::IROp_Copy>(CodeNode);
        uint64_t Val = 0;
        if (Resolve(Op->Source, Val)) {
          SetDest(CodeNode, Val);
        }
        break;
      }
      case IR::IROps::OP_STORECONTEXT: {
        const auto* Op = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
        if (Op->Offset == offsetof(FEXCore::Core::CpuStateFrame, State.rip)) {
          uint64_t Val = 0;
          if (Resolve(Op->Value, Val)) {
            LastConstantRIP = Val;
          } else {
            LastConstantRIP.reset();
          }
        }
        break;
      }
      default:
        break;
      }
    }
  };
  PreScanConstTracker ConstTracker {IR, Entry};

  bool HasPotentialGuestMem = false;
  bool HasDecodedSyscall = false;
  bool HasInlineableSyscall = false;
  bool HasStringMemOp = false;
  bool WritesSystemFlags = false;
  bool HasSSEFloatFastPathOp = false;
  bool WritesMXCSR = false;
  bool HasUnexpectedMaterializeOp = false;
  fextl::vector<bool> BlockReadsIncomingR11(Blocks.size(), false);
  uint32_t StackPageOpCount = 0;
  bool EntryBlockHasStackPageOp = false;
  uint32_t Arm64StackPageOpCount = 0;
  bool EntryBlockHasArm64StackPageOp = false;
  std::array<bool, 64> BlockArm64Sp {};
  constexpr uint32_t Flags8Offset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[8]);
  constexpr uint32_t MXCSRStateOffset = offsetof(FEXCore::Core::CPUState, mxcsr);
  fextl::vector<bool> NeedsLoopBudgetCheck(Blocks.size(), false);
  fextl::vector<std::optional<uint32_t>> UncondSucc(Blocks.size());
  fextl::vector<std::optional<uint64_t>> ExitConstRIPs;
  fextl::vector<GuestRegisterMask> BlockDirtyRegisters(Blocks.size());
  GuestRegisterMask AllDirtyRegisters = DirtyRegisters;
  bool CanCacheExtGPR = true;
  bool CanCacheExtVec = true;
  uint32_t GuestMemOpCount = 0;
  fextl::vector<uint32_t> BlockMemOpCount(Blocks.size(), 0);
  for (uint32_t BlockIdx = 0; BlockIdx < Blocks.size(); ++BlockIdx) {
    auto& Block = Blocks[BlockIdx];
    Block.OpStart = static_cast<uint32_t>(Scratch.AllOps.size());
    Block.TermNode = nullptr;
    Block.TermOp = IR::IROps::OP_DUMMY;
    ConstTracker.Reset();
    DirtyRegisters = GuestRegisterMask {};
    BlockArm64Sp.fill(false);
    bool HasComplexExitOrString = false;
    bool BlockWroteR11 = false;
    for (auto [CodeNode, IROp] : IR.GetCode(Block.Node)) {
      Scratch.AllOps.emplace_back(CodeNode, IROp);
      if (Block.TermNode == nullptr && IsBlockTerminator(IROp->Op)) {
        Block.TermNode = CodeNode;
        Block.TermOp = IROp->Op;
        Block.OpTermLen = static_cast<uint32_t>(Scratch.AllOps.size()) - Block.OpStart;
      }
      if (!IsNonMemoryOp(IROp->Op)) {
        HasPotentialGuestMem = true;
      }
      auto IsX86StackBase = [&](IR::OrderedNodeWrapper Addr) {
        if (Addr.IsInvalid()) {
          return false;
        }
        const IR::PhysicalRegister Reg = Addr.IsImmediate() ? IR::PhysicalRegister(Addr) : IR::PhysicalRegister(IR.GetNode(Addr));
        return Reg.AsRegClass() == IR::RegClass::GPRFixed &&
               (Reg.Reg == FEXCore::X86State::REG_RSP || Reg.Reg == FEXCore::X86State::REG_RBP);
      };
      auto IsArm64SpBase = [&](IR::OrderedNodeWrapper Addr) {
        if (Addr.IsInvalid()) {
          return false;
        }
        const IR::PhysicalRegister Reg = Addr.IsImmediate() ? IR::PhysicalRegister(Addr) : IR::PhysicalRegister(IR.GetNode(Addr));
        if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Reg)) {
          return BlockArm64Sp[*Slot];
        }
        return false;
      };
      bool IsStackPageOp = false;
      bool IsArm64StackPageOp = false;
      switch (IROp->Op) {
      case IR::IROps::OP_PUSH:
      case IR::IROps::OP_POP:
      case IR::IROps::OP_PUSHTWO:
      case IR::IROps::OP_POPTWO:
        IsStackPageOp = true;
        break;
      case IR::IROps::OP_LOADMEM: {
        ++GuestMemOpCount;
        ++BlockMemOpCount[BlockIdx];
        const auto* Load = IR.GetOp<IR::IROp_LoadMem>(CodeNode);
        if (Load->Class == IR::RegClass::GPR || Load->Class == IR::RegClass::FPR) {
          if (IsX86StackBase(Load->Addr)) {
            IsStackPageOp = true;
          } else if (IsArm64SpBase(Load->Addr)) {
            IsArm64StackPageOp = true;
          }
        }
        break;
      }
      case IR::IROps::OP_WASMLOADMEM: {
        ++GuestMemOpCount;
        ++BlockMemOpCount[BlockIdx];
        const auto* Load = IR.GetOp<IR::IROp_WasmLoadMem>(CodeNode);
        if ((Load->Class == IR::RegClass::GPR || Load->Class == IR::RegClass::FPR) && IsX86StackBase(Load->Addr)) {
          IsStackPageOp = true;
        }
        break;
      }
      case IR::IROps::OP_STOREMEM: {
        ++GuestMemOpCount;
        ++BlockMemOpCount[BlockIdx];
        const auto* Store = IR.GetOp<IR::IROp_StoreMem>(CodeNode);
        if (Store->Class == IR::RegClass::GPR || Store->Class == IR::RegClass::FPR) {
          if (IsX86StackBase(Store->Addr)) {
            IsStackPageOp = true;
          } else if (IsArm64SpBase(Store->Addr)) {
            IsArm64StackPageOp = true;
          }
        }
        break;
      }
      case IR::IROps::OP_LOADMEMTSO:
      case IR::IROps::OP_WASMLOADMEMTSO:
      case IR::IROps::OP_STOREMEMTSO:
        ++GuestMemOpCount;
        ++BlockMemOpCount[BlockIdx];
        break;
      case IR::IROps::OP_WASMSYSCALL:
        if (IR.GetOp<IR::IROp_WasmSyscall>(CodeNode)->IsSyscallInst) {
          IsStackPageOp = true;
        }
        break;
      default:
        break;
      }
      if (IROp->Op == IR::IROps::OP_LOADCONTEXT) {
        const auto* Load = IR.GetOp<IR::IROp_LoadContext>(CodeNode);
        if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
          bool IsSp = false;
          if (Load->Class == IR::RegClass::GPR) {
            if (const auto ExtIdx = TryGetExtGPRIndex(Load->Offset, IROp->Size)) {
              IsSp = (*ExtIdx == 15);
            }
          }
          BlockArm64Sp[*Slot] = IsSp;
        }
      } else if (IROp->Op == IR::IROps::OP_ADD || IROp->Op == IR::IROps::OP_SUB) {
        if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
          const IR::OrderedNodeWrapper Src1 =
            IROp->Op == IR::IROps::OP_ADD ? IR.GetOp<IR::IROp_Add>(CodeNode)->Src1
                                          : IR.GetOp<IR::IROp_Sub>(CodeNode)->Src1;
          BlockArm64Sp[*Slot] = (IROp->Size == IR::OpSize::i64Bit) && IsArm64SpBase(Src1);
        }
      } else if (IROp->Op == IR::IROps::OP_STOREREGISTER || IROp->Op == IR::IROps::OP_COPY) {
        if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
          const IR::OrderedNodeWrapper Src =
            IROp->Op == IR::IROps::OP_STOREREGISTER ? IR.GetOp<IR::IROp_StoreRegister>(CodeNode)->Value
                                                    : IR.GetOp<IR::IROp_Copy>(CodeNode)->Source;
          BlockArm64Sp[*Slot] = IsArm64SpBase(Src);
        }
      } else if (IR::GetHasDest(IROp->Op)) {
        if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(IR::PhysicalRegister(CodeNode))) {
          BlockArm64Sp[*Slot] = false;
        }
      }
      if (IsStackPageOp) {
        ++StackPageOpCount;
        if (BlockIdx == EntryBlockIndex) {
          EntryBlockHasStackPageOp = true;
        }
      }
      if (IsArm64StackPageOp) {
        ++Arm64StackPageOpCount;
        if (BlockIdx == EntryBlockIndex) {
          EntryBlockHasArm64StackPageOp = true;
        }
      }
      if (IROp->Op == IR::IROps::OP_WASMSYSCALL) {
        if (IR.GetOp<IR::IROp_WasmSyscall>(CodeNode)->IsSyscallInst) {
          HasDecodedSyscall = true;
          const auto KnownRAX = ConstTracker.KnownFixed[FEXCore::X86State::REG_RAX];
          if (!KnownRAX.has_value() || *KnownRAX == 0 || *KnownRAX == 1 || *KnownRAX == 24 ||
              *KnownRAX == 39 || *KnownRAX == 110 || *KnownRAX == 186 || *KnownRAX == 228) {
            HasInlineableSyscall = true;
          }
          if (GuestAddressSize == IR::OpSize::i64Bit) {
            UsedRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_R11);
            DirtyRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_R11);
          }
        }
        UsedRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RAX);
        DirtyRegisters.GPRMask |= (1u << FEXCore::X86State::REG_RAX);
      } else if (IROp->Op == IR::IROps::OP_SYSCALL && SystemImports.IsArm64Guest &&
                 SystemImports.FastSyscall && (SystemImports.RawSyscallFlags || SystemImports.RawSyscall0)) {
        HasInlineableSyscall = true;
      }
      if (IROp->Op == IR::IROps::OP_VFADDSCALARINSERT || IROp->Op == IR::IROps::OP_VFSUBSCALARINSERT ||
          IROp->Op == IR::IROps::OP_WASMFLOATMULADD ||
          IROp->Op == IR::IROps::OP_VFMULSCALARINSERT || IROp->Op == IR::IROps::OP_VFDIVSCALARINSERT ||
          IROp->Op == IR::IROps::OP_VFSQRTSCALARINSERT || IROp->Op == IR::IROps::OP_VFADD ||
          IROp->Op == IR::IROps::OP_VFSUB || IROp->Op == IR::IROps::OP_VFMUL ||
          IROp->Op == IR::IROps::OP_WASMVECTORFLOATMULADD ||
          IROp->Op == IR::IROps::OP_VFDIV || IROp->Op == IR::IROps::OP_VFSQRT ||
          IROp->Op == IR::IROps::OP_VFMIN || IROp->Op == IR::IROps::OP_VFMAX ||
          IROp->Op == IR::IROps::OP_VFCMPEQ || IROp->Op == IR::IROps::OP_VFCMPNEQ ||
          IROp->Op == IR::IROps::OP_VFCMPLT || IROp->Op == IR::IROps::OP_VFCMPGT ||
          IROp->Op == IR::IROps::OP_VFCMPLE || IROp->Op == IR::IROps::OP_VFCMPORD ||
          IROp->Op == IR::IROps::OP_VFCMPUNO || IROp->Op == IR::IROps::OP_VECTOR_STOF ||
          IROp->Op == IR::IROps::OP_FCMP || IROp->Op == IR::IROps::OP_VFMINSCALARINSERT ||
          IROp->Op == IR::IROps::OP_VFMAXSCALARINSERT || IROp->Op == IR::IROps::OP_VFCMPSCALARINSERT ||
          IROp->Op == IR::IROps::OP_VECTOR_FTOF || IROp->Op == IR::IROps::OP_VFTOFSCALARINSERT ||
          IROp->Op == IR::IROps::OP_FLOAT_FTOF || IROp->Op == IR::IROps::OP_VECTOR_FTOI ||
          IROp->Op == IR::IROps::OP_VFTOISCALARINSERT || IROp->Op == IR::IROps::OP_VSTOFGPRINSERT ||
          IROp->Op == IR::IROps::OP_FLOAT_TOGPR_ZS || IROp->Op == IR::IROps::OP_FLOAT_TOGPR_S ||
          IROp->Op == IR::IROps::OP_VFADDP || IROp->Op == IR::IROps::OP_VFADDV ||
          IROp->Op == IR::IROps::OP_VECTOR_FTOS || IROp->Op == IR::IROps::OP_VECTOR_FTOZS ||
          IROp->Op == IR::IROps::OP_VECTOR_F64TOI32) {
        HasSSEFloatFastPathOp = true;
      }
      if (IROp->Op == IR::IROps::OP_SETROUNDINGMODE || IROp->Op == IR::IROps::OP_PUSHROUNDINGMODE ||
          IROp->Op == IR::IROps::OP_POPROUNDINGMODE || IROp->Op == IR::IROps::OP_WASMCHECKMXCSR ||
          IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED || IROp->Op == IR::IROps::OP_CONTEXTCLEAR ||
          IROp->Op == IR::IROps::OP_THUNK || IROp->Op == IR::IROps::OP_SYSCALL ||
          IROp->Op == IR::IROps::OP_WASMSYSCALL || IROp->Op == IR::IROps::OP_CALLBACKRETURN) {
        WritesMXCSR = true;
      }
      if (IROp->Op == IR::IROps::OP_STORECONTEXT) {
        const uint32_t Off = IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Offset;
        if (Off < Flags8Offset + 16 && Flags8Offset < Off + 32) {
          WritesSystemFlags = true;
        }
        if (Off < MXCSRStateOffset + 4 && MXCSRStateOffset < Off + 32) {
          WritesMXCSR = true;
        }
      } else if (IROp->Op == IR::IROps::OP_STORECONTEXTPAIR) {
        const uint32_t Off = IR.GetOp<IR::IROp_StoreContextPair>(CodeNode)->Offset;
        if (Off < Flags8Offset + 16 && Flags8Offset < Off + 32) {
          WritesSystemFlags = true;
        }
        if (Off < MXCSRStateOffset + 4 && MXCSRStateOffset < Off + 32) {
          WritesMXCSR = true;
        }
      } else if (IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED || IROp->Op == IR::IROps::OP_CONTEXTCLEAR ||
                 IROp->Op == IR::IROps::OP_THUNK) {
        WritesSystemFlags = true;
      }
      if (IROp->Op == IR::IROps::OP_SYSCALL || IROp->Op == IR::IROps::OP_WASMSYSCALL ||
          IROp->Op == IR::IROps::OP_THUNK || IROp->Op == IR::IROps::OP_MEMCPY ||
          IROp->Op == IR::IROps::OP_MEMSET || IROp->Op == IR::IROps::OP_WASMREPMEMCPY32 ||
          IROp->Op == IR::IROps::OP_WASMREPMEMSET32 || IROp->Op == IR::IROps::OP_BREAK ||
          IROp->Op == IR::IROps::OP_CPUID || IROp->Op == IR::IROps::OP_CALLBACKRETURN) {
        HasComplexExitOrString = true;
      }
      if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
        const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
        uint64_t ConstRIP = 0;
        if (ConstTracker.Resolve(Exit->NewRIP, ConstRIP)) {
          ExitConstRIPs.push_back(ConstRIP);
          for (const auto& Target : EntryPointTargets) {
            if (Target.GuestRIP == ConstRIP) {
              if (Target.BlockIndex <= BlockIdx) {
                NeedsLoopBudgetCheck[Target.BlockIndex] = true;
              }
              if (!HasComplexExitOrString && !CheckTF && !WritesCsIdx && Target.BlockIndex != BlockIdx) {
                UncondSucc[BlockIdx] = Target.BlockIndex;
              }
              break;
            }
          }
        } else {
          ExitConstRIPs.push_back(std::nullopt);
          if ((Exit->Hint == IR::BranchHint::None &&
               EntryPointTargets.size() >= 2 && EntryPointTargets.size() <= 64) ||
              (Exit->Hint == IR::BranchHint::Return && EntryPointTargets.size() <= 8) ||
              (Exit->Hint != IR::BranchHint::Return && EntryPointTargets.size() <= 4)) {
            for (const auto& Target : EntryPointTargets) {
              if (Target.BlockIndex <= BlockIdx) {
                NeedsLoopBudgetCheck[Target.BlockIndex] = true;
              }
            }
          }
        }
      } else if (IROp->Op == IR::IROps::OP_JUMP) {
        const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
        if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
          const uint32_t TargetIdx = static_cast<uint32_t>(Target);
          if (TargetIdx <= BlockIdx) {
            NeedsLoopBudgetCheck[TargetIdx] = true;
          }
          if (!HasComplexExitOrString && TargetIdx != BlockIdx) {
            UncondSucc[BlockIdx] = TargetIdx;
          }
        }
      } else if (IROp->Op == IR::IROps::OP_CONDJUMP) {
        const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
        if (BlockIdx + 1 < Blocks.size() && (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary)) {
          const auto TrueID = Jump->TrueBlock.ID().Value;
          const auto FalseID = Jump->FalseBlock.ID().Value;
          const auto NextID = Blocks[BlockIdx + 1].NodeID.Value;
          if ((TrueID == Block.NodeID.Value && FalseID == NextID) || (FalseID == Block.NodeID.Value && TrueID == NextID)) {
            Block.SelfLoopBranch = IROp;
          }
        }
        if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value);
            Target >= 0 && static_cast<uint32_t>(Target) <= BlockIdx) {
          NeedsLoopBudgetCheck[Target] = true;
        }
        if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value);
            Target >= 0 && static_cast<uint32_t>(Target) <= BlockIdx) {
          NeedsLoopBudgetCheck[Target] = true;
        }
      }
      if (IR::GetHasDest(IROp->Op)) {
        MarkDirtyPhysicalRegister(IR::PhysicalRegister(CodeNode));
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
      case IR::IROps::OP_PUSHTWO: {
        const auto* Op = IR.GetOp<IR::IROp_PushTwo>(CodeNode);
        MarkDirtyWrapper(Op->Addr);
        break;
      }
      case IR::IROps::OP_POP: {
        const auto* Op = IR.GetOp<IR::IROp_Pop>(CodeNode);
        MarkDirtyWrapper(Op->InoutAddr);
        MarkDirtyWrapper(Op->OutValue);
        break;
      }
      case IR::IROps::OP_POPTWO: {
        const auto* Op = IR.GetOp<IR::IROp_PopTwo>(CodeNode);
        MarkDirtyWrapper(Op->InoutAddr);
        MarkDirtyWrapper(Op->OutValue1);
        MarkDirtyWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_CASPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_CASPair>(CodeNode);
        MarkDirtyWrapper(Op->OutLo);
        MarkDirtyWrapper(Op->OutHi);
        break;
      }
      case IR::IROps::OP_LOADMEMPAIR: {
        const auto* Op = IR.GetOp<IR::IROp_LoadMemPair>(CodeNode);
        MarkDirtyWrapper(Op->OutValue1);
        MarkDirtyWrapper(Op->OutValue2);
        break;
      }
      case IR::IROps::OP_DIV: {
        const auto* Op = IR.GetOp<IR::IROp_Div>(CodeNode);
        MarkDirtyWrapper(Op->OutQuotient);
        MarkDirtyWrapper(Op->OutRemainder);
        break;
      }
      case IR::IROps::OP_UDIV: {
        const auto* Op = IR.GetOp<IR::IROp_UDiv>(CodeNode);
        MarkDirtyWrapper(Op->OutQuotient);
        MarkDirtyWrapper(Op->OutRemainder);
        break;
      }
      case IR::IROps::OP_CPUID: {
        HasUnexpectedMaterializeOp = true;
        break;
      }
      case IR::IROps::OP_XGETBV: {
        HasUnexpectedMaterializeOp = true;
        const auto* Op = IR.GetOp<IR::IROp_XGetBV>(CodeNode);
        MarkDirtyWrapper(Op->OutEAX);
        MarkDirtyWrapper(Op->OutEDX);
        break;
      }
      case IR::IROps::OP_F64SINCOS: {
        const auto* Op = IR.GetOp<IR::IROp_F64SINCOS>(CodeNode);
        MarkDirtyWrapper(Op->OutSin);
        MarkDirtyWrapper(Op->OutCos);
        break;
      }
      case IR::IROps::OP_F80SINCOS: {
        const auto* Op = IR.GetOp<IR::IROp_F80SINCOS>(CodeNode);
        MarkDirtyWrapper(Op->OutSin);
        MarkDirtyWrapper(Op->OutCos);
        break;
      }
      case IR::IROps::OP_LOADREGISTER: {
        const auto* Op = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
        if (Op->Class == IR::RegClass::GPR && Op->Reg < GuestGPRCount) {
          UsedRegisters.GPRMask |= (1u << Op->Reg);
        } else if ((Op->Class == IR::RegClass::FPR || Op->Class == IR::RegClass::FPRFixed) && Op->Reg < XMMRegisterCount) {
          UsedRegisters.XMMMask |= (1u << Op->Reg);
        }
        break;
      }
      case IR::IROps::OP_STOREREGISTER: {
        MarkDirtyPhysicalRegister(IR::PhysicalRegister(CodeNode));
        break;
      }
      case IR::IROps::OP_LOADPF: UsedRegisters.PF = true; break;
      case IR::IROps::OP_STOREPF:
        UsedRegisters.PF = true;
        DirtyRegisters.PF = true;
        break;
      case IR::IROps::OP_LOADAF: UsedRegisters.AF = true; break;
      case IR::IROps::OP_STOREAF:
        UsedRegisters.AF = true;
        DirtyRegisters.AF = true;
        break;
      case IR::IROps::OP_LOADNZCV:
      case IR::IROps::OP_CONDJUMP:
      case IR::IROps::OP_SELECT:
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_NZCVSELECTINCREMENT:
      case IR::IROps::OP_NZCVSELECTV:
      case IR::IROps::OP_ADC:
      case IR::IROps::OP_SBB:
      case IR::IROps::OP_ADCZERO:
        UsedRegisters.NZCV = true;
        break;
      case IR::IROps::OP_STORENZCV:
      case IR::IROps::OP_CONDADDNZCV:
      case IR::IROps::OP_CONDSUBNZCV:
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_SUBNZCV:
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_ADCZEROWITHFLAGS:
      case IR::IROps::OP_ADCNZCV:
      case IR::IROps::OP_SBBNZCV:
      case IR::IROps::OP_CARRYINVERT:
      case IR::IROps::OP_RMIFNZCV:
      case IR::IROps::OP_SETSMALLNZV:
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_TESTZ:
      case IR::IROps::OP_CMPPAIRZ:
      case IR::IROps::OP_ANDWITHFLAGS:
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS:
      case IR::IROps::OP_FCMP:
      case IR::IROps::OP_AXFLAG:
        UsedRegisters.NZCV = true;
        DirtyRegisters.NZCV = true;
        break;
      case IR::IROps::OP_RDRAND:
        HasUnexpectedMaterializeOp = true;
        UsedRegisters.NZCV = true;
        DirtyRegisters.NZCV = true;
        break;
      case IR::IROps::OP_MEMCPY: {
        HasStringMemOp = true;
        const auto* Op = IR.GetOp<IR::IROp_MemCpy>(CodeNode);
        MarkDirtyWrapper(Op->OutDstAddress);
        MarkDirtyWrapper(Op->OutSrcAddress);
        constexpr uint32_t MemcpyRegs =
          (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_RSI) | (1u << FEXCore::X86State::REG_RDI);
        UsedRegisters.GPRMask |= MemcpyRegs;
        DirtyRegisters.GPRMask |= MemcpyRegs;
        break;
      }
      case IR::IROps::OP_WASMREPMEMCPY32: {
        HasStringMemOp = true;
        const auto* Op = IR.GetOp<IR::IROp_WasmRepMemCpy32>(CodeNode);
        MarkDirtyWrapper(Op->OutDstAddress);
        MarkDirtyWrapper(Op->OutSrcAddress);
        constexpr uint32_t MemcpyRegs =
          (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_RSI) | (1u << FEXCore::X86State::REG_RDI);
        UsedRegisters.GPRMask |= MemcpyRegs;
        DirtyRegisters.GPRMask |= MemcpyRegs;
        break;
      }
      case IR::IROps::OP_MEMSET:
      case IR::IROps::OP_WASMREPMEMSET32: {
        HasStringMemOp = true;
        constexpr uint32_t MemsetRegs = (1u << FEXCore::X86State::REG_RCX) | (1u << FEXCore::X86State::REG_RDI);
        UsedRegisters.GPRMask |= MemsetRegs;
        DirtyRegisters.GPRMask |= MemsetRegs;
        break;
      }
      case IR::IROps::OP_LOADCONTEXT:
      case IR::IROps::OP_STORECONTEXT: {
        const bool IsStore = IROp->Op == IR::IROps::OP_STORECONTEXT;
        const uint32_t Offset = IsStore
          ? IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Offset
          : IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Offset;
        const IR::RegClass CtxClass = IsStore
          ? IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Class
          : IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Class;
        auto ContextAccessBytes = [](IR::OpSize Size) noexcept -> uint64_t {
          switch (Size) {
          case IR::OpSize::i8Bit: return 1;
          case IR::OpSize::i16Bit: return 2;
          case IR::OpSize::i32Bit: return 4;
          case IR::OpSize::i64Bit: return 8;
          case IR::OpSize::i128Bit: return 16;
          case IR::OpSize::i256Bit: return 32;
          default: return 32;
          }
        };
        const uint64_t AccessBytes = ContextAccessBytes(IROp->Size);
        if (ContextAccessOverlapsExtGPR(Offset, AccessBytes)) {
          if (const auto ExtIdx = (CtxClass == IR::RegClass::GPR) ? TryGetExtGPRIndex(Offset, IROp->Size) : std::nullopt) {
            UsedRegisters.ExtGPRMask |= static_cast<uint16_t>(1u << *ExtIdx);
            if (IsStore) {
              DirtyRegisters.ExtGPRMask |= static_cast<uint16_t>(1u << *ExtIdx);
            }
          } else {
            CanCacheExtGPR = false;
          }
        }
        if (ContextAccessOverlapsExtVec(Offset, AccessBytes)) {
          if (const auto ExtIdx = (CtxClass == IR::RegClass::FPR) ? TryGetExtVecIndex(Offset, IROp->Size) : std::nullopt) {
            UsedRegisters.ExtVecMask |= static_cast<uint16_t>(1u << *ExtIdx);
            if (IsStore) {
              DirtyRegisters.ExtVecMask |= static_cast<uint16_t>(1u << *ExtIdx);
            }
          } else {
            CanCacheExtVec = false;
          }
        }
        MarkContextOverlap(Offset, AccessBytes, IsStore);
        break;
      }
      case IR::IROps::OP_LOADCONTEXTPAIR:
      case IR::IROps::OP_STORECONTEXTPAIR: {
        const bool IsStore = IROp->Op == IR::IROps::OP_STORECONTEXTPAIR;
        if (!IsStore) {
          const auto* Op = IR.GetOp<IR::IROp_LoadContextPair>(CodeNode);
          MarkDirtyWrapper(Op->OutValue1);
          MarkDirtyWrapper(Op->OutValue2);
        }
        const uint32_t Offset = IsStore
          ? IR.GetOp<IR::IROp_StoreContextPair>(CodeNode)->Offset
          : IR.GetOp<IR::IROp_LoadContextPair>(CodeNode)->Offset;
        auto ContextPairBytes = [](IR::OpSize Size) noexcept -> uint64_t {
          switch (Size) {
          case IR::OpSize::i8Bit: return 2;
          case IR::OpSize::i16Bit: return 4;
          case IR::OpSize::i32Bit: return 8;
          case IR::OpSize::i64Bit: return 16;
          case IR::OpSize::i128Bit: return 32;
          case IR::OpSize::i256Bit: return 64;
          default: return 32;
          }
        };
        const uint64_t PairBytes = ContextPairBytes(IROp->Size);
        if (ContextAccessOverlapsExtGPR(Offset, PairBytes)) {
          CanCacheExtGPR = false;
        }
        if (ContextAccessOverlapsExtVec(Offset, PairBytes)) {
          CanCacheExtVec = false;
        }
        MarkContextOverlap(Offset, PairBytes, IsStore);
        break;
      }
      case IR::IROps::OP_LOADCONTEXTINDEXED:
      case IR::IROps::OP_STORECONTEXTINDEXED: {
        HasUnexpectedMaterializeOp = true;
        CanCacheExtGPR = false;
        CanCacheExtVec = false;
        const bool IsStore = IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED;
        const uint32_t BaseOffset = IsStore
          ? IR.GetOp<IR::IROp_StoreContextIndexed>(CodeNode)->BaseOffset
          : IR.GetOp<IR::IROp_LoadContextIndexed>(CodeNode)->BaseOffset;
        if (BaseOffset < offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data) + XMMRegisterCount * VectorRegisterBytes) {
          UsedRegisters = GuestRegisterMask::All();
          if (IsStore) {
            DirtyRegisters = GuestRegisterMask::All();
          }
        }
        if (IsStore) {
          WritesCsIdx = true;
        }
        break;
      }
      case IR::IROps::OP_CONTEXTCLEAR:
      case IR::IROps::OP_THUNK:
        HasUnexpectedMaterializeOp = true;
        CanCacheExtGPR = false;
        CanCacheExtVec = false;
        UsedRegisters = GuestRegisterMask::All();
        DirtyRegisters = GuestRegisterMask::All();
        WritesCsIdx = true;
        break;
      case IR::IROps::OP_CALLBACKRETURN:
      case IR::IROps::OP_CYCLECOUNTER:
      case IR::IROps::OP_PROCESSORID:
      case IR::IROps::OP_WASMLOADSEGMENTDESCRIPTOR:
      case IR::IROps::OP_TELEMETRYSETVALUE:
        HasUnexpectedMaterializeOp = true;
        break;
      default: break;
      }
      if (!BlockWroteR11) {
        auto IsR11Reg = [](IR::PhysicalRegister Reg) {
          return Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg == FEXCore::X86State::REG_R11;
        };
        if (IROp->Op == IR::IROps::OP_LOADREGISTER) {
          const auto* Load = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
          if (Load->Class == IR::RegClass::GPR && Load->Reg == FEXCore::X86State::REG_R11) {
            BlockReadsIncomingR11[BlockIdx] = true;
          }
        }
        constexpr uint32_t R11ContextOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_R11]);
        auto ContextOverlapsR11 = [&](uint32_t Offset, uint32_t Bytes) {
          return Offset < R11ContextOffset + sizeof(uint64_t) && R11ContextOffset < Offset + Bytes;
        };
        if (IROp->Op == IR::IROps::OP_LOADCONTEXTINDEXED || IROp->Op == IR::IROps::OP_STORECONTEXTINDEXED ||
            IROp->Op == IR::IROps::OP_CONTEXTCLEAR) {
          BlockReadsIncomingR11[BlockIdx] = true;
        } else if (IROp->Op == IR::IROps::OP_LOADCONTEXT) {
          if (ContextOverlapsR11(IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Offset, ContextAccessBytes(IROp->Size))) {
            BlockReadsIncomingR11[BlockIdx] = true;
          }
        } else if (IROp->Op == IR::IROps::OP_STORECONTEXT) {
          if (ContextOverlapsR11(IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Offset, ContextAccessBytes(IROp->Size))) {
            BlockReadsIncomingR11[BlockIdx] = true;
          }
        } else if (IROp->Op == IR::IROps::OP_LOADCONTEXTPAIR) {
          if (ContextOverlapsR11(IR.GetOp<IR::IROp_LoadContextPair>(CodeNode)->Offset, ContextAccessBytes(IROp->Size) * 2)) {
            BlockReadsIncomingR11[BlockIdx] = true;
          }
        } else if (IROp->Op == IR::IROps::OP_STORECONTEXTPAIR) {
          if (ContextOverlapsR11(IR.GetOp<IR::IROp_StoreContextPair>(CodeNode)->Offset, ContextAccessBytes(IROp->Size) * 2)) {
            BlockReadsIncomingR11[BlockIdx] = true;
          }
        }
        for (uint8_t ArgIdx = 0; ArgIdx < NumArgs; ++ArgIdx) {
          const auto Arg = IROp->Args[ArgIdx];
          if (Arg.IsInvalid()) continue;
          if (Arg.IsImmediate()) {
            if (IsR11Reg(IR::PhysicalRegister(Arg))) {
              BlockReadsIncomingR11[BlockIdx] = true;
            }
          } else {
            const auto* ArgHeader = IR.GetOp<IR::IROp_Header>(Arg);
            if (ArgHeader->Op != IR::IROps::OP_INLINECONSTANT && ArgHeader->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET &&
                IsR11Reg(IR::PhysicalRegister(IR.GetNode(Arg)))) {
              BlockReadsIncomingR11[BlockIdx] = true;
            }
          }
        }
        if (((IR::GetHasDest(IROp->Op) || IROp->Op == IR::IROps::OP_STOREREGISTER) &&
             IsR11Reg(IR::PhysicalRegister(CodeNode))) ||
            IROp->Op == IR::IROps::OP_WASMSYSCALL) {
          BlockWroteR11 = true;
        }
      }
      ConstTracker.Observe(CodeNode, IROp);
      if (IROp->Op == IR::IROps::OP_JUMP || IROp->Op == IR::IROps::OP_CONDJUMP ||
          IROp->Op == IR::IROps::OP_EXITFUNCTION || IROp->Op == IR::IROps::OP_SYSCALL ||
          IROp->Op == IR::IROps::OP_WASMSYSCALL || IROp->Op == IR::IROps::OP_BREAK ||
          IROp->Op == IR::IROps::OP_CPUID || IROp->Op == IR::IROps::OP_CALLBACKRETURN) {
        break;
      }

      if (IROp->Op == IR::IROps::OP_WASMSHA256RNDS2 && !SHA256LocalBase) {
        // Allocate only for functions that use SHA. Spill slots keep their own indices.
        Require(Locals.size() <= std::numeric_limits<uint32_t>::max() - 8, "Wasm64 SHA local index overflows");
        SHA256LocalBase = static_cast<uint32_t>(Locals.size()) + 1;
        Locals.insert(Locals.end(), 8, ValType::I32);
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
    Block.OpFullLen = static_cast<uint32_t>(Scratch.AllOps.size()) - Block.OpStart;
    if (Block.TermNode == nullptr) {
      Block.OpTermLen = Block.OpFullLen;
    }
    BlockDirtyRegisters[BlockIdx] = DirtyRegisters;
    AllDirtyRegisters.GPRMask |= DirtyRegisters.GPRMask;
    AllDirtyRegisters.ExtGPRMask |= DirtyRegisters.ExtGPRMask;
    AllDirtyRegisters.XMMMask |= DirtyRegisters.XMMMask;
    AllDirtyRegisters.ExtVecMask |= DirtyRegisters.ExtVecMask;
    AllDirtyRegisters.NZCV = AllDirtyRegisters.NZCV || DirtyRegisters.NZCV;
    AllDirtyRegisters.PF = AllDirtyRegisters.PF || DirtyRegisters.PF;
    AllDirtyRegisters.AF = AllDirtyRegisters.AF || DirtyRegisters.AF;
  }
  const bool CacheExtGPR = CanCacheExtGPR && ((UsedRegisters.ExtGPRMask | AllDirtyRegisters.ExtGPRMask) != 0);
  if (!CacheExtGPR) {
    UsedRegisters.ExtGPRMask = 0;
    AllDirtyRegisters.ExtGPRMask = 0;
    for (auto& Mask : BlockDirtyRegisters) {
      Mask.ExtGPRMask = 0;
    }
  }
  const bool CacheExtVec = CanCacheExtVec && ((UsedRegisters.ExtVecMask | AllDirtyRegisters.ExtVecMask) != 0);
  if (!CacheExtVec) {
    UsedRegisters.ExtVecMask = 0;
    AllDirtyRegisters.ExtVecMask = 0;
    for (auto& Mask : BlockDirtyRegisters) {
      Mask.ExtVecMask = 0;
    }
  }
  auto BlockFullOps = [&](size_t Bi) -> std::span<const OpPair> {
    return std::span<const OpPair>(Scratch.AllOps).subspan(Blocks[Bi].OpStart, Blocks[Bi].OpFullLen);
  };
  auto BlockTermOps = [&](size_t Bi) -> std::span<const OpPair> {
    return std::span<const OpPair>(Scratch.AllOps).subspan(Blocks[Bi].OpStart, Blocks[Bi].OpTermLen);
  };
  DirtyRegisters = AllDirtyRegisters;
  fextl::vector<bool> RawBackedgeTargets = NeedsLoopBudgetCheck;
  const bool AnyRawInteriorBackedge =
    std::any_of(NeedsLoopBudgetCheck.begin() + 1, NeedsLoopBudgetCheck.end(), [](bool Needed) { return Needed; });
  if (EntryPointTargets.size() <= 4) {
    for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      if (Bi == EntryBlockIndex || !NeedsLoopBudgetCheck[Bi] || !UncondSucc[Bi].has_value()) {
        continue;
      }
      uint32_t Cur = *UncondSucc[Bi];
      bool ReachesKeptCheck = false;
      for (uint32_t Steps = 0; Steps < Blocks.size(); ++Steps) {
        if (Cur == Bi) {
          break;
        }
        if (NeedsLoopBudgetCheck[Cur]) {
          ReachesKeptCheck = true;
          break;
        }
        if (!UncondSucc[Cur].has_value()) {
          break;
        }
        Cur = *UncondSucc[Cur];
      }
      if (ReachesKeptCheck) {
        NeedsLoopBudgetCheck[Bi] = false;
      }
    }
  }
  fextl::vector<fextl::vector<Wasm64::LoweringContext::EntryPointTarget>> BlockReturnTargets(Blocks.size());
  fextl::vector<int32_t> InternalExitTarget(Blocks.size(), -1);
  if (!CheckTF && !WritesCsIdx) {
    fextl::vector<fextl::vector<uint32_t>> NonCallSuccs(Blocks.size());
    fextl::vector<fextl::vector<Wasm64::LoweringContext::EntryPointTarget>> CalleeReturnSites(Blocks.size());
    for (uint32_t BlockIdx = 0; BlockIdx < Blocks.size(); ++BlockIdx) {
      ConstTracker.Reset();
      for (const auto [CodeNode, IROp] : BlockTermOps(BlockIdx)) {
        if (IROp->Op == IR::IROps::OP_JUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
            NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
          }
        } else if (IROp->Op == IR::IROps::OP_CONDJUMP) {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
            NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
          }
          if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
            NonCallSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
          }
        } else if (IROp->Op == IR::IROps::OP_WASMSYSCALL || IROp->Op == IR::IROps::OP_SYSCALL) {
          std::optional<uint32_t> NextBlockIdx;
          if (ConstTracker.LastConstantRIP.has_value()) {
            const uint64_t NextRIP =
              IROp->Op == IR::IROps::OP_WASMSYSCALL ? (*ConstTracker.LastConstantRIP + 2) : *ConstTracker.LastConstantRIP;
            for (const auto& Target : EntryPointTargets) {
              if (Target.GuestRIP == NextRIP) {
                NextBlockIdx = Target.BlockIndex;
                break;
              }
            }
          }
          if (!NextBlockIdx.has_value() && BlockIdx + 1 < Blocks.size() && Blocks[BlockIdx + 1].Header->EntryPoint) {
            NextBlockIdx = BlockIdx + 1;
          }
          if (NextBlockIdx.has_value()) {
            NonCallSuccs[BlockIdx].push_back(*NextBlockIdx);
            Blocks[BlockIdx].TermSyscallNextBlock = static_cast<int32_t>(*NextBlockIdx);
          }
        } else if (IROp->Op == IR::IROps::OP_EXITFUNCTION) {
          const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
          uint64_t ConstRIP = 0;
          const bool HasConstRIP = ConstTracker.Resolve(Exit->NewRIP, ConstRIP);
          Blocks[BlockIdx].TermExitHasConstRIP = HasConstRIP;
          if (HasConstRIP && InternalExitTarget[BlockIdx] < 0) {
            for (const auto& Target : EntryPointTargets) {
              if (Target.GuestRIP == ConstRIP) {
                InternalExitTarget[BlockIdx] = static_cast<int32_t>(Target.BlockIndex);
                break;
              }
            }
          }
          if (Exit->Hint == IR::BranchHint::Call) {
            std::optional<uint32_t> RetBlockIdx;
            if (!Exit->CallReturnBlock.IsInvalid()) {
              if (const int32_t RetTarget = BlockIndexByNode.Find(Exit->CallReturnBlock.ID().Value); RetTarget >= 0) {
                RetBlockIdx = static_cast<uint32_t>(RetTarget);
              }
            }
            if (!RetBlockIdx.has_value() && !Exit->CallReturnAddress.IsInvalid()) {
              uint64_t RetRIP = 0;
              if (ConstTracker.Resolve(Exit->CallReturnAddress, RetRIP)) {
                for (const auto& Target : EntryPointTargets) {
                  if (Target.GuestRIP == RetRIP) {
                    RetBlockIdx = Target.BlockIndex;
                    break;
                  }
                }
              }
            }
            if (RetBlockIdx.has_value()) {
              NonCallSuccs[BlockIdx].push_back(*RetBlockIdx);
              if (HasConstRIP) {
                for (const auto& Target : EntryPointTargets) {
                  if (Target.GuestRIP == ConstRIP) {
                    auto& Sites = CalleeReturnSites[Target.BlockIndex];
                    const bool Exists = std::any_of(Sites.begin(), Sites.end(),
                                                    [Idx = *RetBlockIdx](const auto& S) { return S.BlockIndex == Idx; });
                    if (!Exists) {
                      const uint64_t RetRIP = Blocks[*RetBlockIdx].Header->EntryPoint
                        ? (GuestEntry + Blocks[*RetBlockIdx].Header->GuestEntryOffset)
                        : ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Blocks[*RetBlockIdx].Header->GuestEntryOffset));
                      Sites.push_back({RetRIP, *RetBlockIdx});
                    }
                    break;
                  }
                }
              }
            }
          } else if (HasConstRIP) {
            for (const auto& Target : EntryPointTargets) {
              if (Target.GuestRIP == ConstRIP) {
                NonCallSuccs[BlockIdx].push_back(Target.BlockIndex);
                break;
              }
            }
          }
        }
        ConstTracker.Observe(CodeNode, IROp);
      }
    }
    fextl::vector<uint8_t> Visited(Blocks.size(), 0);
    fextl::vector<uint32_t> Queue;
    for (uint32_t CalleeIdx = 0; CalleeIdx < Blocks.size(); ++CalleeIdx) {
      if (CalleeReturnSites[CalleeIdx].empty()) {
        continue;
      }
      std::fill(Visited.begin(), Visited.end(), 0);
      Queue.clear();
      Visited[CalleeIdx] = 1;
      Queue.push_back(CalleeIdx);
      for (size_t QHead = 0; QHead < Queue.size(); ++QHead) {
        const uint32_t B = Queue[QHead];
        auto& Dest = BlockReturnTargets[B];
        for (const auto& Site : CalleeReturnSites[CalleeIdx]) {
          if (Dest.size() >= 16) {
            break;
          }
          const bool Exists = std::any_of(Dest.begin(), Dest.end(),
                                          [Idx = Site.BlockIndex](const auto& S) { return S.BlockIndex == Idx; });
          if (!Exists) {
            Dest.push_back(Site);
          }
        }
        for (const uint32_t Succ : NonCallSuccs[B]) {
          if (!Visited[Succ]) {
            Visited[Succ] = 1;
            Queue.push_back(Succ);
          }
        }
      }
    }
  }

  fextl::vector<GuestRegisterMask> ReachDirtyRegisters(Blocks.size(), DirtyRegisters);
  fextl::vector<bool> BlockInLoop(Blocks.size(), true);
  bool DisableMegaSccMru = false;
  if (!CheckTF && !WritesCsIdx) {
    fextl::vector<fextl::vector<uint32_t>> ForwardSuccs(Blocks.size());
    for (uint32_t BlockIdx = 0; BlockIdx < Blocks.size(); ++BlockIdx) {
      ReachDirtyRegisters[BlockIdx] = BlockDirtyRegisters[BlockIdx];
      const auto& B = Blocks[BlockIdx];
      switch (B.TermOp) {
      case IR::IROps::OP_JUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_Jump>(B.TermNode);
        if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
          ForwardSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
        }
        break;
      }
      case IR::IROps::OP_CONDJUMP: {
        const auto* Jump = IR.GetOp<IR::IROp_CondJump>(B.TermNode);
        if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
          ForwardSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
        }
        if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
          ForwardSuccs[BlockIdx].push_back(static_cast<uint32_t>(Target));
        }
        break;
      }
      case IR::IROps::OP_SYSCALL:
      case IR::IROps::OP_WASMSYSCALL: {
        if (B.TermSyscallNextBlock >= 0) {
          ForwardSuccs[BlockIdx].push_back(static_cast<uint32_t>(B.TermSyscallNextBlock));
        }
        break;
      }
      case IR::IROps::OP_EXITFUNCTION: {
        const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(B.TermNode);
        if (InternalExitTarget[BlockIdx] >= 0) {
          ForwardSuccs[BlockIdx].push_back(static_cast<uint32_t>(InternalExitTarget[BlockIdx]));
        } else if (Exit->Hint == IR::BranchHint::Return) {
          for (const auto& Site : BlockReturnTargets[BlockIdx]) {
            ForwardSuccs[BlockIdx].push_back(Site.BlockIndex);
          }
          if (!B.TermExitHasConstRIP && BlockReturnTargets[BlockIdx].empty() && EntryPointTargets.size() <= 8) {
            for (const auto& Target : EntryPointTargets) {
              ForwardSuccs[BlockIdx].push_back(Target.BlockIndex);
            }
          }
        } else if (!B.TermExitHasConstRIP &&
                   (EntryPointTargets.size() <= 4 ||
                    (Exit->Hint == IR::BranchHint::None && EntryPointTargets.size() <= 64))) {
          for (const auto& Target : EntryPointTargets) {
            ForwardSuccs[BlockIdx].push_back(Target.BlockIndex);
          }
        }
        break;
      }
      default:
        break;
      }
    }
    bool Changed = true;
    while (Changed) {
      Changed = false;
      for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
        const auto& Src = ReachDirtyRegisters[Bi];
        for (const uint32_t Succ : ForwardSuccs[Bi]) {
          auto& Dst = ReachDirtyRegisters[Succ];
          const uint32_t OldGPR = Dst.GPRMask;
          const uint16_t OldExtGPR = Dst.ExtGPRMask;
          const uint32_t OldXMM = Dst.XMMMask;
          const uint16_t OldExtVec = Dst.ExtVecMask;
          const bool OldNZCV = Dst.NZCV;
          const bool OldPF = Dst.PF;
          const bool OldAF = Dst.AF;
          Dst.GPRMask |= Src.GPRMask;
          Dst.ExtGPRMask |= Src.ExtGPRMask;
          Dst.XMMMask |= Src.XMMMask;
          Dst.ExtVecMask |= Src.ExtVecMask;
          Dst.NZCV = Dst.NZCV || Src.NZCV;
          Dst.PF = Dst.PF || Src.PF;
          Dst.AF = Dst.AF || Src.AF;
          if (Dst.GPRMask != OldGPR || Dst.ExtGPRMask != OldExtGPR || Dst.XMMMask != OldXMM ||
              Dst.ExtVecMask != OldExtVec || Dst.NZCV != OldNZCV || Dst.PF != OldPF || Dst.AF != OldAF) {
            Changed = true;
          }
        }
      }
    }
    if (Blocks.size() >= 16 && GuestMemOpCount >= 32) {
      const uint32_t N = static_cast<uint32_t>(Blocks.size());
      fextl::vector<fextl::vector<uint32_t>> RevSuccs(N);
      for (uint32_t U = 0; U < N; ++U) {
        for (uint32_t V : ForwardSuccs[U]) {
          RevSuccs[V].push_back(U);
        }
      }
      fextl::vector<uint8_t> Visited(N, 0);
      fextl::vector<uint32_t> Order;
      Order.reserve(N);
      fextl::vector<std::pair<uint32_t, uint32_t>> Stack;
      for (uint32_t Start = 0; Start < N; ++Start) {
        if (Visited[Start]) {
          continue;
        }
        Visited[Start] = 1;
        Stack.emplace_back(Start, 0u);
        while (!Stack.empty()) {
          auto& [U, NextIdx] = Stack.back();
          if (NextIdx < ForwardSuccs[U].size()) {
            const uint32_t V = ForwardSuccs[U][NextIdx++];
            if (!Visited[V]) {
              Visited[V] = 1;
              Stack.emplace_back(V, 0u);
            }
          } else {
            Order.push_back(U);
            Stack.pop_back();
          }
        }
      }
      fextl::vector<int32_t> Comp(N, -1);
      fextl::vector<uint32_t> CompSize;
      fextl::vector<uint32_t> Work;
      for (auto It = Order.rbegin(); It != Order.rend(); ++It) {
        const uint32_t Start = *It;
        if (Comp[Start] >= 0) {
          continue;
        }
        const int32_t Cid = static_cast<int32_t>(CompSize.size());
        uint32_t Size = 0;
        Comp[Start] = Cid;
        Work.push_back(Start);
        while (!Work.empty()) {
          const uint32_t U = Work.back();
          Work.pop_back();
          ++Size;
          for (uint32_t V : RevSuccs[U]) {
            if (Comp[V] < 0) {
              Comp[V] = Cid;
              Work.push_back(V);
            }
          }
        }
        CompSize.push_back(Size);
      }
      uint32_t LoopBlockCount = 0;
      uint32_t LoopMemOpCount = 0;
      for (uint32_t Bi = 0; Bi < N; ++Bi) {
        const bool SelfEdge =
          Blocks[Bi].SelfLoopBranch != nullptr ||
          std::find(ForwardSuccs[Bi].begin(), ForwardSuccs[Bi].end(), Bi) != ForwardSuccs[Bi].end();
        const bool InLoop = (CompSize[Comp[Bi]] > 1) || SelfEdge;
        BlockInLoop[Bi] = InLoop;
        if (InLoop) {
          ++LoopBlockCount;
          LoopMemOpCount += BlockMemOpCount[Bi];
        }
      }
      DisableMegaSccMru = (LoopBlockCount >= 48 && LoopMemOpCount >= 120);
    }
  }

  uint32_t ExternalExitFunctionCount = 0;
  bool AllExternalSameConst = true;
  std::optional<uint64_t> SharedConstExitRIP;
  auto IsInternalEntryRIP = [&](uint64_t RIP) noexcept -> bool {
    return std::any_of(EntryPointTargets.begin(), EntryPointTargets.end(),
                       [RIP](const auto& Target) { return Target.GuestRIP == RIP; });
  };
  for (const auto& OptRIP : ExitConstRIPs) {
    if (!CheckTF && !WritesCsIdx && OptRIP.has_value() && IsInternalEntryRIP(*OptRIP)) {
      continue;
    }
    ++ExternalExitFunctionCount;
    if (OptRIP.has_value()) {
      if (!SharedConstExitRIP.has_value()) {
        SharedConstExitRIP = *OptRIP;
      } else if (*SharedConstExitRIP != *OptRIP) {
        AllExternalSameConst = false;
      }
    } else {
      AllExternalSameConst = false;
    }
  }
  if (!AllExternalSameConst) {
    SharedConstExitRIP.reset();
  }
  WasmImportTracker ImportTracker;
  ImportTracker.IdentityMode = SystemImports.DirectFunctionBaseIndex.has_value();
  WasmFastMemTracker FastMem;
  CodeEmitter::FunctionEmitter Function {{CodeEmitter::ValType::I64}, std::move(Locals),
                                         CodeEmitter::FunctionEmitter::LocalLayout::FirstUse};

  // These operations have no exit edge and cannot observe the active RIP.
  const auto IsRegisterOnlyOp = [](IR::IROps Op) noexcept -> bool {
    switch (Op) {
    case IR::IROps::OP_CONSTANT:
    case IR::IROps::OP_INLINECONSTANT:
    case IR::IROps::OP_INLINEENTRYPOINTOFFSET:
    case IR::IROps::OP_ENTRYPOINTOFFSET:
    case IR::IROps::OP_ADD:
    case IR::IROps::OP_SUB:
    case IR::IROps::OP_ADDWITHFLAGS:
    case IR::IROps::OP_SUBWITHFLAGS:
    case IR::IROps::OP_ADDNZCV:
    case IR::IROps::OP_SUBNZCV:
    case IR::IROps::OP_ADDSHIFT:
    case IR::IROps::OP_SUBSHIFT:
    case IR::IROps::OP_AND:
    case IR::IROps::OP_OR:
    case IR::IROps::OP_XOR:
    case IR::IROps::OP_ANDN:
    case IR::IROps::OP_ANDWITHFLAGS:
    case IR::IROps::OP_TESTNZ:
    case IR::IROps::OP_TESTZ:
    case IR::IROps::OP_LSHL:
    case IR::IROps::OP_LSHR:
    case IR::IROps::OP_ASHR:
    case IR::IROps::OP_ROR:
    case IR::IROps::OP_NEG:
    case IR::IROps::OP_NOT:
    case IR::IROps::OP_MUL:
    case IR::IROps::OP_UMUL:
    case IR::IROps::OP_WASMMADD:
    case IR::IROps::OP_WASMADDRSCALEADD:
    case IR::IROps::OP_WASMBITFIELDANDSHIFT:
    case IR::IROps::OP_WASMROTXOR:
    case IR::IROps::OP_WASMXORMUL:
    case IR::IROps::OP_WASMMASKALU:
    case IR::IROps::OP_WASMSHIFTALU:
    case IR::IROps::OP_WASMBITSELECT:
    case IR::IROps::OP_WASMEXTENDALU:
    case IR::IROps::OP_WASMMINMAX:
    case IR::IROps::OP_WASMABS:
    case IR::IROps::OP_WASMTHREEWAYCMP:
    case IR::IROps::OP_BFE:
    case IR::IROps::OP_SBFE:
    case IR::IROps::OP_BFI:
    case IR::IROps::OP_SELECT:
    case IR::IROps::OP_NZCVSELECT:
    case IR::IROps::OP_LOADREGISTER:
    case IR::IROps::OP_STOREREGISTER:
    case IR::IROps::OP_LOADPF:
    case IR::IROps::OP_STOREPF:
    case IR::IROps::OP_LOADAF:
    case IR::IROps::OP_STOREAF:
    case IR::IROps::OP_LOADNZCV:
    case IR::IROps::OP_STORENZCV:
    case IR::IROps::OP_ADC:
    case IR::IROps::OP_SBB:
    case IR::IROps::OP_ADCZERO:
    case IR::IROps::OP_ADCWITHFLAGS:
    case IR::IROps::OP_SBBWITHFLAGS:
    case IR::IROps::OP_ADCZEROWITHFLAGS:
    case IR::IROps::OP_ADCNZCV:
    case IR::IROps::OP_SBBNZCV:
    case IR::IROps::OP_SHIFTFLAGS:
    case IR::IROps::OP_ROTATEFLAGS:
    case IR::IROps::OP_RMWHANDLE:
      return true;
    default:
      return false;
    }
  };

  // Prune dead prologue loads for single-entry functions: any register or flag
  // unconditionally defined in the entry block before any read and before any
  // instruction that can fault, branch, or access memory/context does not need
  // to be loaded from Frame->State at block entry.
  GuestRegisterMask RestoreRegisters = UsedRegisters;
  if (GuestEntries.size() == 1) {
    GuestRegisterMask SeenRead {0u, false, false, false, 0u};
    GuestRegisterMask DefBeforeUse {0u, false, false, false, 0u};
    auto MarkDefIfUnread = [&](IR::PhysicalRegister Reg) {
      if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < GuestGPRCount) {
        const uint32_t Bit = 1u << Reg.Reg;
        if ((SeenRead.GPRMask & Bit) == 0) {
          DefBeforeUse.GPRMask |= Bit;
        }
      } else if (Reg.AsRegClass() == IR::RegClass::FPRFixed && Reg.Reg < XMMRegisterCount) {
        const uint32_t Bit = 1u << Reg.Reg;
        if ((SeenRead.XMMMask & Bit) == 0) {
          DefBeforeUse.XMMMask |= Bit;
        }
      }
    };
    for (auto [CodeNode, IROp] : IR.GetCode(Blocks[EntryBlockIndex].Node)) {
      std::optional<uint32_t> ExtLoadIdx;
      std::optional<uint32_t> ExtStoreIdx;
      std::optional<uint32_t> ExtVecLoadIdx;
      std::optional<uint32_t> ExtVecStoreIdx;
      if (IROp->Op == IR::IROps::OP_LOADCONTEXT) {
        const auto* Load = IR.GetOp<IR::IROp_LoadContext>(CodeNode);
        if (CacheExtGPR && Load->Class == IR::RegClass::GPR) {
          ExtLoadIdx = TryGetExtGPRIndex(Load->Offset, IROp->Size);
        } else if (CacheExtVec && Load->Class == IR::RegClass::FPR) {
          ExtVecLoadIdx = TryGetExtVecIndex(Load->Offset, IROp->Size);
        }
      } else if (IROp->Op == IR::IROps::OP_STORECONTEXT) {
        const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
        if (CacheExtGPR && Store->Class == IR::RegClass::GPR) {
          ExtStoreIdx = TryGetExtGPRIndex(Store->Offset, IROp->Size);
        } else if (CacheExtVec && Store->Class == IR::RegClass::FPR) {
          ExtVecStoreIdx = TryGetExtVecIndex(Store->Offset, IROp->Size);
        }
      }
      if (!IsRegisterOnlyOp(IROp->Op) && !ExtLoadIdx.has_value() && !ExtStoreIdx.has_value() &&
          !ExtVecLoadIdx.has_value() && !ExtVecStoreIdx.has_value()) {
        break;
      }
      // First mark all inputs read by this op.
      const uint8_t NumArgs = IR::GetRAArgs(IROp->Op);
      for (uint8_t ArgIdx = 0; ArgIdx < NumArgs; ++ArgIdx) {
        const auto Arg = IROp->Args[ArgIdx];
        if (Arg.IsInvalid()) continue;
        if (Arg.IsImmediate()) {
          MarkPhysicalRegisterInto(SeenRead, IR::PhysicalRegister(Arg));
        } else {
          const auto* ArgHeader = IR.GetOp<IR::IROp_Header>(Arg);
          if (ArgHeader->Op != IR::IROps::OP_INLINECONSTANT && ArgHeader->Op != IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
            MarkPhysicalRegisterInto(SeenRead, IR::PhysicalRegister(IR.GetNode(Arg)));
          }
        }
      }
      if (ExtLoadIdx.has_value()) {
        SeenRead.ExtGPRMask |= static_cast<uint16_t>(1u << *ExtLoadIdx);
      }
      if (ExtVecLoadIdx.has_value()) {
        SeenRead.ExtVecMask |= static_cast<uint16_t>(1u << *ExtVecLoadIdx);
      }
      switch (IROp->Op) {
      case IR::IROps::OP_LOADREGISTER: {
        const auto* Op = IR.GetOp<IR::IROp_LoadRegister>(CodeNode);
        if (Op->Class == IR::RegClass::GPR && Op->Reg < GuestGPRCount) {
          SeenRead.GPRMask |= (1u << Op->Reg);
        } else if ((Op->Class == IR::RegClass::FPR || Op->Class == IR::RegClass::FPRFixed) && Op->Reg < XMMRegisterCount) {
          SeenRead.XMMMask |= (1u << Op->Reg);
        }
        break;
      }
      case IR::IROps::OP_LOADPF: SeenRead.PF = true; break;
      case IR::IROps::OP_LOADAF: SeenRead.AF = true; break;
      case IR::IROps::OP_LOADNZCV:
      case IR::IROps::OP_SELECT:
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_ADC:
      case IR::IROps::OP_SBB:
      case IR::IROps::OP_ADCZERO:
      case IR::IROps::OP_ADCWITHFLAGS:
      case IR::IROps::OP_SBBWITHFLAGS:
      case IR::IROps::OP_ADCZEROWITHFLAGS:
      case IR::IROps::OP_ADCNZCV:
      case IR::IROps::OP_SBBNZCV:
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS:
        SeenRead.NZCV = true;
        break;
      default: break;
      }
      // Then mark unconditional definitions that have not yet been read.
      if (IR::GetHasDest(IROp->Op) || IROp->Op == IR::IROps::OP_STOREREGISTER) {
        MarkDefIfUnread(IR::PhysicalRegister(CodeNode));
      }
      if (ExtStoreIdx.has_value()) {
        const uint16_t Bit = static_cast<uint16_t>(1u << *ExtStoreIdx);
        if ((SeenRead.ExtGPRMask & Bit) == 0) {
          DefBeforeUse.ExtGPRMask |= Bit;
        }
      }
      if (ExtVecStoreIdx.has_value()) {
        const uint16_t Bit = static_cast<uint16_t>(1u << *ExtVecStoreIdx);
        if ((SeenRead.ExtVecMask & Bit) == 0) {
          DefBeforeUse.ExtVecMask |= Bit;
        }
      }
      switch (IROp->Op) {
      case IR::IROps::OP_STOREPF:
        if (!SeenRead.PF) DefBeforeUse.PF = true;
        break;
      case IR::IROps::OP_STOREAF:
        if (!SeenRead.AF) DefBeforeUse.AF = true;
        break;
      case IR::IROps::OP_STORENZCV:
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_SUBNZCV:
      case IR::IROps::OP_ANDWITHFLAGS:
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_TESTZ:
        if (!SeenRead.NZCV) DefBeforeUse.NZCV = true;
        break;
      default: break;
      }
    }
    RestoreRegisters.GPRMask &= ~DefBeforeUse.GPRMask;
    RestoreRegisters.ExtGPRMask &= ~DefBeforeUse.ExtGPRMask;
    RestoreRegisters.XMMMask &= ~DefBeforeUse.XMMMask;
    RestoreRegisters.ExtVecMask &= ~DefBeforeUse.ExtVecMask;
    if (DefBeforeUse.PF) RestoreRegisters.PF = false;
    if (DefBeforeUse.AF) RestoreRegisters.AF = false;
    if (DefBeforeUse.NZCV) RestoreRegisters.NZCV = false;
  }

  const bool HasInternalLoop =
    std::any_of(NeedsLoopBudgetCheck.begin(), NeedsLoopBudgetCheck.end(), [](bool Needed) { return Needed; });
  const bool HasLocalBudget =
    HasInternalLoop && !HasStringMemOp && (EntryPointTargets.size() <= 64 || (HasInlineableSyscall && EntryPointTargets.size() <= 96));

  auto EmitPrologueBudgetYield = [&]() {
    constexpr uint32_t RIPOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
    if (GuestEntries.size() == 1) {
      Function.LocalGet(WasmStateParameter);
      Function.I64Const(std::bit_cast<int64_t>(GuestEntry));
      Require(Function.I64Store(RIPOffset, 3), "Wasm64 prologue could not store dispatch-budget guest RIP");
    }
    Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
    Function.Return();
  };
  auto EmitPrologueWriterPoll = [&](uint32_t BudgetValLocal) {
    if (SystemImports.OmitDirectModuleEpochCheck) {
      Function.LocalGet(BudgetValLocal);
      Function.I64Eqz();
      Function.IfUnlikely();
        EmitPrologueBudgetYield();
      Function.End();
      return;
    }
    // Poll Budget == 0 and WriterStatePtr together once every 256 block entries.
    // Budget == 0 implies (Budget & 255) == 0, so the common 255/256 path skips both checks.
    Function.LocalGet(BudgetValLocal);
    Function.I64Const(255);
    Function.I64And();
    Function.I64Eqz();
    Function.IfUnlikely();
      Function.LocalGet(BudgetValLocal);
      Function.I64Eqz();
      Function.IfUnlikely();
        EmitPrologueBudgetYield();
      Function.End();

      constexpr uint32_t WriterStatePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ExitFunctionLinker);
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(WriterStatePtrOffset), "Wasm64 prologue could not load WriterStatePtr");
      Function.LocalTee(WasmScratchLocal1);
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
        Function.LocalGet(WasmScratchLocal1);
        Require(Function.I32Load(0), "Wasm64 prologue could not load WriterState");
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      Function.End();
    Function.End();
  };

  auto EmitPrologueWriterPollI32 = [&](uint32_t BudgetValLocal) {
    if (SystemImports.OmitDirectModuleEpochCheck) {
      Function.LocalGet(BudgetValLocal);
      Function.I32Eqz();
      Function.IfUnlikely();
        EmitPrologueBudgetYield();
      Function.End();
      return;
    }
    Function.LocalGet(BudgetValLocal);
    Function.I32Const(255);
    Function.I32And();
    Function.I32Eqz();
    Function.IfUnlikely();
      Function.LocalGet(BudgetValLocal);
      Function.I32Eqz();
      Function.IfUnlikely();
        EmitPrologueBudgetYield();
      Function.End();

      constexpr uint32_t WriterStatePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ExitFunctionLinker);
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(WriterStatePtrOffset), "Wasm64 prologue could not load WriterStatePtr");
      Function.LocalTee(WasmScratchLocal1);
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
        Function.LocalGet(WasmScratchLocal1);
        Require(Function.I32Load(0), "Wasm64 prologue could not load WriterState");
        Function.IfUnlikely();
          EmitPrologueBudgetYield();
        Function.End();
      Function.End();
    Function.End();
  };

  if (HasLocalBudget) {
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(BudgetOffset), "Wasm64 prologue could not load cooperative dispatch budget");
    if (!(GuestEntries.size() == 1 && NeedsLoopBudgetCheck[EntryBlockIndex])) {
      Function.LocalSet(WasmBudgetLocal);
      EmitPrologueWriterPoll(WasmBudgetLocal);
      Function.LocalGet(WasmBudgetLocal);
      Function.I64Const(1);
      Function.I64Sub();
      Function.LocalSet(WasmBudgetLocal);
    } else {
      Function.LocalSet(WasmBudgetLocal);
    }
  } else if (!(GuestEntries.size() == 1 && NeedsLoopBudgetCheck[EntryBlockIndex])) {
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load(BudgetOffset), "Wasm64 prologue could not load cooperative dispatch budget");
    Function.LocalSet(WasmNZCVLocal);
    EmitPrologueWriterPollI32(WasmNZCVLocal);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(1);
    Function.I32Sub();
    Require(Function.I32Store(BudgetOffset), "Wasm64 prologue could not decrement cooperative dispatch budget");
  }

  const bool HasHoistedPageCache =
    !SystemImports.DirectFlatGuestMemory &&
    GuestAddressSize == IR::OpSize::i64Bit && HasPotentialGuestMem &&
    (SystemImports.MemoryLoad.has_value() || SystemImports.MemoryStore.has_value() ||
     SystemImports.MemoryAtomic.has_value());
  const bool HasX86Rsp = (UsedRegisters.GPRMask & (1u << FEXCore::X86State::REG_RSP)) != 0;
  const bool HasX86Rbp = (UsedRegisters.GPRMask & (1u << FEXCore::X86State::REG_RBP)) != 0;
  const bool HasX86StackPage =
    HasHoistedPageCache &&
    (HasX86Rsp || HasX86Rbp) &&
    EntryBlockHasStackPageOp &&
    StackPageOpCount >= 2;
  const bool HasX86RbpOnlyStackPage = HasX86StackPage && !HasX86Rsp;
  const bool HasArm64StackPage =
    !HasX86StackPage && HasHoistedPageCache && CacheExtGPR &&
    (UsedRegisters.ExtGPRMask & (1u << 15)) != 0 &&
    EntryBlockHasArm64StackPageOp &&
    Arm64StackPageOpCount >= 2;
  const bool HasHoistedStackPage = HasX86StackPage || HasArm64StackPage;
  const uint32_t StackBaseLocal =
    HasArm64StackPage ? (WasmExtGPRLocalBase + 15u)
    : HasX86RbpOnlyStackPage ? (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RBP)
                             : (WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP);
  if (HasX86StackPage) {
    RestoreRegisters.GPRMask |= (1u << (HasX86RbpOnlyStackPage ? FEXCore::X86State::REG_RBP : FEXCore::X86State::REG_RSP));
  } else if (HasArm64StackPage) {
    RestoreRegisters.ExtGPRMask |= (1u << 15);
  }
  EmitRestoreGuestRegisters(Function, RestoreRegisters);
  if (HasHoistedPageCache) {
    constexpr uint32_t PageCachePtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopEnterEC);
    constexpr uint32_t SeqReadTagOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.DispatcherLoopTopEnterECFillSRA);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(PageCachePtrOffset), "Wasm64 prologue could not load PageCache pointer");
    Function.LocalSet(WasmPageCacheLocal);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(SeqReadTagOffset), "Wasm64 prologue could not load MemorySeqReadTag");
    Function.LocalSet(WasmMemorySeqReadTagLocal);
  }
  if (HasHoistedStackPage) {
    constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
    constexpr uint32_t Scale = 5;
    constexpr uint32_t Unit = 1u << Scale;
    static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
    constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);
    Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
    Function.LocalSet(WasmStackGuestPageLocal);
    Function.Block();
    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Eqz();
    Require(Function.BrIf(0), "Wasm64 prologue could not branch on null PageCache for stack page");
    Function.LocalGet(StackBaseLocal);
    Function.I64Const(std::bit_cast<int64_t>(~WasmMemoryPageMask));
    Function.I64And();
    Function.LocalTee(WasmScratchLocal0);
    Function.I64Const(WasmMemoryPageShift - Scale);
    Function.I64ShrU();
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
    Function.I64ShrU();
    Function.I64Xor();
    Function.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
    Function.I64And();
    Function.LocalGet(WasmPageCacheLocal);
    Function.I64Add();
    Function.LocalTee(WasmScratchLocal1);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)),
            "Wasm64 prologue could not load stack page cache Perms");
    Function.I64Const(std::bit_cast<int64_t>(EpochMask | WasmGuestAddressSpace::Read | WasmGuestAddressSpace::Write));
    Function.I64And();
    Function.LocalGet(WasmMemorySeqReadTagLocal);
    Function.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Write));
    Function.I64Or();
    Function.I64Ne();
    Require(Function.BrIf(0), "Wasm64 prologue could not branch on stack page perms");
    Function.LocalGet(WasmScratchLocal1);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage)),
            "Wasm64 prologue could not load stack page GuestPage");
    Function.LocalGet(WasmScratchLocal0);
    Function.I64Ne();
    Require(Function.BrIf(0), "Wasm64 prologue could not branch on stack page GuestPage");
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalSet(WasmStackGuestPageLocal);
    Function.LocalGet(WasmScratchLocal1);
    Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta)),
            "Wasm64 prologue could not load stack page HostDelta");
    Function.LocalSet(WasmStackHostDeltaLocal);
    Function.End();
  }
  const bool HasMruPageCache = HasHoistedPageCache && HasInternalLoop && !HasInlineableSyscall && !DisableMegaSccMru;
  auto ResolveRegBaseIn = [&](const std::array<uint32_t, 64>& RegBaseLocals, IR::OrderedNodeWrapper W) noexcept -> uint32_t {
    if (W.IsInvalid()) {
      return UINT32_MAX;
    }
    if (!W.IsImmediate()) {
      const auto* H = IR.GetOp<IR::IROp_Header>(W);
      if (H->Op == IR::IROps::OP_INLINECONSTANT || H->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
        return UINT32_MAX;
      }
    }
    const IR::PhysicalRegister Reg = W.IsImmediate() ? IR::PhysicalRegister(W) : IR::PhysicalRegister(IR.GetNode(W));
    if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Reg)) {
      if (*Slot < RegBaseLocals.size() && RegBaseLocals[*Slot] != UINT32_MAX) {
        return RegBaseLocals[*Slot];
      }
      return LocalForRegister(Reg);
    }
    return UINT32_MAX;
  };
  auto UpdateRegBaseLocal = [&](std::array<uint32_t, 64>& RegBaseLocals, IR::Ref Node, const IR::IROp_Header* Op) {
    switch (Op->Op) {
    case IR::IROps::OP_LOADCONTEXT: {
      const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
      const IR::PhysicalRegister Dest(Node);
      if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
        uint32_t Mapped = UINT32_MAX;
        if (CacheExtGPR && Load->Class == IR::RegClass::GPR) {
          if (const auto ExtIdx = TryGetExtGPRIndex(Load->Offset, Op->Size)) {
            Mapped = WasmExtGPRLocalBase + *ExtIdx;
          }
        }
        RegBaseLocals[*Slot] = Mapped;
      }
      break;
    }
    case IR::IROps::OP_STOREREGISTER: {
      const auto* Store = IR.GetOp<IR::IROp_StoreRegister>(Node);
      const IR::PhysicalRegister Dest(Node);
      if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
        RegBaseLocals[*Slot] = ResolveRegBaseIn(RegBaseLocals, Store->Value);
      }
      break;
    }
    case IR::IROps::OP_COPY: {
      const auto* Copy = IR.GetOp<IR::IROp_Copy>(Node);
      const IR::PhysicalRegister Dest(Node);
      if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
        RegBaseLocals[*Slot] = ResolveRegBaseIn(RegBaseLocals, Copy->Source);
      }
      break;
    }
    case IR::IROps::OP_ADD:
    case IR::IROps::OP_SUB:
    case IR::IROps::OP_ADDSHIFT:
    case IR::IROps::OP_WASMADDRSCALEADD: {
      const IR::PhysicalRegister Dest(Node);
      if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
        uint32_t Mapped = UINT32_MAX;
        if (Op->Size == IR::OpSize::i64Bit) {
          const IR::OrderedNodeWrapper Src1 =
            Op->Op == IR::IROps::OP_ADD ? IR.GetOp<IR::IROp_Add>(Node)->Src1 :
            Op->Op == IR::IROps::OP_SUB ? IR.GetOp<IR::IROp_Sub>(Node)->Src1 :
            Op->Op == IR::IROps::OP_ADDSHIFT ? IR.GetOp<IR::IROp_AddShift>(Node)->Src1 :
                                               IR.GetOp<IR::IROp_WasmAddrScaleAdd>(Node)->Base;
          Mapped = ResolveRegBaseIn(RegBaseLocals, Src1);
          if (Mapped == UINT32_MAX && Op->Op == IR::IROps::OP_ADD) {
            Mapped = ResolveRegBaseIn(RegBaseLocals, IR.GetOp<IR::IROp_Add>(Node)->Src2);
          }
        }
        RegBaseLocals[*Slot] = Mapped;
      }
      break;
    }
    default:
      if (IR::GetHasDest(Op->Op)) {
        const IR::PhysicalRegister Dest(Node);
        if (const auto Slot = Wasm64::LoweringContext::SlotIndexForReg(Dest)) {
          RegBaseLocals[*Slot] = UINT32_MAX;
        }
      }
      break;
    }
  };
  auto AnalyzeBlockMruHints = [&](uint32_t Bi,
                                  std::array<uint32_t, 8>& StoreBaseLocals, uint32_t& StoreBaseCount,
                                  std::array<uint32_t, 8>& WriteSlot1Locals, uint32_t& WriteSlot1Count) {
    StoreBaseCount = 0;
    WriteSlot1Count = 0;
    std::array<uint32_t, 64> TmpRegBase {};
    TmpRegBase.fill(UINT32_MAX);
    auto RecordStoreBase = [&](IR::OrderedNodeWrapper Addr) noexcept {
      const uint32_t BaseLocal = ResolveRegBaseIn(TmpRegBase, Addr);
      if (BaseLocal == UINT32_MAX || (HasHoistedStackPage && BaseLocal == StackBaseLocal)) {
        return;
      }
      for (uint32_t I = 0; I < StoreBaseCount; ++I) {
        if (StoreBaseLocals[I] == BaseLocal) {
          return;
        }
      }
      if (StoreBaseCount < StoreBaseLocals.size()) {
        StoreBaseLocals[StoreBaseCount++] = BaseLocal;
        if ((StoreBaseCount & 1u) == 0u && WriteSlot1Count < WriteSlot1Locals.size()) {
          WriteSlot1Locals[WriteSlot1Count++] = BaseLocal;
        }
      }
    };
    for (const auto [Node, Op] : BlockFullOps(Bi)) {
      if (Op->Op == IR::IROps::OP_STOREMEM) {
        RecordStoreBase(IR.GetOp<IR::IROp_StoreMem>(Node)->Addr);
      } else if (Op->Op == IR::IROps::OP_STOREMEMTSO) {
        RecordStoreBase(IR.GetOp<IR::IROp_StoreMemTSO>(Node)->Addr);
      } else {
        UpdateRegBaseLocal(TmpRegBase, Node, Op);
      }
    }
  };
  bool HasDualWriteMru = false;
  bool HasMultiPageBucketMru = false;
  if (HasMruPageCache) {
    Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
    Function.LocalSet(WasmMruReadPageLocal);
    Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
    Function.LocalSet(WasmMruRead2PageLocal);
    Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
    Function.LocalSet(WasmMruWritePageLocal);
    // Enable 4-bucket static-page MRU for loops with non-temporal vector stores
    // (e.g. glibc __memcpy_sse2_unaligned_erms 4-stream +0x0/+0x1000/+0x2000/+0x3000 loop).
    for (uint32_t Bi = 0; Bi < Blocks.size() && !HasMultiPageBucketMru; ++Bi) {
      if (!BlockInLoop[Bi]) {
        continue;
      }
      for (auto [Node, Op] : IR.GetCode(Blocks[Bi].Node)) {
        if (Op->Op == IR::IROps::OP_VSTORENONTEMPORAL || Op->Op == IR::IROps::OP_VSTORENONTEMPORALPAIR) {
          HasMultiPageBucketMru = true;
          break;
        }
      }
    }
    if (HasMultiPageBucketMru) {
      for (uint32_t Local : {WasmMruWrite2PageLocal, WasmMruWrite3PageLocal, WasmMruWrite4PageLocal,
                             WasmMruRead3PageLocal, WasmMruRead4PageLocal}) {
        Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
        Function.LocalSet(Local);
      }
    } else {
      std::array<uint32_t, 8> TmpStoreBase {};
      std::array<uint32_t, 8> TmpSlot1 {};
      uint32_t TmpStoreCount = 0;
      uint32_t TmpSlot1Count = 0;
      for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
        if (!BlockInLoop[Bi]) {
          continue;
        }
        AnalyzeBlockMruHints(Bi, TmpStoreBase, TmpStoreCount, TmpSlot1, TmpSlot1Count);
        if (TmpStoreCount >= 2) {
          HasDualWriteMru = true;
          break;
        }
      }
      if (HasDualWriteMru) {
        Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
        Function.LocalSet(WasmMruWrite2PageLocal);
      }
    }
  }
  const bool HasHoistedDefaultMxcsr = !SystemImports.NativeFloatMath && HasSSEFloatFastPathOp && !WritesMXCSR;
  if (HasHoistedDefaultMxcsr) {
    constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 prologue could not load MXCSR");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.I64Const(0x1F80);
    Function.I64Eq();
    Function.I64ExtendI32U();
    Function.LocalSet(WasmDefaultMxcsrLocal);
  }
  const bool HasHoistedSysFlags = HasDecodedSyscall && GuestAddressSize == IR::OpSize::i64Bit && !WritesSystemFlags;
  const bool HasHoistedFastSyscall =
    HasInlineableSyscall && HasInternalLoop && GuestAddressSize == IR::OpSize::i64Bit && !WritesCsIdx;
  const bool HasDeferredSyscallR11 =
    HasHoistedFastSyscall && HasHoistedSysFlags && !HasStringMemOp &&
    !HasUnexpectedMaterializeOp && !CheckTF;
  if (HasHoistedSysFlags) {
    static_assert(Flags8Offset % 8 == 0);
    Function.LocalGet(WasmStateParameter);
    Require(Function.V128Load(Flags8Offset, 3), "Wasm64 prologue could not load flags[8..23]");
    Function.LocalTee(WasmMemFastVecLocal);
    Function.I32Const(7);
    Function.I8x16Shl();
    Function.I8x16Bitmask();
    Function.I32Const(0x3F53);
    Function.I32And();
    Function.LocalGet(WasmMemFastVecLocal);
    Function.I8x16Bitmask();
    Function.I32Const(0x0004);
    Function.I32And();
    Function.I32Or();
    Function.I32Const(8);
    Function.I32Shl();
    Function.I64ExtendI32U();
    Function.I64Const(2);
    Function.I64Or();
    Function.LocalSet(WasmPackedSysFlagsLocal);
  }
  if (HasHoistedFastSyscall) {
    constexpr uint32_t FastCtxPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(FastCtxPtrOffset), "Wasm64 prologue could not load FastSyscallContext pointer");
    Function.LocalTee(WasmMruReadPageLocal);
    Function.I64Eqz();
    Function.If();
    Function.I64Const(0);
    Function.LocalSet(WasmMruReadDeltaLocal);
    Function.I64Const(0);
    Function.LocalSet(WasmMruWritePageLocal);
    Function.Else();
    Function.LocalGet(WasmMruReadPageLocal);
    Require(Function.I64Load32U(offsetof(WasmFastSyscallContext, FastFlags)),
            "Wasm64 prologue could not load FastFlags");
    Function.LocalSet(WasmMruReadDeltaLocal);
    Function.LocalGet(WasmMruReadPageLocal);
    Require(Function.I64Load(SystemImports.IsArm64Guest ? offsetof(WasmFastSyscallContext, SudEnabledPtr)
                                                        : offsetof(WasmFastSyscallContext, FdModeTable)),
            "Wasm64 prologue could not load hoisted fast-syscall context field");
    Function.LocalSet(WasmMruWritePageLocal);
    Function.End();
    if (HasDeferredSyscallR11) {
      Function.I64Const(0);
      Function.LocalSet(WasmMruWriteDeltaLocal);
    }
  }

  // The initial entry and every backedge select block zero in this case.
  // Keep the block labels for forward jumps but drop the index and switch.
  fextl::vector<uint8_t> FlagsLiveIn;
  fextl::vector<uint8_t> FlagsLiveInIgnoringReturnExit;
  if (!CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit && EntryPointTargets.size() <= 96) {
    FlagsLiveIn = ComputeFlagsLiveIn(IR, Blocks, BlockIndexByNode, InternalExitTarget, Scratch.AllOps);
    bool AnyReturnTarget = false;
    for (size_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      if (!BlockReturnTargets[Bi].empty() && InternalExitTarget[Bi] < 0) {
        AnyReturnTarget = true;
        break;
      }
    }
    if (AnyReturnTarget) {
      FlagsLiveInIgnoringReturnExit =
        ComputeFlagsLiveIn(IR, Blocks, BlockIndexByNode, InternalExitTarget, Scratch.AllOps, &BlockReturnTargets);
    }
  }
  constexpr uint32_t MaxTableBlocks = 512;
  const bool UseBlockLabels = Blocks.size() > 1 && Blocks.size() <= MaxTableBlocks;
  bool HasInteriorBackedge = HasDecodedSyscall || AnyRawInteriorBackedge;
  if (!HasInteriorBackedge && UseBlockLabels && !CheckTF && !WritesCsIdx) {
    for (uint32_t Bi = 0; Bi < Blocks.size() && !HasInteriorBackedge; ++Bi) {
      if (Blocks[Bi].TermOp == IR::IROps::OP_EXITFUNCTION) {
        const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(Blocks[Bi].TermNode);
        uint64_t DirectConstRIP = 0;
        if (!TryGetRIPConstant(IR, Exit->NewRIP, GuestEntry, DirectConstRIP)) {
          auto CheckTargetList = [&](const auto& Targets, bool FilterGuestEntry) {
            for (const auto& Target : Targets) {
              if (FilterGuestEntry && Target.GuestRIP == GuestEntry && EntryPointTargets.size() > 4) {
                continue;
              }
              if (Target.BlockIndex > 0 && Target.BlockIndex <= Bi) {
                HasInteriorBackedge = true;
                return;
              }
            }
          };
          if (Exit->Hint == IR::BranchHint::Return && !BlockReturnTargets[Bi].empty()) {
            CheckTargetList(BlockReturnTargets[Bi], false);
          } else if (Exit->Hint == IR::BranchHint::Return && EntryPointTargets.size() <= 8) {
            CheckTargetList(EntryPointTargets, true);
          } else if (Exit->Hint != IR::BranchHint::Return && EntryPointTargets.size() <= 4) {
            CheckTargetList(EntryPointTargets, false);
          } else if (Exit->Hint == IR::BranchHint::None && EntryPointTargets.size() <= 64) {
            CheckTargetList(EntryPointTargets, false);
          }
        }
      }
    }
  }
  const bool LoopStartsAtEntry = UseBlockLabels && GuestEntries.size() == 1 && EntryBlockIndex == 0 && !HasInteriorBackedge;
  const bool SingleLoopHeaderMultiEntry =
    UseBlockLabels && !LoopStartsAtEntry && GuestEntries.size() > 1 && NeedsLoopBudgetCheck[0] && !HasInteriorBackedge;
  const bool UseDispatchTable = UseBlockLabels && !LoopStartsAtEntry && !SingleLoopHeaderMultiEntry;
  const bool UseBlock0FastDispatch = UseDispatchTable && (NeedsLoopBudgetCheck[0] || (GuestEntries.size() == 1 && EntryBlockIndex == 0));
  fextl::vector<bool> DispatchableBlock = RawBackedgeTargets;
  DispatchableBlock[EntryBlockIndex] = true;
  for (const auto& Target : EntryPointTargets) {
    DispatchableBlock[Target.BlockIndex] = true;
  }
  for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
    for (const auto& Target : BlockReturnTargets[Bi]) {
      DispatchableBlock[Target.BlockIndex] = true;
    }
  }
  if (HasDecodedSyscall) {
    std::fill(DispatchableBlock.begin(), DispatchableBlock.end(), true);
  }
  fextl::vector<uint32_t> NonZeroDispatchTargets;
  fextl::vector<uint32_t> AllDispatchTargets;
  size_t DeadDispatchEntries = 0;
  for (uint32_t I = 0; I < Blocks.size(); ++I) {
    if (!DispatchableBlock[I]) {
      ++DeadDispatchEntries;
    }
  }
  for (uint32_t Pass = 0; Pass < 2; ++Pass) {
    const bool WantBackedge = (Pass == 0);
    for (uint32_t I = 0; I < Blocks.size(); ++I) {
      if (!DispatchableBlock[I] || RawBackedgeTargets[I] != WantBackedge) {
        continue;
      }
      AllDispatchTargets.push_back(I);
      if (I != 0) {
        NonZeroDispatchTargets.push_back(I);
      }
    }
  }
  const bool UseDirectSmallDispatch = !HasDecodedSyscall;
  const bool PruneLargeDispatchTable =
    !HasDecodedSyscall && (DeadDispatchEntries >= 16 || (SingleLoopHeaderMultiEntry && DeadDispatchEntries > 0));
  if (GuestEntries.size() == 1) {
    Function.I64Const(std::bit_cast<int64_t>(GuestEntry));
    Function.LocalSet(WasmActiveGuestRIPLocal);
    if (!LoopStartsAtEntry) {
      Function.I64Const(EntryBlockIndex);
      Function.LocalSet(WasmBlockIndexLocal);
    }
  } else {
    std::sort(GuestEntries.begin(), GuestEntries.end());
    Require(std::adjacent_find(GuestEntries.begin(), GuestEntries.end()) == GuestEntries.end(),
            "Wasm64 IR contains duplicate guest entry addresses");

    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(offsetof(FEXCore::Core::CpuStateFrame, State.rip), 3), "Wasm64 could not load the saved guest RIP");
    Function.LocalSet(WasmActiveGuestRIPLocal);

    bool EmittedPrologueTable = false;
    if (EntryPointTargets.size() >= 5 && EntryPointTargets.size() <= 64) {
      const size_t K = EntryPointTargets.size();
      size_t MinPow2 = 1;
      while (MinPow2 < K) {
        MinPow2 <<= 1;
      }
      constexpr uint64_t Multipliers[] = {
        1ULL, 3ULL, 5ULL, 7ULL, 11ULL, 13ULL, 17ULL, 31ULL, 65537ULL,
        0x9E3779B97F4A7C15ULL, 0xBF58476D1CE4E5B9ULL, 0x94D049BB133111EBULL,
      };
      constexpr uint32_t Shifts[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 28, 32, 48, 56};
      size_t ChosenTableSize = 0;
      uint64_t ChosenMult = 0;
      uint32_t ChosenShift = 0;
      std::array<int16_t, 128> BucketToTarget {};
      auto FindPerfectHash = [&]() {
        for (size_t TableSize = MinPow2; TableSize <= 128 && TableSize <= MinPow2 * 4; TableSize <<= 1) {
          const uint64_t Mask = static_cast<uint64_t>(TableSize - 1);
          for (uint64_t Mult : Multipliers) {
            for (uint32_t Shift : Shifts) {
              BucketToTarget.fill(-1);
              bool Collision = false;
              for (size_t i = 0; i < K; ++i) {
                const uint32_t Bucket = static_cast<uint32_t>(((EntryPointTargets[i].GuestRIP * Mult) >> Shift) & Mask);
                if (BucketToTarget[Bucket] >= 0) {
                  Collision = true;
                  break;
                }
                BucketToTarget[Bucket] = static_cast<int16_t>(i);
              }
              if (!Collision) {
                ChosenTableSize = TableSize;
                ChosenMult = Mult;
                ChosenShift = Shift;
                return true;
              }
            }
          }
        }
        return false;
      };
      if (FindPerfectHash()) {
        Function.Block(); // $Done
        const uint32_t DoneDepth = Function.CurrentControlDepth();
        Function.Block(); // $Miss
        const uint32_t MissDepth = Function.CurrentControlDepth();
        for (size_t t = 0; t < K; ++t) {
          Function.Block();
        }
        fextl::vector<uint32_t> TableDepths(ChosenTableSize, static_cast<uint32_t>(K));
        for (size_t b = 0; b < ChosenTableSize; ++b) {
          if (BucketToTarget[b] >= 0) {
            TableDepths[b] = static_cast<uint32_t>(BucketToTarget[b]);
          }
        }
        Function.LocalGet(WasmActiveGuestRIPLocal);
        if (ChosenMult != 1) {
          Function.I64Const(std::bit_cast<int64_t>(ChosenMult));
          Function.I64Mul();
        }
        if (ChosenShift != 0) {
          Function.I64Const(static_cast<int64_t>(ChosenShift));
          Function.I64ShrU();
        }
        Function.I32WrapI64();
        Function.I32Const(static_cast<int32_t>(ChosenTableSize - 1));
        Function.I32And();
        Require(Function.BrTable(std::span<const uint32_t> {TableDepths}, static_cast<uint32_t>(K)),
                "Wasm64 could not encode prologue entrypoint br_table");
        for (size_t t = 0; t < K; ++t) {
          Function.End();
          Function.LocalGet(WasmActiveGuestRIPLocal);
          Function.I64Const(std::bit_cast<int64_t>(EntryPointTargets[t].GuestRIP));
          Function.I64Ne();
          const uint32_t CurDepth = Function.CurrentControlDepth();
          Require(CurDepth >= MissDepth, "Wasm64 prologue table dispatch depth underflow");
          Require(Function.BrIf(CurDepth - MissDepth), "Wasm64 could not branch to prologue table miss");
          Function.I64Const(EntryPointTargets[t].BlockIndex);
          Function.LocalSet(WasmBlockIndexLocal);
          Require(Function.Br(CurDepth - DoneDepth), "Wasm64 could not branch to prologue table done");
        }
        Function.End(); // $Miss
        Function.Unreachable();
        Function.End(); // $Done
        EmittedPrologueTable = true;
      }
    }

    if (!EmittedPrologueTable) {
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
  }
  // Multi-exit functions share one materialize + budget-check + tail-resolve
  // epilogue; each Op_ExitFunction stores NewRIP and branches here.
  uint32_t SharedTailExitDepth = 0;
  if (ExternalExitFunctionCount >= 2) {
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

  if (LoopStartsAtEntry) {
    for (size_t I = 1; I < Blocks.size(); ++I) {
      Function.Block();
    }
  } else if (SingleLoopHeaderMultiEntry) {
    Function.Block(); // $Trap
    for (size_t I = 1; I < Blocks.size(); ++I) {
      Function.Block();
    }
    Function.LocalGet(WasmBlockIndexLocal);
    Function.I32WrapI64();
    Function.If();
      if (UseDirectSmallDispatch && NonZeroDispatchTargets.size() <= 2) {
        Function.LocalGet(WasmBlockIndexLocal);
        Function.LocalSet(WasmScratchLocal0);
        Function.I64Const(0);
        Function.LocalSet(WasmBlockIndexLocal);
        for (uint32_t T : NonZeroDispatchTargets) {
          Function.LocalGet(WasmScratchLocal0);
          Function.I64Const(static_cast<int64_t>(T));
          Function.I64Eq();
          Require(Function.BrIf(T), "Wasm64 direct single-header multi-entry dispatch");
        }
        Require(Function.Br(static_cast<uint32_t>(Blocks.size())), "Wasm64 single-header dispatch trap");
      } else {
        fextl::vector<uint32_t> Depths;
        Depths.reserve(Blocks.size() - 1);
        for (size_t I = 1; I < Blocks.size(); ++I) {
          Depths.push_back((!PruneLargeDispatchTable || DispatchableBlock[I])
                             ? static_cast<uint32_t>(I)
                             : static_cast<uint32_t>(Blocks.size()));
        }
        Function.LocalGet(WasmBlockIndexLocal);
        Function.I32WrapI64();
        Function.I64Const(0);
        Function.LocalSet(WasmBlockIndexLocal);
        Function.I32Const(1);
        Function.I32Sub();
        Require(Function.BrTable(std::span<const uint32_t>{Depths}, static_cast<uint32_t>(Blocks.size())),
                "Wasm64 could not encode the single-header multi-entry dispatch table");
      }
    Function.End();
  } else if (UseDispatchTable) {
    if (UseBlock0FastDispatch) {
      Function.Block(); // $Trap
      for (size_t I = 1; I < Blocks.size(); ++I) {
        Function.Block();
      }
      Function.LocalGet(WasmBlockIndexLocal);
      Function.I32WrapI64();
      Function.IfUnlikely();
        if (UseDirectSmallDispatch && NonZeroDispatchTargets.size() <= 2) {
          for (uint32_t T : NonZeroDispatchTargets) {
            Function.LocalGet(WasmBlockIndexLocal);
            Function.I64Const(static_cast<int64_t>(T));
            Function.I64Eq();
            Require(Function.BrIf(T), "Wasm64 direct block-0 fast dispatch");
          }
          Require(Function.Br(static_cast<uint32_t>(Blocks.size())), "Wasm64 block-0 fast dispatch trap");
        } else {
          fextl::vector<uint32_t> Depths;
          Depths.reserve(Blocks.size() - 1);
          for (size_t I = 1; I < Blocks.size(); ++I) {
            Depths.push_back((!PruneLargeDispatchTable || DispatchableBlock[I])
                               ? static_cast<uint32_t>(I)
                               : static_cast<uint32_t>(Blocks.size()));
          }
          Function.LocalGet(WasmBlockIndexLocal);
          Function.I32WrapI64();
          Function.I32Const(1);
          Function.I32Sub();
          Require(Function.BrTable(std::span<const uint32_t>{Depths}, static_cast<uint32_t>(Blocks.size())),
                  "Wasm64 could not encode the block-0 fast dispatch table");
        }
      Function.End();
    } else {
      // Each table target exits to the corresponding IR body. Only the
      // default reaches the trap.
      Function.Block();
      for (uint32_t Depth = 0; Depth < Blocks.size(); ++Depth) {
        Function.Block();
      }
      if (UseDirectSmallDispatch && AllDispatchTargets.size() <= 2) {
        for (uint32_t T : AllDispatchTargets) {
          Function.LocalGet(WasmBlockIndexLocal);
          Function.I64Const(static_cast<int64_t>(T));
          Function.I64Eq();
          Require(Function.BrIf(T), "Wasm64 direct IR dispatch");
        }
        Require(Function.Br(static_cast<uint32_t>(Blocks.size())), "Wasm64 IR dispatch trap");
      } else {
        fextl::vector<uint32_t> Depths;
        Depths.reserve(Blocks.size());
        for (uint32_t Depth = 0; Depth < Blocks.size(); ++Depth) {
          Depths.push_back((!PruneLargeDispatchTable || DispatchableBlock[Depth])
                             ? Depth
                             : static_cast<uint32_t>(Blocks.size()));
        }
        Function.LocalGet(WasmBlockIndexLocal);
        Function.I32WrapI64();
        Require(Function.BrTable(std::span<const uint32_t>{Depths}, static_cast<uint32_t>(Blocks.size())),
                "Wasm64 could not encode the IR dispatch table");
      }
    }
  }

  struct DirectJumpTableInfo {
    size_t TriggerIdx = 0;
    IR::OrderedNodeWrapper IndexWrapper {};
    fextl::vector<uint32_t> TargetBlocks;
    uint64_t TableAddr = 0;
    bool ProvenInBounds = false;
    uint8_t MissReplayMask = 0;
    fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>> MissReplayNodes;
  };
  fextl::vector<std::optional<DirectJumpTableInfo>> BlockDirectJumpTables(Blocks.size());
  if (ReadOnlyMemory.Read != nullptr && !CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit &&
      UseBlockLabels && EntryPointTargets.size() >= 2 && EntryPointTargets.size() <= 64) {
    for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
      if ((UseDispatchTable && Blocks[Bi].SelfLoopBranch != nullptr) ||
          Blocks[Bi].TermOp != IR::IROps::OP_EXITFUNCTION || Blocks[Bi].OpTermLen < 2) {
        continue;
      }
      const auto JTOps = BlockTermOps(Bi);
      auto ExtractReg = [&](IR::OrderedNodeWrapper W) noexcept -> std::optional<IR::PhysicalRegister> {
        if (W.IsInvalid()) {
          return std::nullopt;
        }
        if (!W.IsImmediate()) {
          const auto OpKind = IR.GetOp<IR::IROp_Header>(W)->Op;
          if (OpKind == IR::IROps::OP_INLINECONSTANT || OpKind == IR::IROps::OP_INLINEENTRYPOINTOFFSET ||
              OpKind == IR::IROps::OP_CONSTANT) {
            return std::nullopt;
          }
        }
        return W.IsImmediate() ? IR::PhysicalRegister(W) : IR::PhysicalRegister(IR.GetNode(W));
      };
      const size_t IdxExit = JTOps.size() - 1;
      const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(JTOps[IdxExit].first);
      const auto TReg = Exit->Hint == IR::BranchHint::None ? ExtractReg(Exit->NewRIP) : std::nullopt;
      if (!TReg || TReg->AsRegClass() != IR::RegClass::GPR) {
        continue;
      }
      const size_t IdxLoad = IdxExit - 1;
      const auto [LoadNode, LoadHeader] = JTOps[IdxLoad];
      const bool IsSupportedLoad =
        LoadHeader->Op == IR::IROps::OP_LOADMEM || LoadHeader->Op == IR::IROps::OP_LOADMEMTSO ||
        LoadHeader->Op == IR::IROps::OP_WASMLOADMEM || LoadHeader->Op == IR::IROps::OP_WASMLOADMEMTSO;
      if (!IsSupportedLoad || LoadHeader->Size != IR::OpSize::i64Bit || IR::PhysicalRegister(LoadNode) != *TReg) {
        continue;
      }
      IR::RegClass LoadClass = IR::RegClass::GPR;
      IR::OrderedNodeWrapper LoadAddr {};
      IR::OrderedNodeWrapper LoadOffset {};
      IR::MemOffsetType LoadOffsetType = IR::MemOffsetType::SXTX;
      uint8_t LoadOffsetScale = 1;
      if (LoadHeader->Op == IR::IROps::OP_LOADMEMTSO) {
        const auto* LM = IR.GetOp<IR::IROp_LoadMemTSO>(LoadNode);
        LoadClass = LM->Class;
        LoadAddr = LM->Addr;
        LoadOffset = LM->Offset;
        LoadOffsetType = LM->OffsetType;
        LoadOffsetScale = LM->OffsetScale;
      } else if (LoadHeader->Op == IR::IROps::OP_LOADMEM) {
        const auto* LM = IR.GetOp<IR::IROp_LoadMem>(LoadNode);
        LoadClass = LM->Class;
        LoadAddr = LM->Addr;
        LoadOffset = LM->Offset;
        LoadOffsetType = LM->OffsetType;
        LoadOffsetScale = LM->OffsetScale;
      } else if (LoadHeader->Op == IR::IROps::OP_WASMLOADMEMTSO) {
        const auto* LM = IR.GetOp<IR::IROp_WasmLoadMemTSO>(LoadNode);
        LoadClass = LM->Class;
        LoadAddr = LM->Addr;
        LoadOffset = LM->Offset;
        LoadOffsetType = LM->OffsetType;
        LoadOffsetScale = LM->OffsetScale;
      } else {
        const auto* LM = IR.GetOp<IR::IROp_WasmLoadMem>(LoadNode);
        LoadClass = LM->Class;
        LoadAddr = LM->Addr;
        LoadOffset = LM->Offset;
        LoadOffsetType = LM->OffsetType;
        LoadOffsetScale = LM->OffsetScale;
      }
      if (LoadClass != IR::RegClass::GPR) {
        continue;
      }
      auto IsValidIndexWrapper = [&](IR::OrderedNodeWrapper W) noexcept -> bool {
        const auto R = ExtractReg(W);
        return R && (R->AsRegClass() == IR::RegClass::GPR || R->AsRegClass() == IR::RegClass::GPRFixed);
      };
      PreScanConstTracker JTConsts {IR, GuestEntry};
      JTConsts.Reset();
      bool Matched = false;
      uint64_t TableAddr = 0;
      size_t TriggerIdx = 0;
      IR::OrderedNodeWrapper IndexWrapper {};
      const auto AReg = LoadOffset.IsInvalid() ? ExtractReg(LoadAddr) : std::nullopt;
      if (LoadOffset.IsInvalid() && IdxLoad >= 1 && AReg && AReg->AsRegClass() == IR::RegClass::GPR) {
        const size_t IdxAdd = IdxLoad - 1;
        const auto [AddNode, AddHeader] = JTOps[IdxAdd];
        if (AddHeader->Op == IR::IROps::OP_ADDSHIFT &&
            AddHeader->Size == IR::OpSize::i64Bit &&
            IR::PhysicalRegister(AddNode) == *AReg) {
          const auto* AddShift = IR.GetOp<IR::IROp_AddShift>(AddNode);
          if (AddShift->Shift == IR::ShiftType::LSL && AddShift->ShiftAmount == 3 &&
              IsValidIndexWrapper(AddShift->Src2)) {
            for (size_t k = 0; k < IdxAdd; ++k) {
              JTConsts.Observe(JTOps[k].first, JTOps[k].second);
            }
            if (JTConsts.Resolve(AddShift->Src1, TableAddr)) {
              IndexWrapper = AddShift->Src2;
              TriggerIdx = IdxAdd;
              const auto Src1Reg = ExtractReg(AddShift->Src1);
              const auto IdxReg = ExtractReg(IndexWrapper);
              if (IdxAdd >= 1 && JTOps[IdxAdd - 1].second->Op == IR::IROps::OP_CONSTANT &&
                  Src1Reg && IdxReg && Src1Reg->AsRegClass() == IR::RegClass::GPR &&
                  IR::PhysicalRegister(JTOps[IdxAdd - 1].first) == *Src1Reg &&
                  !(*Src1Reg == *IdxReg)) {
                TriggerIdx = IdxAdd - 1;
              }
              Matched = true;
            }
          }
        }
      } else if (!LoadOffset.IsInvalid() && LoadOffsetScale == 8 &&
                 LoadOffsetType == IR::MemOffsetType::SXTX &&
                 IsValidIndexWrapper(LoadOffset)) {
        for (size_t k = 0; k < IdxLoad; ++k) {
          JTConsts.Observe(JTOps[k].first, JTOps[k].second);
        }
        if (JTConsts.Resolve(LoadAddr, TableAddr)) {
          IndexWrapper = LoadOffset;
          TriggerIdx = IdxLoad;
          Matched = true;
        }
      }
      if (Matched && TableAddr >= WasmMemoryPageSize) {
        constexpr uint32_t kJumpTableMissBlock = std::numeric_limits<uint32_t>::max();
        constexpr uint64_t MaxJumpDist = WasmMemoryPageSize * 4;
        fextl::vector<uint32_t> TargetBlocks;
        size_t FoundCount = 0;
        size_t LastFoundLen = 0;
        for (uint64_t i = 0; i < 32; ++i) {
          uint64_t CandidateRIP = 0;
          if (!ReadOnlyMemory.Read(ReadOnlyMemory.UserData, TableAddr + i * sizeof(uint64_t),
                                   &CandidateRIP, sizeof(CandidateRIP))) {
            break;
          }
          std::optional<uint32_t> FoundBlock;
          for (const auto& Target : EntryPointTargets) {
            if (Target.GuestRIP == CandidateRIP) {
              FoundBlock = Target.BlockIndex;
              break;
            }
          }
          if (FoundBlock.has_value()) {
            TargetBlocks.push_back(*FoundBlock);
            ++FoundCount;
            LastFoundLen = TargetBlocks.size();
          } else if ((CandidateRIP < Entry && Entry - CandidateRIP < MaxJumpDist) ||
                     (CandidateRIP >= Entry && CandidateRIP - Entry < MaxJumpDist)) {
            TargetBlocks.push_back(kJumpTableMissBlock);
          } else {
            break;
          }
        }
        TargetBlocks.resize(LastFoundLen);
        if (FoundCount >= 2) {
          BlockDirectJumpTables[Bi] = DirectJumpTableInfo {
            .TriggerIdx = TriggerIdx,
            .IndexWrapper = IndexWrapper,
            .TargetBlocks = std::move(TargetBlocks),
            .TableAddr = TableAddr,
          };
        }
      }
    }
  }

  fextl::vector<uint32_t> BlockPredCount(Blocks.size(), 0);
  if (EntryBlockIndex < BlockPredCount.size()) {
    BlockPredCount[EntryBlockIndex] += 2;
  }
  for (const auto& Target : EntryPointTargets) {
    if (Target.BlockIndex < BlockPredCount.size()) {
      BlockPredCount[Target.BlockIndex] += 2;
    }
  }
  for (uint32_t Bi = 0; Bi < Blocks.size(); ++Bi) {
    const auto& B = Blocks[Bi];
    switch (B.TermOp) {
    case IR::IROps::OP_JUMP: {
      const auto* Jump = IR.GetOp<IR::IROp_Jump>(B.TermNode);
      if (const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value); Target >= 0) {
        ++BlockPredCount[Target];
      }
      break;
    }
    case IR::IROps::OP_CONDJUMP: {
      const auto* Jump = IR.GetOp<IR::IROp_CondJump>(B.TermNode);
      if (const int32_t Target = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value); Target >= 0) {
        ++BlockPredCount[Target];
      }
      if (const int32_t Target = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value); Target >= 0) {
        ++BlockPredCount[Target];
      }
      break;
    }
    case IR::IROps::OP_EXITFUNCTION: {
      if (InternalExitTarget[Bi] >= 0) {
        ++BlockPredCount[InternalExitTarget[Bi]];
      } else if (BlockDirectJumpTables[Bi].has_value()) {
        for (const uint32_t T : BlockDirectJumpTables[Bi]->TargetBlocks) {
          if (T != std::numeric_limits<uint32_t>::max() && T < BlockPredCount.size()) {
            ++BlockPredCount[T];
          }
        }
      }
      break;
    }
    default:
      break;
    }
  }

  fextl::vector<std::optional<DeferredSelfLoopTail>> BlockDeferredSelfLoopTails(Blocks.size());
  for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
    const auto& Block = Blocks[BlockIndex];
    if (Block.SelfLoopBranch &&
        (UseDispatchTable || ((LoopStartsAtEntry || SingleLoopHeaderMultiEntry) && BlockIndex == 0)) &&
        NeedsLoopBudgetCheck[BlockIndex] && !CheckTF && GuestAddressSize == IR::OpSize::i64Bit &&
        EntryPointTargets.size() <= 64) {
      BlockDeferredSelfLoopTails[BlockIndex] = MatchDeferredSelfLoopTail(IR, Block.Node, Block.SelfLoopBranch);
    }
  }
  fextl::vector<std::optional<DeferredCondJumpTail>> BlockDeferredCondTails(Blocks.size());
  uint8_t RegionDeferredExtRetFlagKinds = 0;
  if (!FlagsLiveIn.empty() && EntryPointTargets.size() <= 96) {
    for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
      const auto& Block = Blocks[BlockIndex];
      const auto* SelfLoopBranch = UseDispatchTable ? Block.SelfLoopBranch : nullptr;
      if (BlockDeferredSelfLoopTails[BlockIndex].has_value() || SelfLoopBranch ||
          Block.TermOp != IR::IROps::OP_CONDJUMP) {
        continue;
      }
      const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Block.TermNode);
      if (!Jump->FromNZCV || Jump->TrueBlock == Jump->FalseBlock) {
        continue;
      }
      const int32_t TIdx = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value);
      const int32_t FIdx = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value);
      if (TIdx < 0 || FIdx < 0) {
        continue;
      }
      uint8_t TLive = FlagsLiveIn[TIdx];
      uint8_t FLive = FlagsLiveIn[FIdx];
      const bool HasSwitchCand = BlockDirectJumpTables[TIdx].has_value() ||
                                 BlockDirectJumpTables[FIdx].has_value();
      const bool CanIgnoreRet = !FlagsLiveInIgnoringReturnExit.empty();
      const bool MaybeExtRetDefer =
        CanIgnoreRet &&
        (((TLive & FlagBit_NZCV) != 0 && (FlagsLiveInIgnoringReturnExit[TIdx] & FlagBit_NZCV) == 0) ||
         ((FLive & FlagBit_NZCV) != 0 && (FlagsLiveInIgnoringReturnExit[FIdx] & FlagBit_NZCV) == 0));
      if ((TLive & FlagBit_NZCV) != 0 && (FLive & FlagBit_NZCV) != 0 && !HasSwitchCand && !MaybeExtRetDefer) {
        continue;
      }
      if (auto Cand = MatchDeferredCondJumpTailOps(IR, BlockTermOps(BlockIndex))) {
        uint8_t CandWriteMask = FlagBit_NZCV;
        for (const auto& [RNode, RHeader] : Cand->ReplayNodes) {
          (void)RNode;
          if (RHeader->Op == IR::IROps::OP_STOREPF) {
            CandWriteMask |= FlagBit_PF;
          } else if (RHeader->Op == IR::IROps::OP_STOREAF) {
            CandWriteMask |= FlagBit_AF;
          }
        }
        TLive = static_cast<uint8_t>(TLive & CandWriteMask);
        FLive = static_cast<uint8_t>(FLive & CandWriteMask);
        auto RefineGuardedJumpTableLive = [&](uint32_t SuccBi, bool IsTrueEdge, uint8_t CurLive) -> uint8_t {
          if (Cand->Kind != DeferredCondJumpTail::CompareKind::Sub) {
            return CurLive;
          }
          if (!BlockDirectJumpTables[SuccBi].has_value()) {
            return CurLive;
          }
          const auto& JT = *BlockDirectJumpTables[SuccBi];
          constexpr uint32_t kJumpTableMissBlock = std::numeric_limits<uint32_t>::max();
          bool HasMissEntry = false;
          uint8_t InternalLive = 0;
          for (const uint32_t T : JT.TargetBlocks) {
            if (T == kJumpTableMissBlock) {
              HasMissEntry = true;
            } else if (T >= FlagsLiveIn.size()) {
              InternalLive = FlagBit_All;
            } else {
              InternalLive = static_cast<uint8_t>(InternalLive | (FlagsLiveIn[T] & CandWriteMask));
            }
          }
          const auto Cmp1Reg = PhysicalRegForValue(IR, Cand->Cmp1);
          const auto JTIdxReg = PhysicalRegForValue(IR, JT.IndexWrapper);
          uint64_t Cmp2Const = 0;
          if (Cand->CompareSize != IR::OpSize::i64Bit || !Cmp1Reg.has_value() || !JTIdxReg.has_value() ||
              !TryGetIntegerConstant(IR, Cand->Cmp2, Cmp2Const)) {
            return CurLive;
          }
          const auto CurBlockOps = BlockTermOps(BlockIndex);
          auto OverwritesReg = [&](IR::Ref N, const IR::IROp_Header* H, IR::PhysicalRegister R) -> bool {
            if (!(IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER)) {
              return false;
            }
            if (!(IR::PhysicalRegister(N) == R)) {
              return false;
            }
            if (H->Op == IR::IROps::OP_LOADREGISTER) {
              const auto* LR = IR.GetOp<IR::IROp_LoadRegister>(N);
              if (LR->Class == IR::RegClass::GPR && R.AsRegClass() == IR::RegClass::GPRFixed && R.Reg == LR->Reg) {
                return false;
              }
            }
            return true;
          };
          if (*Cmp1Reg == *JTIdxReg) {
            for (size_t OpIdx = Cand->TriggerIdx + 1; OpIdx < Cand->CondJumpIdx && OpIdx < CurBlockOps.size(); ++OpIdx) {
              if (OverwritesReg(CurBlockOps[OpIdx].first, CurBlockOps[OpIdx].second, *JTIdxReg)) {
                return CurLive;
              }
            }
          } else {
            ssize_t LastWriteIdx = -1;
            for (size_t OpIdx = 0; OpIdx < Cand->CondJumpIdx && OpIdx < CurBlockOps.size(); ++OpIdx) {
              if (OverwritesReg(CurBlockOps[OpIdx].first, CurBlockOps[OpIdx].second, *JTIdxReg)) {
                LastWriteIdx = static_cast<ssize_t>(OpIdx);
              }
            }
            if (LastWriteIdx < 0) {
              return CurLive;
            }
            const auto [LastNode, LastHeader] = CurBlockOps[static_cast<size_t>(LastWriteIdx)];
            IR::OrderedNodeWrapper SrcWrapper {};
            if (LastHeader->Op == IR::IROps::OP_STOREREGISTER) {
              SrcWrapper = IR.GetOp<IR::IROp_StoreRegister>(LastNode)->Value;
            } else if (LastHeader->Op == IR::IROps::OP_COPY) {
              SrcWrapper = IR.GetOp<IR::IROp_Copy>(LastNode)->Source;
            } else {
              return CurLive;
            }
            const bool SizeCompatible =
              LastHeader->Size == IR::OpSize::i64Bit ||
              (LastHeader->Size == IR::OpSize::i32Bit && !Cand->Cmp1.IsImmediate() &&
               IR.GetOp<IR::IROp_Header>(Cand->Cmp1)->Size == IR::OpSize::i32Bit);
            if (!SizeCompatible) {
              return CurLive;
            }
            const bool DirectNodeMatch =
              !Cand->Cmp1.IsImmediate() && !SrcWrapper.IsImmediate() && SrcWrapper.ID() == Cand->Cmp1.ID();
            if (!DirectNodeMatch) {
              const auto SrcReg = PhysicalRegForValue(IR, SrcWrapper);
              if (!SrcReg.has_value() || !(*SrcReg == *Cmp1Reg)) {
                return CurLive;
              }
              const size_t Lo = std::min(static_cast<size_t>(LastWriteIdx), Cand->TriggerIdx);
              const size_t Hi = std::max(static_cast<size_t>(LastWriteIdx), Cand->TriggerIdx);
              for (size_t OpIdx = Lo + 1; OpIdx < Hi && OpIdx < CurBlockOps.size(); ++OpIdx) {
                if (OverwritesReg(CurBlockOps[OpIdx].first, CurBlockOps[OpIdx].second, *Cmp1Reg)) {
                  return CurLive;
                }
              }
            }
          }
          size_t SuccOpIdx = 0;
          bool NoSuccFlagRead = true;
          for (const auto [SNode, SHeader] : BlockFullOps(SuccBi)) {
            if (SHeader->Op == IR::IROps::OP_EXITFUNCTION) {
              break;
            }
            if (SuccOpIdx < JT.TriggerIdx && OverwritesReg(SNode, SHeader, *JTIdxReg)) {
              return CurLive;
            }
            switch (SHeader->Op) {
            case IR::IROps::OP_LOADNZCV:
            case IR::IROps::OP_LOADPF:
            case IR::IROps::OP_LOADAF:
            case IR::IROps::OP_SELECT:
            case IR::IROps::OP_NZCVSELECT:
            case IR::IROps::OP_NZCVSELECTINCREMENT:
            case IR::IROps::OP_NZCVSELECTV:
            case IR::IROps::OP_CONDSUBNZCV:
            case IR::IROps::OP_CONDADDNZCV:
            case IR::IROps::OP_CARRYINVERT:
            case IR::IROps::OP_RMIFNZCV:
            case IR::IROps::OP_SETSMALLNZV:
            case IR::IROps::OP_SHIFTFLAGS:
            case IR::IROps::OP_ROTATEFLAGS:
            case IR::IROps::OP_ADC:
            case IR::IROps::OP_ADCNZCV:
            case IR::IROps::OP_ADCWITHFLAGS:
            case IR::IROps::OP_ADCZERO:
            case IR::IROps::OP_ADCZEROWITHFLAGS:
            case IR::IROps::OP_SBB:
            case IR::IROps::OP_SBBNZCV:
            case IR::IROps::OP_SBBWITHFLAGS:
            case IR::IROps::OP_NEG:
            case IR::IROps::OP_PARITY:
            case IR::IROps::OP_AXFLAG:
            case IR::IROps::OP_LOADCONTEXT:
            case IR::IROps::OP_LOADCONTEXTPAIR:
            case IR::IROps::OP_LOADCONTEXTINDEXED:
            case IR::IROps::OP_STORECONTEXTINDEXED:
            case IR::IROps::OP_CONTEXTCLEAR:
            case IR::IROps::OP_SYSCALL:
            case IR::IROps::OP_WASMSYSCALL:
            case IR::IROps::OP_THUNK:
            case IR::IROps::OP_BREAK:
            case IR::IROps::OP_CPUID:
            case IR::IROps::OP_CALLBACKRETURN:
            case IR::IROps::OP_DIV:
            case IR::IROps::OP_UDIV:
            case IR::IROps::OP_ATOMICSWAP:
            case IR::IROps::OP_ATOMICFETCHADD:
            case IR::IROps::OP_ATOMICFETCHSUB:
            case IR::IROps::OP_ATOMICFETCHAND:
            case IR::IROps::OP_ATOMICFETCHCLR:
            case IR::IROps::OP_ATOMICFETCHOR:
            case IR::IROps::OP_ATOMICFETCHXOR:
            case IR::IROps::OP_ATOMICFETCHNEG:
            case IR::IROps::OP_CONDJUMP:
            case IR::IROps::OP_JUMP:
              NoSuccFlagRead = false;
              break;
            default:
              break;
            }
            ++SuccOpIdx;
          }
          const uint64_t N = JT.TargetBlocks.size();
          const bool InBounds =
            (!IsTrueEdge && Cand->EffectiveCond == IR::CondClass::UGT && Cmp2Const < N) ||
            (!IsTrueEdge && Cand->EffectiveCond == IR::CondClass::UGE && Cmp2Const <= N) ||
            (IsTrueEdge && Cand->EffectiveCond == IR::CondClass::ULE && Cmp2Const < N) ||
            (IsTrueEdge && Cand->EffectiveCond == IR::CondClass::ULT && Cmp2Const <= N);
          if (!InBounds) {
            return CurLive;
          }
          const bool SingleForwardPred =
            SuccBi > BlockIndex && BlockPredCount[SuccBi] == 1 && JT.TargetBlocks.size() >= 2;
          if (SingleForwardPred) {
            BlockDirectJumpTables[SuccBi]->ProvenInBounds = true;
          }
          if (!NoSuccFlagRead) {
            return CurLive;
          }
          if (!HasMissEntry) {
            return InternalLive;
          }
          if (SingleForwardPred && !Cand->EmitCompareNoFlagsOnDeadNZCV && *Cmp1Reg == *JTIdxReg &&
              JTIdxReg->AsRegClass() == IR::RegClass::GPRFixed &&
              JTIdxReg->Reg != GuestPFRegister && JTIdxReg->Reg != GuestAFRegister) {
            const uint8_t HotLive = static_cast<uint8_t>(InternalLive | (CandWriteMask & FlagBit_AF));
            const uint8_t MissMask = static_cast<uint8_t>(CandWriteMask & ~HotLive);
            if ((HotLive & FlagBit_NZCV) == 0 && MissMask != 0) {
              BlockDirectJumpTables[SuccBi]->MissReplayMask = MissMask;
              BlockDirectJumpTables[SuccBi]->MissReplayNodes = Cand->ReplayNodes;
              return HotLive;
            }
          }
          return CurLive;
        };
        TLive = RefineGuardedJumpTableLive(static_cast<uint32_t>(TIdx), true, TLive);
        FLive = RefineGuardedJumpTableLive(static_cast<uint32_t>(FIdx), false, FLive);

        uint8_t DeferKind = 0;
        if (!FlagsLiveInIgnoringReturnExit.empty() && !HasInlineableSyscall &&
            Cand->Kind == DeferredCondJumpTail::CompareKind::Sub &&
            (Cand->CompareSize == IR::OpSize::i32Bit || Cand->CompareSize == IR::OpSize::i64Bit) &&
            Cand->ReplayNodes.size() == 1 && Cand->ReplayNodes[0].second->Op == IR::IROps::OP_SUBNZCV) {
          DeferKind = (Cand->CompareSize == IR::OpSize::i32Bit) ? 1u : 2u;
        }
        uint8_t TDefer = 0;
        uint8_t FDefer = 0;
        if (DeferKind != 0) {
          if ((TLive & FlagBit_NZCV) != 0 && (TLive & (FlagBit_PF | FlagBit_AF)) == 0 &&
              (FlagsLiveInIgnoringReturnExit[TIdx] & FlagBit_NZCV) == 0) {
            TDefer = DeferKind;
            TLive = static_cast<uint8_t>(TLive & ~FlagBit_NZCV);
          }
          if ((FLive & FlagBit_NZCV) != 0 && (FLive & (FlagBit_PF | FlagBit_AF)) == 0 &&
              (FlagsLiveInIgnoringReturnExit[FIdx] & FlagBit_NZCV) == 0) {
            FDefer = DeferKind;
            FLive = static_cast<uint8_t>(FLive & ~FlagBit_NZCV);
          }
        }
        const bool BothNZCVDead = !HasInlineableSyscall && EntryPointTargets.size() <= 96 &&
                                  (TLive & FlagBit_NZCV) == 0 && (FLive & FlagBit_NZCV) == 0;
        const bool OneSidedNZCV = ((TLive & FlagBit_NZCV) == 0) != ((FLive & FlagBit_NZCV) == 0);
        if (BothNZCVDead || OneSidedNZCV) {
          Cand->ReplayMaskOnTrue = TLive;
          Cand->ReplayMaskOnFalse = FLive;
          Cand->DeferExtRetOnTrue = TDefer;
          Cand->DeferExtRetOnFalse = FDefer;
          if (TDefer != 0) {
            RegionDeferredExtRetFlagKinds |= static_cast<uint8_t>(1u << TDefer);
          }
          if (FDefer != 0) {
            RegionDeferredExtRetFlagKinds |= static_cast<uint8_t>(1u << FDefer);
          }
          BlockDeferredCondTails[BlockIndex] = std::move(Cand);
        }
      }
    }
  }
  if (RegionDeferredExtRetFlagKinds != 0) {
    DirtyRegisters.NZCV = true;
  }

  fextl::vector<uint32_t> TempGPRLiveOut;
  if (!CheckTF) {
    TempGPRLiveOut = ComputeTempGPRLiveOut(IR, Blocks, BlockIndexByNode, InternalExitTarget,
                                           Scratch.AllOps, BlockReturnTargets, BlockDirectJumpTables);
  }

  fextl::vector<size_t> SelfReturnCallRelocs;
  for (uint32_t BlockIndex = 0; BlockIndex < Blocks.size(); ++BlockIndex) {
    const auto& Block = Blocks[BlockIndex];
    if (UseBlockLabels) {
      if ((UseDispatchTable && !UseBlock0FastDispatch) || BlockIndex != 0) {
        Function.End();
      }
    } else {
      Function.LocalGet(WasmBlockIndexLocal);
      Function.I64Const(BlockIndex);
      Function.I64Eq();
      Function.If();
    }

    // An interior self-loop in the indexed layout still needs its own loop.
    // The direct layout already has a label for its only possible backedge.
    const auto* SelfLoopBranch = UseDispatchTable ? Block.SelfLoopBranch : nullptr;
    std::optional<DeferredSelfLoopTail> DeferredTail = std::move(BlockDeferredSelfLoopTails[BlockIndex]);
    std::optional<DeferredCondJumpTail> DeferredCondTail = std::move(BlockDeferredCondTails[BlockIndex]);
    std::optional<DeferredReturnFlagsPlan> DeferredReturnFlags;
    if (!CheckTF && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit && !FlagsLiveIn.empty() &&
        !DeferredTail && !DeferredCondTail && !SelfLoopBranch &&
        !BlockReturnTargets[BlockIndex].empty() && InternalExitTarget[BlockIndex] < 0) {
      DeferredReturnFlags = MatchDeferredReturnFlags(IR, Block.Node, BlockReturnTargets[BlockIndex],
                                                     FlagsLiveIn, GuestEntry);
    }
    if (SelfLoopBranch && !DeferredTail) {
      Function.Loop();
    }
    static const BlockIndexMap DummyBlockIndexMap;
    LoweringContext Context {Function, IR, GuestEntry, ThunkImport, DummyBlockIndexMap};
    Context.SpillLocals = &SpillLocals;
    Context.SHA256LocalBase = SHA256LocalBase;
    Context.SystemImports = &SystemImports;
    Context.RegionDeferredExtRetFlagKinds = RegionDeferredExtRetFlagKinds;
    Context.CurrentGuestRIP = Block.Header->EntryPoint
      ? (GuestEntry + Block.Header->GuestEntryOffset)
      : ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Block.Header->GuestEntryOffset));
    Context.SharedColdExitDepth = SharedColdExitDepth;
    Context.SharedInvalidateExitDepth = SharedInvalidateExitDepth;
    Context.SharedTailExitDepth = SharedTailExitDepth;
    Context.DispatchLoopDepth = DispatchLoopDepth;
    if (UseBlockLabels && !SelfLoopBranch && !DeferredTail) {
      Context.NextBlockIndex = BlockIndex + 1;
    }
    Context.LoopStartsAtEntry = LoopStartsAtEntry || SingleLoopHeaderMultiEntry;
    Context.GuestAddressSize = GuestAddressSize;
    Context.WritesCsIdx = WritesCsIdx;
    Context.UsedRegisters = UsedRegisters;
    Context.DirtyRegisters = DirtyRegisters;
    Context.ExitDirtyRegisters = ReachDirtyRegisters[BlockIndex];
    Context.ExternalExitFunctionCount = ExternalExitFunctionCount;
    Context.ImportTracker = &ImportTracker;
    Context.FastMem = &FastMem;
    Context.ReadOnlyMemory = ReadOnlyMemory;
    Context.ExtraCodePages = &ExtraCodePages;
    Context.EntryPointTargets = &EntryPointTargets;
    Context.ReturnTargets = &BlockReturnTargets[BlockIndex];
    Context.CheckTF = CheckTF;
    Context.SelfReturnCallRelocs = &SelfReturnCallRelocs;
    Context.HasHoistedPageCache = HasHoistedPageCache;
    Context.HasHoistedSysFlags = HasHoistedSysFlags;
    Context.HasHoistedStackPage = HasHoistedStackPage;
    Context.StackBaseLocal = StackBaseLocal;
    Context.HasMruPageCache = HasMruPageCache && BlockInLoop[BlockIndex];
    Context.HasDualWriteMru = HasDualWriteMru && Context.HasMruPageCache;
    Context.HasMultiPageBucketMru = HasMultiPageBucketMru && Context.HasMruPageCache;
    if (Context.HasMruPageCache || Context.HasHoistedStackPage) {
      AnalyzeBlockMruHints(BlockIndex,
                           Context.BlockStoreBaseLocals, Context.BlockStoreBaseCount,
                           Context.BlockWriteSlot1Locals, Context.BlockWriteSlot1Count);
      Context.RegBaseLocals.fill(UINT32_MAX);
    } else {
      Context.ResetBlockMruHints();
    }
    Context.HasLocalBudget = HasLocalBudget;
    Context.HasHoistedFastSyscall = HasHoistedFastSyscall;
    Context.HasDeferredSyscallR11 = HasDeferredSyscallR11;
    Context.HasHoistedDefaultMxcsr = HasHoistedDefaultMxcsr;
    Context.CacheExtGPR = CacheExtGPR;
    Context.CacheExtVec = CacheExtVec;
    const uint64_t LoopHeaderRIP = Context.CurrentGuestRIP;
    uint32_t SelfLoopDepth = 0;
    bool DeferredLoopClosed = false;
    if (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary) {
      if (SystemImports.DirectFlatGuestMemory && !CheckTF) {
        Context.PendingGuestRIP = true;
      } else {
        Function.I64Const(std::bit_cast<int64_t>(Context.CurrentGuestRIP));
        Function.LocalSet(WasmActiveGuestRIPLocal);
      }
      if (NeedsLoopBudgetCheck[BlockIndex]) {
        EmitDispatchBudgetCheck(Context, Context.CurrentGuestRIP);
      }
    }
    if (Block.Header->EntryPoint || Block.Header->GuestBlockBoundary) {
      if (DeferredTail) {
        Function.Loop();
        SelfLoopDepth = Function.CurrentControlDepth();
        if (!DeferredTail->FirstOpIsGuestOpcode) {
          if (SystemImports.DirectFlatGuestMemory && !CheckTF) {
            Context.CurrentGuestRIP = LoopHeaderRIP;
            Context.PendingGuestRIP = true;
          } else {
            Function.I64Const(std::bit_cast<int64_t>(LoopHeaderRIP));
            Function.LocalSet(WasmActiveGuestRIPLocal);
          }
        }
      }
      if (CheckTF && Block.Header->EntryPoint) {
        EmitSingleStepEntryCheck(Context);
      }
      if (Block.SelfLoopBranch && !CheckTF) {
        if (GuestAddressSize == IR::OpSize::i32Bit) {
          EmitScalarLoopPrefix(Context, Block.Node);
        } else if (GuestAddressSize == IR::OpSize::i64Bit && Context.FastMem && Context.HasHoistedPageCache) {
          EmitByteSumLoopPrefix(Context, Block.Node);
          EmitArm64CopyLoopPrefix(Context, Block.Node);
          EmitArm64FillLoopPrefix(Context, Block.Node);
        }
      }
    }
    Context.BlockBodyDepth = Function.CurrentControlDepth();
    if (HasDeferredSyscallR11 && BlockReadsIncomingR11[BlockIndex]) {
      EmitFlushDeferredSyscallR11(Function, &FastMem);
    }
    std::optional<size_t> DeferredSyscallRipStoreIdx;
    auto& DeadFlagSkip = Scratch.DeadFlagSkip;
    auto& DeadFlagDowngrade = Scratch.DeadFlagDowngrade;
    DeadFlagSkip.clear();
    DeadFlagDowngrade.clear();
    fextl::vector<std::optional<LoweringContext::FusedNZCVSelectInfo>> FusedNZCVSelects;
    if (!CheckTF) {
      const auto BlockOps = BlockTermOps(BlockIndex);
      if (HasHoistedFastSyscall && !WritesCsIdx && GuestAddressSize == IR::OpSize::i64Bit &&
          BlockOps.size() >= 2 && BlockOps.back().second->Op == IR::IROps::OP_WASMSYSCALL &&
          IR.GetOp<IR::IROp_WasmSyscall>(BlockOps.back().first)->IsSyscallInst) {
        auto IsIgnorableMetaOp = [](IR::IROps Op) noexcept {
          return Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INLINECONSTANT ||
                 Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET || Op == IR::IROps::OP_INVALIDATEFLAGS ||
                 Op == IR::IROps::OP_BEGINBLOCK || Op == IR::IROps::OP_ENDBLOCK;
        };
        ssize_t ScanIdx = static_cast<ssize_t>(BlockOps.size()) - 2;
        while (ScanIdx >= 0 && IsIgnorableMetaOp(BlockOps[ScanIdx].second->Op)) {
          --ScanIdx;
        }
        if (ScanIdx >= 0 && BlockOps[ScanIdx].second->Op == IR::IROps::OP_STORECONTEXT) {
          const auto* Store = IR.GetOp<IR::IROp_StoreContext>(BlockOps[ScanIdx].first);
          if (Store->Class == IR::RegClass::GPR && BlockOps[ScanIdx].second->Size == IR::OpSize::i64Bit &&
              Store->Offset == offsetof(FEXCore::Core::CpuStateFrame, State.rip)) {
            DeferredSyscallRipStoreIdx = static_cast<size_t>(ScanIdx);
          }
        }
      }
      FusedNZCVSelects.assign(BlockOps.size(), std::nullopt);
      {
        auto IsFusableSubSelectCond = [](IR::CondClass C) noexcept {
          switch (C) {
          case IR::CondClass::EQ:
          case IR::CondClass::NEQ:
          case IR::CondClass::UGE:
          case IR::CondClass::ULT:
          case IR::CondClass::UGT:
          case IR::CondClass::ULE:
          case IR::CondClass::SGE:
          case IR::CondClass::SLT:
          case IR::CondClass::SGT:
          case IR::CondClass::SLE:
          case IR::CondClass::AL: return true;
          default: return false;
          }
        };
        auto IsFusableTestSelectCond = [](IR::CondClass C) noexcept {
          switch (C) {
          case IR::CondClass::EQ:
          case IR::CondClass::NEQ:
          case IR::CondClass::MI:
          case IR::CondClass::PL:
          case IR::CondClass::SLT:
          case IR::CondClass::SGE:
          case IR::CondClass::AL: return true;
          default: return false;
          }
        };
        auto OverwritesReg = [&](IR::Ref N, const IR::IROp_Header* H, IR::PhysicalRegister R) -> bool {
          if (!(IR::GetHasDest(H->Op) || H->Op == IR::IROps::OP_STOREREGISTER)) {
            return false;
          }
          if (!(IR::PhysicalRegister(N) == R)) {
            return false;
          }
          if (H->Op == IR::IROps::OP_LOADREGISTER) {
            const auto* LR = IR.GetOp<IR::IROp_LoadRegister>(N);
            if (H->Size == IR::OpSize::i64Bit && LR->Class == IR::RegClass::GPR &&
                R.AsRegClass() == IR::RegClass::GPRFixed && R.Reg == LR->Reg) {
              return false;
            }
          }
          return true;
        };

        std::optional<LoweringContext::FusedNZCVSelectInfo> ActiveCmp;
        std::optional<IR::PhysicalRegister> Cmp1Reg;
        std::optional<IR::PhysicalRegister> Cmp2Reg;
        for (size_t OpIdx = 0; OpIdx < BlockOps.size(); ++OpIdx) {
          const auto [Node, Header] = BlockOps[OpIdx];
          switch (Header->Op) {
          case IR::IROps::OP_SUBNZCV: {
            ActiveCmp.reset();
            if (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) {
              const auto* Op = IR.GetOp<IR::IROp_SubNZCV>(Node);
              ActiveCmp = LoweringContext::FusedNZCVSelectInfo {Op->Src1, Op->Src2, Header->Size, false};
              Cmp1Reg = PhysicalRegForValue(IR, Op->Src1);
              Cmp2Reg = PhysicalRegForValue(IR, Op->Src2);
            }
            break;
          }
          case IR::IROps::OP_SUBWITHFLAGS: {
            ActiveCmp.reset();
            if (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) {
              const auto* Op = IR.GetOp<IR::IROp_SubWithFlags>(Node);
              const auto R1 = PhysicalRegForValue(IR, Op->Src1);
              const auto R2 = PhysicalRegForValue(IR, Op->Src2);
              if (!((R1 && OverwritesReg(Node, Header, *R1)) || (R2 && OverwritesReg(Node, Header, *R2)))) {
                ActiveCmp = LoweringContext::FusedNZCVSelectInfo {Op->Src1, Op->Src2, Header->Size, false};
                Cmp1Reg = R1;
                Cmp2Reg = R2;
              }
            }
            break;
          }
          case IR::IROps::OP_TESTNZ:
          case IR::IROps::OP_TESTZ: {
            ActiveCmp.reset();
            if (Header->Size == IR::OpSize::i32Bit || Header->Size == IR::OpSize::i64Bit) {
              IR::OrderedNodeWrapper S1 {};
              IR::OrderedNodeWrapper S2 {};
              if (Header->Op == IR::IROps::OP_TESTNZ) {
                const auto* Op = IR.GetOp<IR::IROp_TestNZ>(Node);
                S1 = Op->Src1;
                S2 = Op->Src2;
              } else {
                const auto* Op = IR.GetOp<IR::IROp_TestZ>(Node);
                S1 = Op->Src1;
                S2 = Op->Src2;
              }
              ActiveCmp = LoweringContext::FusedNZCVSelectInfo {S1, S2, Header->Size, true};
              Cmp1Reg = PhysicalRegForValue(IR, S1);
              Cmp2Reg = PhysicalRegForValue(IR, S2);
            }
            break;
          }
          case IR::IROps::OP_NZCVSELECT:
          case IR::IROps::OP_NZCVSELECTINCREMENT: {
            const IR::CondClass Cond = (Header->Op == IR::IROps::OP_NZCVSELECT)
                                         ? IR.GetOp<IR::IROp_NZCVSelect>(Node)->Cond
                                         : IR.GetOp<IR::IROp_NZCVSelectIncrement>(Node)->Cond;
            if (ActiveCmp.has_value()) {
              const bool Fusable = ActiveCmp->IsTest ? IsFusableTestSelectCond(Cond) : IsFusableSubSelectCond(Cond);
              if (Fusable) {
                FusedNZCVSelects[OpIdx] = *ActiveCmp;
              }
              if ((Cmp1Reg && OverwritesReg(Node, Header, *Cmp1Reg)) ||
                  (Cmp2Reg && OverwritesReg(Node, Header, *Cmp2Reg))) {
                ActiveCmp.reset();
              }
            }
            break;
          }
          case IR::IROps::OP_ADDNZCV:
          case IR::IROps::OP_ADDWITHFLAGS:
          case IR::IROps::OP_ANDWITHFLAGS:
          case IR::IROps::OP_STORENZCV:
          case IR::IROps::OP_AXFLAG:
          case IR::IROps::OP_CARRYINVERT:
          case IR::IROps::OP_RMIFNZCV:
          case IR::IROps::OP_SETSMALLNZV:
          case IR::IROps::OP_CONDSUBNZCV:
          case IR::IROps::OP_CONDADDNZCV:
          case IR::IROps::OP_ADCNZCV:
          case IR::IROps::OP_SBBNZCV:
          case IR::IROps::OP_ADCWITHFLAGS:
          case IR::IROps::OP_SBBWITHFLAGS:
          case IR::IROps::OP_ADCZEROWITHFLAGS:
          case IR::IROps::OP_SHIFTFLAGS:
          case IR::IROps::OP_ROTATEFLAGS:
          case IR::IROps::OP_INVALIDATEFLAGS:
          case IR::IROps::OP_LOADMEM:
          case IR::IROps::OP_LOADMEMTSO:
          case IR::IROps::OP_WASMLOADMEM:
          case IR::IROps::OP_WASMLOADMEMTSO:
          case IR::IROps::OP_STOREMEM:
          case IR::IROps::OP_STOREMEMTSO:
          case IR::IROps::OP_DIV:
          case IR::IROps::OP_UDIV:
          case IR::IROps::OP_ATOMICSWAP:
          case IR::IROps::OP_ATOMICFETCHADD:
          case IR::IROps::OP_ATOMICFETCHSUB:
          case IR::IROps::OP_ATOMICFETCHAND:
          case IR::IROps::OP_ATOMICFETCHCLR:
          case IR::IROps::OP_ATOMICFETCHOR:
          case IR::IROps::OP_ATOMICFETCHXOR:
          case IR::IROps::OP_ATOMICFETCHNEG:
          case IR::IROps::OP_CAS:
          case IR::IROps::OP_CASPAIR:
          case IR::IROps::OP_SYSCALL:
          case IR::IROps::OP_WASMSYSCALL:
          case IR::IROps::OP_THUNK:
          case IR::IROps::OP_BREAK:
          case IR::IROps::OP_CPUID:
          case IR::IROps::OP_CALLBACKRETURN:
          case IR::IROps::OP_MEMSET:
          case IR::IROps::OP_MEMCPY:
          case IR::IROps::OP_WASMREPMEMSET32:
          case IR::IROps::OP_WASMREPMEMCPY32:
          case IR::IROps::OP_LOADCONTEXT:
          case IR::IROps::OP_LOADCONTEXTPAIR:
          case IR::IROps::OP_LOADCONTEXTINDEXED:
          case IR::IROps::OP_STORECONTEXT:
          case IR::IROps::OP_STORECONTEXTPAIR:
          case IR::IROps::OP_STORECONTEXTINDEXED:
          case IR::IROps::OP_CONTEXTCLEAR:
          case IR::IROps::OP_FCMP:
          case IR::IROps::OP_CMPPAIRZ:
          case IR::IROps::OP_RDRAND:
          case IR::IROps::OP_POP:
          case IR::IROps::OP_POPTWO:
          case IR::IROps::OP_PUSHTWO:
          case IR::IROps::OP_LOADMEMPAIR:
          case IR::IROps::OP_XGETBV:
          case IR::IROps::OP_F64SINCOS:
          case IR::IROps::OP_F80SINCOS:
            ActiveCmp.reset();
            break;
          default:
            if (ActiveCmp.has_value() &&
                ((Cmp1Reg && OverwritesReg(Node, Header, *Cmp1Reg)) ||
                 (Cmp2Reg && OverwritesReg(Node, Header, *Cmp2Reg)))) {
              ActiveCmp.reset();
            }
            break;
          }
        }
      }
      DeadFlagSkip.assign(BlockOps.size(), 0);
      DeadFlagDowngrade.assign(BlockOps.size(), 0);
      uint8_t Live = FlagBit_All;
      for (size_t Rev = BlockOps.size(); Rev-- > 0;) {
        const auto [Node, Header] = BlockOps[Rev];
        const bool IsDeferred = (DeferredTail && DeferredTail->ShouldSkip(Rev)) ||
                                (DeferredCondTail && (Rev == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Rev))) ||
                                (DeferredReturnFlags && (Rev == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Rev)));
        switch (Header->Op) {
        case IR::IROps::OP_JUMP: {
          if (!FlagsLiveIn.empty()) {
            const auto* Jump = IR.GetOp<IR::IROp_Jump>(Node);
            const int32_t Target = BlockIndexByNode.Find(Jump->TargetBlock.ID().Value);
            Live = (Target >= 0) ? FlagsLiveIn[Target] : FlagBit_All;
          } else {
            Live = FlagBit_All;
          }
          break;
        }
        case IR::IROps::OP_CONDJUMP: {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(Node);
          if (!FlagsLiveIn.empty()) {
            const int32_t TIdx = BlockIndexByNode.Find(Jump->TrueBlock.ID().Value);
            const int32_t FIdx = BlockIndexByNode.Find(Jump->FalseBlock.ID().Value);
            const uint8_t TLive = (TIdx >= 0) ? FlagsLiveIn[TIdx] : FlagBit_All;
            const uint8_t FLive = (FIdx >= 0) ? FlagsLiveIn[FIdx] : FlagBit_All;
            Live = static_cast<uint8_t>(TLive | FLive);
          } else {
            Live = FlagBit_All;
          }
          if (Jump->FromNZCV) {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        }
        case IR::IROps::OP_EXITFUNCTION:
          if (!FlagsLiveIn.empty() && InternalExitTarget[BlockIndex] >= 0) {
            Live = FlagsLiveIn[InternalExitTarget[BlockIndex]];
          } else {
            Live = FlagBit_All;
          }
          break;
        case IR::IROps::OP_BREAK:
        case IR::IROps::OP_CPUID:
        case IR::IROps::OP_CALLBACKRETURN:
        case IR::IROps::OP_SYSCALL:
        case IR::IROps::OP_WASMSYSCALL:
        case IR::IROps::OP_THUNK:
        case IR::IROps::OP_MEMSET:
        case IR::IROps::OP_MEMCPY:
        case IR::IROps::OP_WASMREPMEMSET32:
        case IR::IROps::OP_WASMREPMEMCPY32:
        case IR::IROps::OP_DIV:
        case IR::IROps::OP_UDIV:
        case IR::IROps::OP_RMWHANDLE:
        case IR::IROps::OP_LOADCONTEXTINDEXED:
        case IR::IROps::OP_STORECONTEXTINDEXED:
        case IR::IROps::OP_CONTEXTCLEAR:
          Live = FlagBit_All;
          break;
        case IR::IROps::OP_LOADCONTEXT: {
          const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
          if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size))) {
            Live = FlagBit_All;
          }
          break;
        }
        case IR::IROps::OP_LOADCONTEXTPAIR: {
          const auto* Load = IR.GetOp<IR::IROp_LoadContextPair>(Node);
          if (ContextAccessOverlapsRawFlags(Load->Offset, ContextAccessBytes(Header->Size) * 2)) {
            Live = FlagBit_All;
          }
          break;
        }
        case IR::IROps::OP_STOREAF:
          if (!IsDeferred && (Live & FlagBit_AF) == 0) {
            DeadFlagSkip[Rev] = 1;
            const auto* StoreAF = IR.GetOp<IR::IROp_StoreAF>(Node);
            if (!StoreAF->Value.IsInvalid() && !StoreAF->Value.IsImmediate()) {
              const IR::Ref ValNode = IR.GetNode(StoreAF->Value);
              if (ValNode->GetUses() == 1) {
                const size_t Limit = Rev > 32 ? Rev - 32 : 0;
                for (size_t Scan = Rev; Scan-- > Limit;) {
                  if (BlockOps[Scan].first == ValNode) {
                    const auto ScanOp = BlockOps[Scan].second->Op;
                    const bool ScanIsDeferred =
                      (DeferredTail && DeferredTail->ShouldSkip(Scan)) ||
                      (DeferredCondTail &&
                       (Scan == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Scan))) ||
                      (DeferredReturnFlags &&
                       (Scan == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Scan)));
                    if (!ScanIsDeferred && (ScanOp == IR::IROps::OP_XOR || ScanOp == IR::IROps::OP_NOT) &&
                        BlockOps[Scan].second->Size <= IR::OpSize::i64Bit) {
                      const IR::PhysicalRegister HelperDest(ValNode);
                      if (!HelperDest.IsInvalid() &&
                          (HelperDest.AsRegClass() == IR::RegClass::GPR ||
                           (HelperDest.AsRegClass() == IR::RegClass::GPRFixed && HelperDest.Reg == GuestAFRegister))) {
                        DeadFlagSkip[Scan] = 1;
                      }
                    }
                    break;
                  }
                }
              }
            }
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_AF);
          break;
        case IR::IROps::OP_STOREPF:
          if (!IsDeferred && (Live & FlagBit_PF) == 0) {
            DeadFlagSkip[Rev] = 1;
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_PF);
          break;
        case IR::IROps::OP_SUBNZCV:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            DeadFlagSkip[Rev] = 1;
            const auto* Sub = IR.GetOp<IR::IROp_SubNZCV>(Node);
            auto TrySkipFlagArg = [&](IR::OrderedNodeWrapper Arg) {
              if (Arg.IsInvalid() || Arg.IsImmediate()) {
                return;
              }
              const IR::Ref ValNode = IR.GetNode(Arg);
              if (ValNode->GetUses() != 1) {
                return;
              }
              const size_t Limit = Rev > 32 ? Rev - 32 : 0;
              for (size_t Scan = Rev; Scan-- > Limit;) {
                if (BlockOps[Scan].first == ValNode) {
                  const auto ScanOp = BlockOps[Scan].second->Op;
                  const bool ScanIsDeferred =
                    (DeferredTail && DeferredTail->ShouldSkip(Scan)) ||
                    (DeferredCondTail &&
                     (Scan == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Scan))) ||
                    (DeferredReturnFlags &&
                     (Scan == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Scan)));
                  if (!ScanIsDeferred &&
                      (ScanOp == IR::IROps::OP_MULH || ScanOp == IR::IROps::OP_UMULH ||
                       ScanOp == IR::IROps::OP_SBFE || ScanOp == IR::IROps::OP_BFE ||
                       ScanOp == IR::IROps::OP_XOR || ScanOp == IR::IROps::OP_NOT ||
                       ScanOp == IR::IROps::OP_LSHR) &&
                      BlockOps[Scan].second->Size <= IR::OpSize::i64Bit) {
                    const IR::PhysicalRegister HelperDest(ValNode);
                    if (!HelperDest.IsInvalid() &&
                        (HelperDest.AsRegClass() == IR::RegClass::GPR ||
                         HelperDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                      DeadFlagSkip[Scan] = 1;
                    }
                  }
                  break;
                }
              }
            };
            TrySkipFlagArg(Sub->Src1);
            TrySkipFlagArg(Sub->Src2);
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_NZCV);
          break;
        case IR::IROps::OP_ADDNZCV:
        case IR::IROps::OP_TESTNZ:
        case IR::IROps::OP_TESTZ:
        case IR::IROps::OP_STORENZCV:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            DeadFlagSkip[Rev] = 1;
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_NZCV);
          break;
        case IR::IROps::OP_FCMP:
          Live = static_cast<uint8_t>(Live & ~FlagBit_NZCV);
          break;
        case IR::IROps::OP_ADDWITHFLAGS:
        case IR::IROps::OP_SUBWITHFLAGS:
        case IR::IROps::OP_ANDWITHFLAGS:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            bool CanSkip = false;
            const IR::PhysicalRegister ResDest(Node);
            const bool SafeDest =
              !ResDest.IsInvalid() &&
              (ResDest.AsRegClass() == IR::RegClass::GPR ||
               (ResDest.AsRegClass() == IR::RegClass::GPRFixed && ResDest.Reg == GuestPFRegister));
            if (SafeDest) {
              const uint32_t Uses = Node->GetUses();
              if (Uses == 0) {
                CanSkip = true;
              } else if (Uses == 1) {
                const size_t ScanEnd = std::min(BlockOps.size(), Rev + 16);
                for (size_t Scan = Rev + 1; Scan < ScanEnd; ++Scan) {
                  if (!DeadFlagSkip[Scan]) {
                    continue;
                  }
                  const auto* ScanH = BlockOps[Scan].second;
                  if (ScanH->Op == IR::IROps::OP_STOREPF) {
                    const auto* PF = IR.GetOp<IR::IROp_StorePF>(BlockOps[Scan].first);
                    if (!PF->Value.IsInvalid() && !PF->Value.IsImmediate() && IR.GetNode(PF->Value) == Node) {
                      CanSkip = true;
                      break;
                    }
                  } else if (ScanH->Op == IR::IROps::OP_STOREAF) {
                    const auto* AF = IR.GetOp<IR::IROp_StoreAF>(BlockOps[Scan].first);
                    if (!AF->Value.IsInvalid() && !AF->Value.IsImmediate() && IR.GetNode(AF->Value) == Node) {
                      CanSkip = true;
                      break;
                    }
                  } else if (ScanH->Op == IR::IROps::OP_SUBNZCV || ScanH->Op == IR::IROps::OP_ADDNZCV ||
                             ScanH->Op == IR::IROps::OP_TESTNZ || ScanH->Op == IR::IROps::OP_TESTZ) {
                    const uint8_t NumArgs = IR::GetRAArgs(ScanH->Op);
                    for (uint8_t A = 0; A < NumArgs; ++A) {
                      if (!ScanH->Args[A].IsInvalid() && !ScanH->Args[A].IsImmediate() &&
                          IR.GetNode(ScanH->Args[A]) == Node) {
                        CanSkip = true;
                        break;
                      }
                    }
                    if (CanSkip) {
                      break;
                    }
                  }
                }
              }
            }
            if (CanSkip) {
              DeadFlagSkip[Rev] = 1;
            } else {
              DeadFlagDowngrade[Rev] = 1;
            }
          }
          Live = static_cast<uint8_t>(Live & ~FlagBit_NZCV);
          break;
        case IR::IROps::OP_RMIFNZCV:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            DeadFlagSkip[Rev] = 1;
            const auto* Rmif = IR.GetOp<IR::IROp_RmifNZCV>(Node);
            if (!Rmif->Src.IsInvalid() && !Rmif->Src.IsImmediate()) {
              const IR::Ref ValNode = IR.GetNode(Rmif->Src);
              if (ValNode->GetUses() == 1) {
                const size_t Limit = Rev > 32 ? Rev - 32 : 0;
                for (size_t Scan = Rev; Scan-- > Limit;) {
                  if (BlockOps[Scan].first == ValNode) {
                    const auto ScanOp = BlockOps[Scan].second->Op;
                    const bool ScanIsDeferred =
                      (DeferredTail && DeferredTail->ShouldSkip(Scan)) ||
                      (DeferredCondTail &&
                       (Scan == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(Scan))) ||
                      (DeferredReturnFlags &&
                       (Scan == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(Scan)));
                    if (!ScanIsDeferred &&
                        (ScanOp == IR::IROps::OP_XOR || ScanOp == IR::IROps::OP_NOT ||
                         ScanOp == IR::IROps::OP_LSHR || ScanOp == IR::IROps::OP_BFE) &&
                        BlockOps[Scan].second->Size <= IR::OpSize::i64Bit) {
                      const IR::PhysicalRegister HelperDest(ValNode);
                      if (!HelperDest.IsInvalid() && HelperDest.AsRegClass() == IR::RegClass::GPR) {
                        DeadFlagSkip[Scan] = 1;
                      }
                    }
                    break;
                  }
                }
              }
            }
          } else {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        case IR::IROps::OP_CARRYINVERT:
        case IR::IROps::OP_SETSMALLNZV:
        case IR::IROps::OP_CONDSUBNZCV:
        case IR::IROps::OP_CONDADDNZCV:
        case IR::IROps::OP_AXFLAG:
          if (!IsDeferred && (Live & FlagBit_NZCV) == 0) {
            DeadFlagSkip[Rev] = 1;
          } else {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        case IR::IROps::OP_CMPPAIRZ:
          Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          break;
        case IR::IROps::OP_ADCNZCV:
        case IR::IROps::OP_SBBNZCV:
        case IR::IROps::OP_ADCWITHFLAGS:
        case IR::IROps::OP_SBBWITHFLAGS:
        case IR::IROps::OP_LOADNZCV:
        case IR::IROps::OP_SELECT:
        case IR::IROps::OP_NZCVSELECT:
        case IR::IROps::OP_NZCVSELECTINCREMENT:
          if (!FusedNZCVSelects[Rev].has_value()) {
            Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          }
          break;
        case IR::IROps::OP_NZCVSELECTV:
        case IR::IROps::OP_NEG:
        case IR::IROps::OP_ADC:
        case IR::IROps::OP_SBB:
        case IR::IROps::OP_ADCZERO:
        case IR::IROps::OP_ADCZEROWITHFLAGS:
        case IR::IROps::OP_SHIFTFLAGS:
        case IR::IROps::OP_ROTATEFLAGS:
          Live = static_cast<uint8_t>(Live | FlagBit_NZCV);
          break;
        case IR::IROps::OP_LOADPF:
        case IR::IROps::OP_PARITY:
          Live = static_cast<uint8_t>(Live | FlagBit_PF);
          break;
        case IR::IROps::OP_LOADAF:
          Live = static_cast<uint8_t>(Live | FlagBit_AF);
          break;
        default:
          break;
        }
      }
    }
    std::optional<DirectJumpTableInfo> DirectJumpTable;
    if (!SelfLoopBranch && !DeferredTail && Context.NextBlockIndex.has_value() &&
        BlockDirectJumpTables[BlockIndex].has_value()) {
      DirectJumpTable = *BlockDirectJumpTables[BlockIndex];
      const uint64_t FirstPage = DirectJumpTable->TableAddr & ~WasmMemoryPageMask;
      const uint64_t LastPage =
        (DirectJumpTable->TableAddr + DirectJumpTable->TargetBlocks.size() * sizeof(uint64_t) - 1) & ~WasmMemoryPageMask;
      for (uint64_t Page = FirstPage; Page <= LastPage; Page += WasmMemoryPageSize) {
        if (std::find(ExtraCodePages.begin(), ExtraCodePages.end(), Page) == ExtraCodePages.end()) {
          ExtraCodePages.push_back(Page);
        }
      }
    }
    const auto BlockOps = BlockFullOps(BlockIndex);
    fextl::vector<uint32_t> LiveAfterGpr;
    fextl::vector<int8_t> ElideExtLoad;
    if (!CheckTF) {
      uint32_t DeferredReadGprMask = 0;
      if (DeferredTail) {
        DeferredReadGprMask |= TempGPRMaskForWrapper(IR, DeferredTail->Cmp1) |
                               TempGPRMaskForWrapper(IR, DeferredTail->Cmp2);
        for (const auto& [RN, RO] : DeferredTail->ReplayNodes) {
          DeferredReadGprMask |= ReadTempGPRMask(IR, RN, RO);
        }
      }
      if (DeferredCondTail) {
        for (size_t K = 0; K < BlockOps.size(); ++K) {
          if (K == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(K)) {
            DeferredReadGprMask |= ReadTempGPRMask(IR, BlockOps[K].first, BlockOps[K].second);
          }
        }
      }
      if (DeferredReturnFlags) {
        DeferredReadGprMask |= TempGPRMaskForWrapper(IR, DeferredReturnFlags->Src1) |
                               TempGPRMaskForWrapper(IR, DeferredReturnFlags->Src2);
        for (size_t K = 0; K < BlockOps.size(); ++K) {
          if (K == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(K)) {
            DeferredReadGprMask |= ReadTempGPRMask(IR, BlockOps[K].first, BlockOps[K].second);
          }
        }
      }
      if (DirectJumpTable) {
        DeferredReadGprMask |= TempGPRMaskForWrapper(IR, DirectJumpTable->IndexWrapper);
      }

      LiveAfterGpr.assign(BlockOps.size(), ~0u);
      uint32_t Live = (BlockIndex < TempGPRLiveOut.size() ? TempGPRLiveOut[BlockIndex] : ~0u) | DeferredReadGprMask;
      for (size_t Rev = BlockOps.size(); Rev-- > 0;) {
        LiveAfterGpr[Rev] = Live;
        if (Rev < DeadFlagSkip.size() && DeadFlagSkip[Rev]) {
          continue;
        }
        const auto [OpNode, OpHeader] = BlockOps[Rev];
        const uint32_t DefMask = DefTempGPRMask(IR, OpNode, OpHeader);
        uint32_t ReadMask = ReadTempGPRMask(IR, OpNode, OpHeader);
        if (Rev < FusedNZCVSelects.size() && FusedNZCVSelects[Rev].has_value()) {
          ReadMask |= TempGPRMaskForWrapper(IR, FusedNZCVSelects[Rev]->Cmp1) |
                      TempGPRMaskForWrapper(IR, FusedNZCVSelects[Rev]->Cmp2);
        }
        Live = (Live & ~DefMask) | ReadMask;
      }

      if (CacheExtGPR) {
        ElideExtLoad.assign(BlockOps.size(), -1);
        auto IsSafeReadWriteAliasOp = [](IR::IROps Op) noexcept {
          switch (Op) {
          case IR::IROps::OP_ADD:
          case IR::IROps::OP_SUB:
          case IR::IROps::OP_MUL:
          case IR::IROps::OP_XOR:
          case IR::IROps::OP_AND:
          case IR::IROps::OP_OR:
          case IR::IROps::OP_LSHL:
          case IR::IROps::OP_LSHR:
          case IR::IROps::OP_ASHR:
          case IR::IROps::OP_ROR:
          case IR::IROps::OP_ADDSHIFT:
          case IR::IROps::OP_SUBSHIFT:
          case IR::IROps::OP_ANDSHIFT:
          case IR::IROps::OP_ORLSHL:
          case IR::IROps::OP_ORLSHR:
          case IR::IROps::OP_XORSHIFT:
          case IR::IROps::OP_WASMADDRSCALEADD:
          case IR::IROps::OP_NOT:
          case IR::IROps::OP_NEG:
          case IR::IROps::OP_COPY:
          case IR::IROps::OP_BFE:
          case IR::IROps::OP_SBFE:
          case IR::IROps::OP_BFI:
          case IR::IROps::OP_EXTR:
          case IR::IROps::OP_WASMMADD:
          case IR::IROps::OP_WASMBITFIELDANDSHIFT:
          case IR::IROps::OP_WASMROTXOR:
          case IR::IROps::OP_WASMXORMUL:
          case IR::IROps::OP_WASMMASKALU:
          case IR::IROps::OP_WASMSHIFTALU:
          case IR::IROps::OP_WASMBITSELECT:
          case IR::IROps::OP_WASMEXTENDALU:
          case IR::IROps::OP_WASMMINMAX:
          case IR::IROps::OP_WASMABS:
          case IR::IROps::OP_WASMTHREEWAYCMP:
            return true;
          default:
            return false;
          }
        };
        for (size_t i = 0; i < BlockOps.size(); ++i) {
          const auto [Node, Header] = BlockOps[i];
          if (Header->Op != IR::IROps::OP_LOADCONTEXT) {
            continue;
          }
          if ((i < DeadFlagSkip.size() && DeadFlagSkip[i]) ||
              (DeferredTail && DeferredTail->ShouldSkip(i)) ||
              (DeferredCondTail && DeferredCondTail->ShouldSkip(i)) ||
              (DeferredReturnFlags && DeferredReturnFlags->ShouldSkip(i))) {
            continue;
          }
          const auto* Load = IR.GetOp<IR::IROp_LoadContext>(Node);
          if (Load->Class != IR::RegClass::GPR) {
            continue;
          }
          const auto ExtIdx = TryGetExtGPRIndex(Load->Offset, Header->Size);
          if (!ExtIdx.has_value()) {
            continue;
          }
          const IR::PhysicalRegister Dest(Node);
          if (Dest.AsRegClass() != IR::RegClass::GPR || Dest.Reg >= Wasm64AllocatedGPRCount) {
            continue;
          }
          const uint32_t d = Dest.Reg;
          const uint32_t BitD = uint32_t {1} << d;
          constexpr uint32_t ExtBase = offsetof(FEXCore::Core::CPUState, GuestExt.ExtGPR[0]);
          const uint32_t TargetOff = ExtBase + (*ExtIdx) * 8u;
          auto ClobbersExtIdx = [&](IR::Ref OpNode, const IR::IROp_Header* OpHeader) noexcept {
            switch (OpHeader->Op) {
            case IR::IROps::OP_STORECONTEXT: {
              const auto* Store = IR.GetOp<IR::IROp_StoreContext>(OpNode);
              const uint32_t Bytes = ContextAccessBytes(OpHeader->Size);
              return Store->Offset < TargetOff + 8u && Store->Offset + Bytes > TargetOff;
            }
            case IR::IROps::OP_STORECONTEXTPAIR:
            case IR::IROps::OP_STORECONTEXTINDEXED:
            case IR::IROps::OP_CONTEXTCLEAR:
            case IR::IROps::OP_SYSCALL:
            case IR::IROps::OP_WASMSYSCALL:
            case IR::IROps::OP_THUNK:
            case IR::IROps::OP_BREAK:
            case IR::IROps::OP_CPUID:
            case IR::IROps::OP_XGETBV:
            case IR::IROps::OP_CALLBACKRETURN:
            case IR::IROps::OP_THREADREMOVECODEENTRY:
            case IR::IROps::OP_EXITFUNCTION:
              return true;
            default:
              return false;
            }
          };

          bool ExtClobbered = false;
          bool Killed = false;
          bool Safe = true;
          for (size_t j = i + 1; j < BlockOps.size(); ++j) {
            if (j < DeadFlagSkip.size() && DeadFlagSkip[j]) {
              continue;
            }
            const auto [OpNode, OpHeader] = BlockOps[j];
            const bool ReadsD = (ReadTempGPRMask(IR, OpNode, OpHeader) & BitD) != 0;
            const bool DefsD = (DefTempGPRMask(IR, OpNode, OpHeader) & BitD) != 0;
            if (ReadsD && ExtClobbered) {
              Safe = false;
              break;
            }
            if (DefsD) {
              if (ReadsD && !IsSafeReadWriteAliasOp(OpHeader->Op)) {
                Safe = false;
                break;
              }
              Killed = true;
              break;
            }
            if (ClobbersExtIdx(OpNode, OpHeader)) {
              if (ReadsD && OpHeader->Op != IR::IROps::OP_STORECONTEXT) {
                Safe = false;
                break;
              }
              ExtClobbered = true;
            }
          }
          if (Safe) {
            if ((DeferredReadGprMask & BitD) != 0) {
              if (Killed || ExtClobbered) {
                Safe = false;
              }
            } else if (!Killed) {
              const uint32_t OutMask = BlockIndex < TempGPRLiveOut.size() ? TempGPRLiveOut[BlockIndex] : ~0u;
              if ((OutMask & BitD) != 0) {
                Safe = false;
              }
            }
          }
          if (Safe) {
            ElideExtLoad[i] = static_cast<int8_t>(*ExtIdx);
          }
        }
      }
    }
    std::array<IR::Ref, 4> CoalescedNTConsumed {};
    uint32_t CoalescedNTCount = 0;
    auto EmitBlockOp = [&](size_t CurOpIndex, IR::Ref CodeNode, const IR::IROp_Header* IROp) -> bool {
      for (uint32_t I = 1; I < CoalescedNTCount; ++I) {
        if (CoalescedNTConsumed[I] == CodeNode) {
          return true;
        }
      }
      if (Context.SawTerminator) {
        // FEX may append unreachable fallback operations after a terminator.
        // Ignore only the tail of this block; later blocks still compile.
        return false;
      }
      if (DeferredTail && DeferredTail->ShouldSkip(CurOpIndex)) {
        return true;
      }
      auto EmitReplayMask = [&](const fextl::vector<std::pair<IR::Ref, const IR::IROp_Header*>>& Nodes, uint8_t Mask) {
        if (Mask == 0) {
          return;
        }
        for (const auto& [ReplayNode, ReplayOp] : Nodes) {
          switch (ReplayOp->Op) {
          case IR::IROps::OP_XOR:
            if ((Mask & FlagBit_AF) != 0) Context.Op_Bitwise(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_NOT:
            if ((Mask & FlagBit_AF) != 0) Context.Op_Not(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_STOREAF:
            if ((Mask & FlagBit_AF) != 0) Context.Op_StoreFlag(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_SUBWITHFLAGS:
          case IR::IROps::OP_ADDWITHFLAGS:
            if ((Mask & FlagBit_NZCV) != 0) {
              Context.Op_AddSubFlags(ReplayNode, ReplayOp);
            } else if ((Mask & FlagBit_PF) != 0) {
              Context.Op_AddSubNoFlags(ReplayNode, ReplayOp);
            }
            break;
          case IR::IROps::OP_SUBNZCV:
          case IR::IROps::OP_ADDNZCV:
            if ((Mask & FlagBit_NZCV) != 0) Context.Op_AddSubFlags(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_TESTNZ:
          case IR::IROps::OP_TESTZ:
            if ((Mask & FlagBit_NZCV) != 0) Context.Op_TestFlags(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_ANDWITHFLAGS:
            if ((Mask & FlagBit_NZCV) != 0) {
              Context.Op_AndWithFlags(ReplayNode, ReplayOp);
            } else if ((Mask & FlagBit_PF) != 0) {
              Context.Op_AndNoFlags(ReplayNode, ReplayOp);
            }
            break;
          case IR::IROps::OP_STOREPF:
            if ((Mask & FlagBit_PF) != 0) Context.Op_StoreFlag(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_CARRYINVERT:
            if ((Mask & FlagBit_NZCV) != 0) Context.Op_CarryArithmetic(ReplayNode, ReplayOp);
            break;
          case IR::IROps::OP_CONDSUBNZCV:
            if ((Mask & FlagBit_NZCV) != 0) EmitConditionalFlags(Context, ReplayNode, ReplayOp);
            break;
          default:
            Require(false, "Wasm64 unexpected deferred condjump replay op {}", IR::GetName(ReplayOp->Op));
          }
        }
      };
      if (DeferredCondTail && CurOpIndex == DeferredCondTail->TriggerIdx) {
        if (DeferredCondTail->Kind == DeferredCondJumpTail::CompareKind::SubCondSub) {
          IR::IROp_CondJump GateSynthetic = *IR.GetOp<IR::IROp_CondJump>(DeferredCondTail->CondJumpNode);
          GateSynthetic.FromNZCV = false;
          GateSynthetic.CompareSize = DeferredCondTail->FirstCompareSize;
          GateSynthetic.Cmp1 = DeferredCondTail->FirstCmp1;
          GateSynthetic.Cmp2 = DeferredCondTail->FirstCmp2;
          GateSynthetic.Cond = DeferredCondTail->GateCond;
          EmitCondJumpCondition(Function, IR, &GateSynthetic, GuestEntry);
          if (DeferredCondTail->FallbackCondResult) {
            Function.I32Eqz();
          }

          IR::IROp_CondJump SubSynthetic = *IR.GetOp<IR::IROp_CondJump>(DeferredCondTail->CondJumpNode);
          SubSynthetic.FromNZCV = false;
          SubSynthetic.CompareSize = DeferredCondTail->CompareSize;
          SubSynthetic.Cmp1 = DeferredCondTail->Cmp1;
          SubSynthetic.Cmp2 = DeferredCondTail->Cmp2;
          SubSynthetic.Cond = DeferredCondTail->EffectiveCond;
          EmitCondJumpCondition(Function, IR, &SubSynthetic, GuestEntry);

          if (DeferredCondTail->FallbackCondResult) {
            Function.I32Or();
          } else {
            Function.I32And();
          }
        } else if (DeferredCondTail->Kind == DeferredCondJumpTail::CompareKind::Sub) {
          IR::IROp_CondJump Synthetic = *IR.GetOp<IR::IROp_CondJump>(DeferredCondTail->CondJumpNode);
          Synthetic.FromNZCV = false;
          Synthetic.CompareSize = DeferredCondTail->CompareSize;
          Synthetic.Cmp1 = DeferredCondTail->Cmp1;
          Synthetic.Cmp2 = DeferredCondTail->Cmp2;
          Synthetic.Cond = DeferredCondTail->EffectiveCond;

          EmitCondJumpCondition(Function, IR, &Synthetic, GuestEntry, false, true);
        } else if (DeferredCondTail->Kind == DeferredCondJumpTail::CompareKind::Add) {
          const uint32_t Width = IR::OpSizeAsBits(DeferredCondTail->CompareSize);
          const auto Cond = DeferredCondTail->EffectiveCond;
          if (Width == 32) {
            if (Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ ||
                Cond == IR::CondClass::MI || Cond == IR::CondClass::PL) {
              EmitI32Value(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
              EmitI32Value(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I32Add();
              switch (Cond) {
              case IR::CondClass::EQ: Function.I32Eqz(); break;
              case IR::CondClass::NEQ:
                Function.I32Const(0);
                Function.I32Ne();
                break;
              case IR::CondClass::MI:
                Function.I32Const(0);
                Function.I32LtS();
                break;
              case IR::CondClass::PL:
                Function.I32Const(0);
                Function.I32GeS();
                break;
              default: break;
              }
            } else {
              EmitI32Value(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
              Function.I64ExtendI32U();
              Function.LocalTee(WasmScratchLocal0);
              Function.I32WrapI64();
              EmitI32Value(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I32Add();
              if (Cond == IR::CondClass::UGT || Cond == IR::CondClass::ULE) {
                Function.I64ExtendI32U();
                Function.LocalTee(WasmScratchLocal1);
                Function.I32WrapI64();
              }
              Function.LocalGet(WasmScratchLocal0);
              Function.I32WrapI64();
              switch (Cond) {
              case IR::CondClass::UGE: Function.I32LtU(); break;
              case IR::CondClass::ULT: Function.I32GeU(); break;
              case IR::CondClass::UGT:
                Function.I32LtU();
                Function.LocalGet(WasmScratchLocal1);
                Function.I32WrapI64();
                Function.I32Const(0);
                Function.I32Ne();
                Function.I32And();
                break;
              case IR::CondClass::ULE:
                Function.I32GeU();
                Function.LocalGet(WasmScratchLocal1);
                Function.I32WrapI64();
                Function.I32Eqz();
                Function.I32Or();
                break;
              default:
                Require(false, "Wasm64 unexpected deferred add32 cond {}", static_cast<uint32_t>(Cond));
                break;
              }
            }
          } else {
            if (Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ ||
                Cond == IR::CondClass::MI || Cond == IR::CondClass::PL) {
              EmitValue(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
              EmitValue(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I64Add();
              switch (Cond) {
              case IR::CondClass::EQ: Function.I64Eqz(); break;
              case IR::CondClass::NEQ:
                Function.I64Const(0);
                Function.I64Ne();
                break;
              case IR::CondClass::MI:
                Function.I64Const(0);
                Function.I64LtS();
                break;
              case IR::CondClass::PL:
                Function.I64Const(0);
                Function.I64GeS();
                break;
              default: break;
              }
            } else {
              EmitValue(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
              Function.LocalTee(WasmScratchLocal0);
              EmitValue(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I64Add();
              if (Cond == IR::CondClass::UGT || Cond == IR::CondClass::ULE) {
                Function.LocalTee(WasmScratchLocal1);
              }
              Function.LocalGet(WasmScratchLocal0);
              switch (Cond) {
              case IR::CondClass::UGE: Function.I64LtU(); break;
              case IR::CondClass::ULT: Function.I64GeU(); break;
              case IR::CondClass::UGT:
                Function.I64LtU();
                Function.LocalGet(WasmScratchLocal1);
                Function.I64Const(0);
                Function.I64Ne();
                Function.I32And();
                break;
              case IR::CondClass::ULE:
                Function.I64GeU();
                Function.LocalGet(WasmScratchLocal1);
                Function.I64Eqz();
                Function.I32Or();
                break;
              default:
                Require(false, "Wasm64 unexpected deferred add64 cond {}", static_cast<uint32_t>(Cond));
                break;
              }
            }
          }
        } else {
          const uint32_t Width = IR::OpSizeAsBits(DeferredCondTail->CompareSize);
          const auto Cond = DeferredCondTail->EffectiveCond;
          const bool Same = IsSameOperand(DeferredCondTail->Cmp1, DeferredCondTail->Cmp2);
          if (Width == 32) {
            EmitI32Value(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
            if (!Same) {
              EmitI32Value(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I32And();
            }
            switch (Cond) {
            case IR::CondClass::EQ: Function.I32Eqz(); break;
            case IR::CondClass::NEQ:
              Function.I32Const(0);
              Function.I32Ne();
              break;
            case IR::CondClass::MI:
            case IR::CondClass::SLT:
              Function.I32Const(0);
              Function.I32LtS();
              break;
            case IR::CondClass::PL:
            case IR::CondClass::SGE:
              Function.I32Const(0);
              Function.I32GeS();
              break;
            case IR::CondClass::SLE:
              Function.I32Const(0);
              Function.I32LeS();
              break;
            case IR::CondClass::SGT:
              Function.I32Const(0);
              Function.I32GtS();
              break;
            default:
              Require(false, "Wasm64 unexpected deferred test32 cond {}", static_cast<uint32_t>(Cond));
              break;
            }
          } else {
            EmitValue(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
            if (!Same) {
              EmitValue(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
              Function.I64And();
            }
            if (Width < 64) {
              if (Cond == IR::CondClass::EQ || Cond == IR::CondClass::NEQ) {
                Function.I64Const(static_cast<int64_t>((uint64_t {1} << Width) - 1));
                Function.I64And();
              } else {
                Function.I64Const(64 - Width);
                Function.I64Shl();
              }
            }
            switch (Cond) {
            case IR::CondClass::EQ: Function.I64Eqz(); break;
            case IR::CondClass::NEQ:
              Function.I64Const(0);
              Function.I64Ne();
              break;
            case IR::CondClass::MI:
            case IR::CondClass::SLT:
              Function.I64Const(0);
              Function.I64LtS();
              break;
            case IR::CondClass::PL:
            case IR::CondClass::SGE:
              Function.I64Const(0);
              Function.I64GeS();
              break;
            case IR::CondClass::SLE:
              Function.I64Const(0);
              Function.I64LeS();
              break;
            case IR::CondClass::SGT:
              Function.I64Const(0);
              Function.I64GtS();
              break;
            default:
              Require(false, "Wasm64 unexpected deferred test64 cond {}", static_cast<uint32_t>(Cond));
              break;
            }
          }
        }
        Function.I64ExtendI32U();
        Function.LocalSet(WasmMemoryResultLocal);

        const uint8_t TMask = DeferredCondTail->ReplayMaskOnTrue;
        const uint8_t FMask = DeferredCondTail->ReplayMaskOnFalse;
        const uint8_t TDefer = DeferredCondTail->DeferExtRetOnTrue;
        const uint8_t FDefer = DeferredCondTail->DeferExtRetOnFalse;
        auto EmitDeferExtRet = [&](uint8_t Kind) {
          if (Kind == 0) {
            return;
          }
          EmitValue(Function, IR, DeferredCondTail->Cmp1, GuestEntry);
          Function.LocalSet(WasmDeferredRetSrc1Local);
          EmitValue(Function, IR, DeferredCondTail->Cmp2, GuestEntry);
          Function.LocalSet(WasmDeferredRetSrc2Local);
          Function.I64Const(static_cast<int64_t>(Kind));
          Function.LocalSet(WasmDeferredRetKindLocal);
        };
        auto EmitCompareNoFlags = [&]() {
          if (DeferredCondTail->CompareOp->Op == IR::IROps::OP_ANDWITHFLAGS) {
            Context.Op_AndNoFlags(DeferredCondTail->CompareNode, DeferredCondTail->CompareOp);
          } else {
            Context.Op_AddSubNoFlags(DeferredCondTail->CompareNode, DeferredCondTail->CompareOp);
          }
        };
        auto EmitNoFlagsIfNeeded = [&](uint8_t Mask) {
          if (DeferredCondTail->EmitCompareNoFlagsOnDeadNZCV && (Mask & (FlagBit_NZCV | FlagBit_PF)) == 0) {
            EmitCompareNoFlags();
          }
        };
        if (TMask == FMask && TDefer == FDefer) {
          EmitReplayMask(DeferredCondTail->ReplayNodes, TMask);
          EmitNoFlagsIfNeeded(TMask);
          if (TDefer == 0 && (TMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(TDefer);
        } else if ((TMask != 0 || TDefer != 0) && FMask == 0 && FDefer == 0) {
          Function.LocalGet(WasmMemoryResultLocal);
          Function.I32WrapI64();
          Function.If();
          EmitReplayMask(DeferredCondTail->ReplayNodes, TMask);
          EmitNoFlagsIfNeeded(TMask);
          if (TDefer == 0 && (TMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(TDefer);
          if (DeferredCondTail->EmitCompareNoFlagsOnDeadNZCV) {
            Function.Else();
            EmitCompareNoFlags();
          }
          Function.End();
        } else if (TMask == 0 && TDefer == 0 && (FMask != 0 || FDefer != 0)) {
          Function.LocalGet(WasmMemoryResultLocal);
          Function.I32WrapI64();
          Function.I32Eqz();
          Function.If();
          EmitReplayMask(DeferredCondTail->ReplayNodes, FMask);
          EmitNoFlagsIfNeeded(FMask);
          if (FDefer == 0 && (FMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(FDefer);
          if (DeferredCondTail->EmitCompareNoFlagsOnDeadNZCV) {
            Function.Else();
            EmitCompareNoFlags();
          }
          Function.End();
        } else {
          Function.LocalGet(WasmMemoryResultLocal);
          Function.I32WrapI64();
          Function.If();
          EmitReplayMask(DeferredCondTail->ReplayNodes, TMask);
          EmitNoFlagsIfNeeded(TMask);
          if (TDefer == 0 && (TMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(TDefer);
          Function.Else();
          EmitReplayMask(DeferredCondTail->ReplayNodes, FMask);
          EmitNoFlagsIfNeeded(FMask);
          if (FDefer == 0 && (FMask & FlagBit_NZCV) != 0 && Context.RegionDeferredExtRetFlagKinds != 0) {
            Function.I64Const(0);
            Function.LocalSet(WasmDeferredRetKindLocal);
          }
          EmitDeferExtRet(FDefer);
          Function.End();
        }
        return true;
      }
      if (DeferredCondTail && DeferredCondTail->ShouldSkip(CurOpIndex)) {
        return true;
      }
      if (DeferredReturnFlags && DeferredReturnFlags->ShouldSkip(CurOpIndex)) {
        return true;
      }
      if (DeferredReturnFlags && CurOpIndex == DeferredReturnFlags->AluIdx) {
        if (DeferredReturnFlags->AluSize == IR::OpSize::i32Bit) {
          EmitValue(Function, IR, DeferredReturnFlags->Src1, GuestEntry);
          Function.LocalTee(WasmDeferredRetSrc1Local);
          Function.I32WrapI64();
          EmitValue(Function, IR, DeferredReturnFlags->Src2, GuestEntry);
          Function.LocalTee(WasmDeferredRetSrc2Local);
          Function.I32WrapI64();
          if (DeferredReturnFlags->State.IsSub) {
            Function.I32Sub();
          } else {
            Function.I32Add();
          }
          Function.I64ExtendI32U();
        } else {
          EmitValue(Function, IR, DeferredReturnFlags->Src1, GuestEntry);
          Function.LocalTee(WasmDeferredRetSrc1Local);
          EmitValue(Function, IR, DeferredReturnFlags->Src2, GuestEntry);
          Function.LocalTee(WasmDeferredRetSrc2Local);
          if (DeferredReturnFlags->State.IsSub) {
            Function.I64Sub();
          } else {
            Function.I64Add();
          }
          NormalizeIntegerTop(Function, DeferredReturnFlags->AluSize);
        }
        Function.LocalSet(LocalForRegister(DeferredReturnFlags->DestReg));
        Context.ActiveDeferredReturnFlags = DeferredReturnFlags->State;
        if (Context.RegionDeferredExtRetFlagKinds != 0) {
          Function.I64Const(0);
          Function.LocalSet(WasmDeferredRetKindLocal);
        }
        return true;
      }
      if (CurOpIndex < DeadFlagSkip.size() && DeadFlagSkip[CurOpIndex]) {
        return true;
      }
      if (DirectJumpTable && CurOpIndex == DirectJumpTable->TriggerIdx && Context.Span.Next == Context.Span.Count) {
        constexpr uint32_t kJumpTableMissBlock = std::numeric_limits<uint32_t>::max();
        if (Context.PendingGuestRIP) {
          Context.EmitPendingGuestRIP();
          Context.PendingGuestRIP = false;
        }
        auto EmitNormalizedJTIndex = [&]() {
          EmitValue(Function, IR, DirectJumpTable->IndexWrapper, GuestEntry);
          if (!DirectJumpTable->IndexWrapper.IsImmediate() &&
              IR.GetOp<IR::IROp_Header>(DirectJumpTable->IndexWrapper)->Size == IR::OpSize::i32Bit) {
            NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
          }
        };
        fextl::vector<uint32_t> BackwardTargets;
        for (const uint32_t TargetBlock : DirectJumpTable->TargetBlocks) {
          if (TargetBlock != kJumpTableMissBlock && TargetBlock < *Context.NextBlockIndex &&
              std::find(BackwardTargets.begin(), BackwardTargets.end(), TargetBlock) == BackwardTargets.end()) {
            BackwardTargets.push_back(TargetBlock);
          }
        }
        if (DirectJumpTable->ProvenInBounds) {
          const bool HasMiss =
            std::find(DirectJumpTable->TargetBlocks.begin(), DirectJumpTable->TargetBlocks.end(), kJumpTableMissBlock) !=
            DirectJumpTable->TargetBlocks.end();
          uint32_t MissDepthBase = 0;
          if (HasMiss) {
            Function.Block();
            MissDepthBase = Function.CurrentControlDepth();
          }
          for (size_t b = 0; b < BackwardTargets.size(); ++b) {
            Function.Block();
          }
          const uint32_t TopDepth = Function.CurrentControlDepth();
          const uint32_t BaseForwardDepth = TopDepth - Context.BlockBodyDepth;
          const uint32_t MissExitDepth = HasMiss ? (TopDepth - MissDepthBase) : 0;
          fextl::vector<uint32_t> TableDepths;
          TableDepths.reserve(DirectJumpTable->TargetBlocks.size());
          for (const uint32_t TargetBlock : DirectJumpTable->TargetBlocks) {
            if (TargetBlock == kJumpTableMissBlock) {
              TableDepths.push_back(MissExitDepth);
            } else if (TargetBlock >= *Context.NextBlockIndex) {
              TableDepths.push_back(BaseForwardDepth + (TargetBlock - *Context.NextBlockIndex));
            } else {
              const auto It = std::find(BackwardTargets.begin(), BackwardTargets.end(), TargetBlock);
              TableDepths.push_back(static_cast<uint32_t>(It - BackwardTargets.begin()));
            }
          }
          EmitNormalizedJTIndex();
          Function.I32WrapI64();
          Require(Function.BrTable(std::span<const uint32_t> {TableDepths.data(), TableDepths.size() - 1},
                                   TableDepths.back()),
                  "Wasm64 could not encode proven-in-bounds direct jump-table br_table");
          for (size_t b = 0; b < BackwardTargets.size(); ++b) {
            Function.End();
            Function.I64Const(BackwardTargets[b]);
            Function.LocalSet(WasmBlockIndexLocal);
            Require(Function.Br(Function.CurrentControlDepth() - Context.DispatchLoopDepth),
                    "Wasm64 could not branch from direct jump-table trampoline to dispatcher");
          }
          if (HasMiss) {
            Function.End();
            if (DirectJumpTable->MissReplayMask != 0) {
              EmitReplayMask(DirectJumpTable->MissReplayNodes, DirectJumpTable->MissReplayMask);
            }
            // Fall through to lower TriggerIdx..OP_EXITFUNCTION on the cold miss path.
          } else {
            Context.SawTerminator = true;
            return false;
          }
        } else {
          EmitNormalizedJTIndex();
          Function.I64Const(static_cast<int64_t>(DirectJumpTable->TargetBlocks.size()));
          Function.I64LtU();
          Function.IfLikely();
          const uint32_t IfDepth = Function.CurrentControlDepth();
          for (size_t b = 0; b < BackwardTargets.size(); ++b) {
            Function.Block();
          }
          const uint32_t TopDepth = Function.CurrentControlDepth();
          const uint32_t MissIfExitDepth = TopDepth - IfDepth;
          const uint32_t BaseForwardDepth = TopDepth - Context.BlockBodyDepth;
          fextl::vector<uint32_t> TableDepths;
          TableDepths.reserve(DirectJumpTable->TargetBlocks.size());
          for (const uint32_t TargetBlock : DirectJumpTable->TargetBlocks) {
            if (TargetBlock == kJumpTableMissBlock) {
              TableDepths.push_back(MissIfExitDepth);
            } else if (TargetBlock >= *Context.NextBlockIndex) {
              TableDepths.push_back(BaseForwardDepth + (TargetBlock - *Context.NextBlockIndex));
            } else {
              const auto It = std::find(BackwardTargets.begin(), BackwardTargets.end(), TargetBlock);
              TableDepths.push_back(static_cast<uint32_t>(It - BackwardTargets.begin()));
            }
          }
          EmitNormalizedJTIndex();
          Function.I32WrapI64();
          Require(Function.BrTable(std::span<const uint32_t> {TableDepths}, MissIfExitDepth),
                  "Wasm64 could not encode direct jump-table br_table");
          for (size_t b = 0; b < BackwardTargets.size(); ++b) {
            Function.End();
            Function.I64Const(BackwardTargets[b]);
            Function.LocalSet(WasmBlockIndexLocal);
            Require(Function.Br(Function.CurrentControlDepth() - Context.DispatchLoopDepth),
                    "Wasm64 could not branch from direct jump-table trampoline to dispatcher");
          }
          Function.End();
        }
      }
      if (Context.SkipStackPushUntil != nullptr) {
        if (CodeNode == Context.SkipStackPushUntil) {
          Context.SkipStackPushUntil = nullptr;
        }
        if (IROp->Op == IR::IROps::OP_GUESTOPCODE) {
          const auto* Marker = IR.GetOp<IR::IROp_GuestOpcode>(CodeNode);
          Require(Marker != nullptr, "Wasm64 GuestOpcode marker missing payload");
          Context.CurrentGuestRIP = ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Marker->GuestEntryOffset));
          Context.PendingGuestRIP = true;
        }
        return true;
      }

      // Keep only the last marker across register-only work. Ordinary loads
      // and stores materialize the marker in their fault arm. Flush before
      // every other operation, including all branches into internal blocks
      // that may inherit the active instruction from an earlier block.
      if (Context.PendingGuestRIP && !IsRegisterOnlyOp(IROp->Op)) {
        const bool SkippingPop =
          Context.SkipStackPopOps > 0 && (IROp->Op == IR::IROps::OP_POP || IROp->Op == IR::IROps::OP_POPTWO);
        if (!SkippingPop) {
          switch (IROp->Op) {
          case IR::IROps::OP_BEGINBLOCK:
          case IR::IROps::OP_ENDBLOCK:
          case IR::IROps::OP_GUESTOPCODE:
          case IR::IROps::OP_INVALIDATEFLAGS:
          case IR::IROps::OP_LOADMEM:
          case IR::IROps::OP_LOADMEMTSO:
          case IR::IROps::OP_WASMLOADMEM:
          case IR::IROps::OP_WASMLOADMEMTSO:
          case IR::IROps::OP_STOREMEM:
          case IR::IROps::OP_STOREMEMTSO: break;
          case IR::IROps::OP_JUMP:
          case IR::IROps::OP_CONDJUMP:
          case IR::IROps::OP_EXITFUNCTION:
            if (SystemImports.DirectFlatGuestMemory && !CheckTF) {
              break;
            }
            Context.EmitPendingGuestRIP();
            Context.PendingGuestRIP = false;
            break;
          case IR::IROps::OP_LOADCONTEXT:
          case IR::IROps::OP_STORECONTEXT:
          case IR::IROps::OP_LOADCONTEXTPAIR:
          case IR::IROps::OP_STORECONTEXTPAIR:
          case IR::IROps::OP_LOADREGISTER:
          case IR::IROps::OP_STOREREGISTER:
          case IR::IROps::OP_SPILLREGISTER:
          case IR::IROps::OP_FILLREGISTER:
          case IR::IROps::OP_COPY:
          case IR::IROps::OP_CONDADDNZCV:
          case IR::IROps::OP_CONDSUBNZCV:
          case IR::IROps::OP_NZCVSELECTINCREMENT:
          case IR::IROps::OP_NZCVSELECTV:
          case IR::IROps::OP_VMOV:
          case IR::IROps::OP_VECTORIMM:
          case IR::IROps::OP_VADD:
          case IR::IROps::OP_VSUB:
          case IR::IROps::OP_VMUL:
          case IR::IROps::OP_VAND:
          case IR::IROps::OP_VANDN:
          case IR::IROps::OP_VOR:
          case IR::IROps::OP_VORN:
          case IR::IROps::OP_VNOT:
          case IR::IROps::OP_VBSL:
          case IR::IROps::OP_VXOR:
          case IR::IROps::OP_VFADD:
          case IR::IROps::OP_VFSUB:
          case IR::IROps::OP_VFMUL:
          case IR::IROps::OP_VFDIV:
          case IR::IROps::OP_WASMVECTORFLOATMULADD:
          case IR::IROps::OP_VFSQRT:
          case IR::IROps::OP_VFABS:
          case IR::IROps::OP_VFNEG:
          case IR::IROps::OP_VFCOPYSIGN:
          case IR::IROps::OP_VEXTRACTTOGPR:
          case IR::IROps::OP_VCASTFROMGPR:
          case IR::IROps::OP_VDUPFROMGPR:
          case IR::IROps::OP_VINSGPR:
          case IR::IROps::OP_VINSELEMENT:
          case IR::IROps::OP_VDUPELEMENT:
          case IR::IROps::OP_VSIGNBITMASK:
          case IR::IROps::OP_VSTOFVECTORINSERT:
          case IR::IROps::OP_FLOAT_FROMGPR_S:
          case IR::IROps::OP_VLOADTWOGPRS:
          case IR::IROps::OP_VSXTL:
          case IR::IROps::OP_VSXTL2:
          case IR::IROps::OP_VUXTL:
          case IR::IROps::OP_VUXTL2:
          case IR::IROps::OP_VCMPEQ:
          case IR::IROps::OP_VCMPEQZ:
          case IR::IROps::OP_VCMPGTZ:
          case IR::IROps::OP_VCMPLTZ:
          case IR::IROps::OP_VCMPGT:
          case IR::IROps::OP_VUMIN:
          case IR::IROps::OP_VUMAX:
          case IR::IROps::OP_VSMIN:
          case IR::IROps::OP_VSMAX:
          case IR::IROps::OP_VADDP:
          case IR::IROps::OP_VUSHL:
          case IR::IROps::OP_VUSHR:
          case IR::IROps::OP_VSSHR:
          case IR::IROps::OP_VUSHRNI:
          case IR::IROps::OP_VUSHRNI2:
          case IR::IROps::OP_VUMULL:
          case IR::IROps::OP_VSMULL:
          case IR::IROps::OP_VUMULL2:
          case IR::IROps::OP_VSMULL2:
          case IR::IROps::OP_VNEG:
          case IR::IROps::OP_VABS:
          case IR::IROps::OP_VUSHRSWIDE:
          case IR::IROps::OP_VUSHLSWIDE:
          case IR::IROps::OP_VSSHRSWIDE:
          case IR::IROps::OP_VECTOR_STOF:
          case IR::IROps::OP_VECTOR_FTOS:
          case IR::IROps::OP_VECTOR_FTOZS:
          case IR::IROps::OP_VECTOR_F64TOI32:
          case IR::IROps::OP_FLOAT_FTOF:
          case IR::IROps::OP_VZIP:
          case IR::IROps::OP_VZIP2:
          case IR::IROps::OP_VUNZIP:
          case IR::IROps::OP_VUNZIP2:
          case IR::IROps::OP_VTRN:
          case IR::IROps::OP_VTRN2:
          case IR::IROps::OP_VREV32:
          case IR::IROps::OP_VREV64:
          case IR::IROps::OP_VTBL1:
          case IR::IROps::OP_VTBL2:
          case IR::IROps::OP_VTBX1:
          case IR::IROps::OP_VFADDSCALARINSERT:
          case IR::IROps::OP_VFSUBSCALARINSERT:
          case IR::IROps::OP_WASMFLOATMULADD:
          case IR::IROps::OP_VFMULSCALARINSERT:
          case IR::IROps::OP_VFDIVSCALARINSERT:
          case IR::IROps::OP_VFSQRTSCALARINSERT:
          case IR::IROps::OP_VFTOFSCALARINSERT:
          case IR::IROps::OP_VFTOISCALARINSERT:
            if (!CheckTF) {
              break;
            }
            Context.EmitPendingGuestRIP();
            Context.PendingGuestRIP = false;
            break;
          default:
            Context.EmitPendingGuestRIP();
            Context.PendingGuestRIP = false;
            break;
          }
        }
      }

      if (Context.VerifiedAlign16BaseKey != 0) {
        const auto Op = IROp->Op;
        const bool PreserveAlign =
          Op == IR::IROps::OP_VSTORENONTEMPORAL || Op == IR::IROps::OP_GUESTOPCODE ||
          Op == IR::IROps::OP_CONSTANT || Op == IR::IROps::OP_INLINECONSTANT ||
          Op == IR::IROps::OP_PREFETCH ||
          ((Op == IR::IROps::OP_ADD || Op == IR::IROps::OP_COPY) &&
           IR::PhysicalRegister(CodeNode).Raw != Context.VerifiedAlign16BaseKey);
        if (!PreserveAlign) {
          Context.VerifiedAlign16BaseKey = 0;
        }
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
        Context.CurrentGuestRIP = ResolveSignedGuestOffset(GuestEntry, static_cast<uint32_t>(Marker->GuestEntryOffset));
        Context.PendingGuestRIP = true;
        break;
      }
      case IR::IROps::OP_INLINECONSTANT:
      case IR::IROps::OP_INLINEENTRYPOINTOFFSET: break;
      case IR::IROps::OP_CONSTANT: Context.Op_Constant(CodeNode, IROp); break;
      case IR::IROps::OP_ENTRYPOINTOFFSET: Context.Op_EntrypointOffset(CodeNode, IROp); break;
      case IR::IROps::OP_NZCVSELECT:
      case IR::IROps::OP_NZCVSELECTINCREMENT:
        Context.ActiveFusedNZCVSelect =
          (CurOpIndex < FusedNZCVSelects.size() && FusedNZCVSelects[CurOpIndex].has_value())
            ? &*FusedNZCVSelects[CurOpIndex]
            : nullptr;
        Context.Op_ConditionalSelect(CodeNode, IROp);
        Context.ActiveFusedNZCVSelect = nullptr;
        break;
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
          const auto* Store = IR.GetOp<IR::IROp_StoreRegister>(CodeNode);
          const uint32_t SrcMask = TempGPRMaskForWrapper(IR, Store->Value);
          Context.CurrentStoreValueDeadAfterOp =
            !CheckTF && SrcMask != 0 && CurOpIndex < LiveAfterGpr.size() &&
            (LiveAfterGpr[CurOpIndex] & SrcMask) == 0;
          Context.Op_StoreRegister(CodeNode, IROp);
          Context.CurrentStoreValueDeadAfterOp = false;
        }
        break;
      case IR::IROps::OP_STOREPF:
      case IR::IROps::OP_STOREAF: Context.Op_StoreFlag(CodeNode, IROp); break;
      case IR::IROps::OP_LOADCONTEXTPAIR:
      case IR::IROps::OP_STORECONTEXTPAIR: EmitContextPair(Context, CodeNode, IROp); break;
      case IR::IROps::OP_LOADCONTEXT:
        if (IR.GetOp<IR::IROp_LoadContext>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else if (CurOpIndex < ElideExtLoad.size() && ElideExtLoad[CurOpIndex] >= 0) {
          Function.SetLocalReadAlias(LocalForRegister(IR::PhysicalRegister(CodeNode)),
                                     WasmExtGPRLocalBase + static_cast<uint32_t>(ElideExtLoad[CurOpIndex]));
        } else {
          Context.Op_LoadContext(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_STORECONTEXT:
        if (IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Class == IR::RegClass::FPR) {
          Context.Op_Vector(CodeNode, IROp);
        } else if (DeferredSyscallRipStoreIdx && CurOpIndex == *DeferredSyscallRipStoreIdx) {
          uint64_t RipVal = 0;
          if (Context.TryResolveConstantValue(IR.GetOp<IR::IROp_StoreContext>(CodeNode)->Value, RipVal)) {
            Context.LastConstantRIP = RipVal;
            Context.DeferredSyscallRipStore = RipVal;
          } else {
            const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
            const uint32_t SrcMask = TempGPRMaskForWrapper(IR, Store->Value);
            Context.CurrentStoreValueDeadAfterOp =
              !CheckTF && SrcMask != 0 && CurOpIndex < LiveAfterGpr.size() &&
              (LiveAfterGpr[CurOpIndex] & SrcMask) == 0;
            Context.Op_StoreContext(CodeNode, IROp);
            Context.CurrentStoreValueDeadAfterOp = false;
          }
        } else {
          const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
          const uint32_t SrcMask = TempGPRMaskForWrapper(IR, Store->Value);
          Context.CurrentStoreValueDeadAfterOp =
            !CheckTF && SrcMask != 0 && CurOpIndex < LiveAfterGpr.size() &&
            (LiveAfterGpr[CurOpIndex] & SrcMask) == 0;
          Context.Op_StoreContext(CodeNode, IROp);
          Context.CurrentStoreValueDeadAfterOp = false;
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
      case IR::IROps::OP_VSTORENONTEMPORAL: {
        std::array<IR::Ref, 4> RunConsumed {};
        if (const uint32_t RunCount = TryEmitVectorNonTemporalRun(Context, CodeNode, IROp, RunConsumed); RunCount >= 2) {
          CoalescedNTConsumed = RunConsumed;
          CoalescedNTCount = RunCount;
        } else {
          EmitVectorNonTemporal(Context, CodeNode, IROp);
        }
        break;
      }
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
      case IR::IROps::OP_WASMFLOATMULADD: EmitWasmFloatMulAdd(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFADD:
      case IR::IROps::OP_VFSUB:
      case IR::IROps::OP_VFMUL:
      case IR::IROps::OP_VFSQRT:
      case IR::IROps::OP_VFDIV: EmitVectorFloat(Context, CodeNode, IROp); break;
      case IR::IROps::OP_WASMVECTORFLOATMULADD: EmitWasmVectorFloatMulAdd(Context, CodeNode, IROp); break;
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
        EmitGuestFaultExit(Context, BreakOp->Reason, false, BreakOp->FaultAddress);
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
      case IR::IROps::OP_CONDJUMP:
        if (DeferredTail && CurOpIndex == DeferredTail->CondJumpIdx) {
          Require(Context.Span.Next == Context.Span.Count, "Wasm64 deferred self-loop cannot span across loop exit");
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          auto EmitDeferredFlags = [&]() {
            for (const auto& [ReplayNode, ReplayOp] : DeferredTail->ReplayNodes) {
              switch (ReplayOp->Op) {
              case IR::IROps::OP_XOR: Context.Op_Bitwise(ReplayNode, ReplayOp); break;
              case IR::IROps::OP_NOT: Context.Op_Not(ReplayNode, ReplayOp); break;
              case IR::IROps::OP_STOREAF:
              case IR::IROps::OP_STOREPF: Context.Op_StoreFlag(ReplayNode, ReplayOp); break;
              case IR::IROps::OP_SUBWITHFLAGS:
              case IR::IROps::OP_SUBNZCV: Context.Op_AddSubFlags(ReplayNode, ReplayOp); break;
              case IR::IROps::OP_CARRYINVERT: Context.Op_CarryArithmetic(ReplayNode, ReplayOp); break;
              default: Require(false, "Wasm64 unexpected deferred self-loop replay op {}", IR::GetName(ReplayOp->Op));
              }
            }
          };

          IR::IROp_CondJump Synthetic = *Jump;
          Synthetic.FromNZCV = false;
          Synthetic.CompareSize = DeferredTail->CompareSize;
          Synthetic.Cmp1 = DeferredTail->Cmp1;
          Synthetic.Cmp2 = DeferredTail->Cmp2;
          Synthetic.Cond = DeferredTail->EffectiveCond;
          EmitCondJumpCondition(Function, IR, &Synthetic, GuestEntry, Jump->FalseBlock.ID().Value == Block.NodeID.Value, true);
          Function.IfLikely();
          constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
          constexpr uint32_t RIPOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
          if (HasLocalBudget) {
            Function.LocalGet(WasmBudgetLocal);
            Function.I64Eqz();
          } else {
            Function.LocalGet(WasmStateParameter);
            Require(Function.I64Load32U(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at self-loop backedge");
            Function.LocalTee(WasmScratchLocal0);
            Function.I64Eqz();
          }
          Function.IfUnlikely();
          Function.I64Const(1);
          Function.LocalSet(WasmMemoryResultLocal);
          Function.Else();
          if (HasLocalBudget) {
            Function.LocalGet(WasmBudgetLocal);
            Function.I64Const(1);
            Function.I64Sub();
            Function.LocalSet(WasmBudgetLocal);
          } else {
            Function.LocalGet(WasmStateParameter);
            Function.LocalGet(WasmScratchLocal0);
            Function.I64Const(1);
            Function.I64Sub();
            Require(Function.I64Store32(BudgetOffset), "Wasm64 could not decrement cooperative dispatch budget at self-loop backedge");
          }
          Require(Function.Br(Function.CurrentControlDepth() - SelfLoopDepth),
                  "Wasm64 could not branch to the deferred self-loop header");
          Function.End();
          Function.Else();
          Function.I64Const(0);
          Function.LocalSet(WasmMemoryResultLocal);
          Function.End();

          // Close Function.Loop() so the single flag-materialization epilogue sits outside the loop.
          Function.End();
          DeferredLoopClosed = true;

          if (Context.PendingGuestRIP) {
            Context.EmitPendingGuestRIP();
            Context.PendingGuestRIP = false;
          }
          EmitDeferredFlags();
          Function.LocalGet(WasmMemoryResultLocal);
          Function.I64Eqz();
          Function.I32Eqz();
          Function.If();
          Function.I64Const(std::bit_cast<int64_t>(LoopHeaderRIP));
          Function.LocalSet(WasmActiveGuestRIPLocal);
          if (!TryEmitSharedColdExit(Context, WasmExitReason::Continue)) {
            if (HasLocalBudget) {
              EmitFlushLocalBudget(Function);
            }
            EmitMaterializeGuestRegisters(Function, Context.DirtyRegisters);
            Function.LocalGet(WasmStateParameter);
            Function.I64Const(std::bit_cast<int64_t>(LoopHeaderRIP));
            Require(Function.I64Store(RIPOffset, 3), "Wasm64 could not store self-loop dispatch-budget guest RIP");
            Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
            Function.Return();
          }
          Function.End();
          Context.SawTerminator = true;
        } else if (IROp == SelfLoopBranch) {
          const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
          EmitCondJumpCondition(Function, IR, Jump, GuestEntry, false, true);
          if (Jump->FalseBlock.ID().Value == Block.NodeID.Value) {
            Function.I32Eqz();
          }
          Require(Function.BrIf(0), "Wasm64 could not branch to the current guest loop header");
          Context.SawTerminator = true;
        } else if (DeferredCondTail && CurOpIndex == DeferredCondTail->CondJumpIdx) {
          EmitCondJumpFromLocal(Context, CodeNode, WasmMemoryResultLocal);
        } else {
          Context.Op_CondJump(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_WASMSYSCALL:
      case IR::IROps::OP_SYSCALL:
        if (Context.RegionDeferredExtRetFlagKinds != 0) {
          Context.EmitRegionDeferredExtRetFlagsReplay();
        }
        Context.Op_Syscall(CodeNode, IROp);
        break;
      case IR::IROps::OP_CALLBACKRETURN:
        if (Context.RegionDeferredExtRetFlagKinds != 0) {
          Context.EmitRegionDeferredExtRetFlagsReplay();
        }
        EmitCallbackReturn(Context, CodeNode, IROp);
        break;
      case IR::IROps::OP_COPY: Context.Op_Copy(CodeNode, IROp); break;
      case IR::IROps::OP_RMWHANDLE: EmitRMWHandle(Context, CodeNode, IROp); break;
      case IR::IROps::OP_ADD: {
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit && CurOpIndex + 1 < BlockOps.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Add>(CodeNode);
          const IR::PhysicalRegister DestReg(CodeNode);
          size_t NextIdx = CurOpIndex + 1;
          while (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
              ++NextIdx;
              continue;
            }
            break;
          }
          if (NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_SBFE &&
              BlockOps[NextIdx].second->Size == IR::OpSize::i64Bit) {
            const IR::Ref NextNode = BlockOps[NextIdx].first;
            const auto* Sbfe = IR.GetOp<IR::IROp_Sbfe>(NextNode);
            const IR::PhysicalRegister SbfeDest(NextNode);
            const auto SbfeSrc = PhysicalRegForValue(IR, Sbfe->Src);
            const uint32_t DestBit = TempGPRBit(DestReg);
            const bool DestDeadAfter =
              DestReg == SbfeDest ||
              (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
            if (Sbfe->Width == 32 && Sbfe->lsb == 0 && SbfeSrc.has_value() && *SbfeSrc == DestReg &&
                DestDeadAfter && (SbfeDest.AsRegClass() == IR::RegClass::GPR || SbfeDest.AsRegClass() == IR::RegClass::GPRFixed) &&
                !Op->Src1.IsInvalid() && !Op->Src2.IsInvalid()) {
              EmitI32Value(Function, IR, Op->Src1, GuestEntry);
              EmitI32Value(Function, IR, Op->Src2, GuestEntry);
              Function.I32Add();
              Function.I64ExtendI32S();
              Function.LocalSet(LocalForRegister(SbfeDest));
              if (DeadFlagSkip.size() <= NextIdx) {
                DeadFlagSkip.resize(NextIdx + 1, 0);
              }
              DeadFlagSkip[NextIdx] = 1;
              Context.ClearKnownGPRConstants();
              break;
            }
          }
        }
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Add>(CodeNode);
          const uint32_t M1 = TempGPRMaskForWrapper(IR, Op->Src1);
          const uint32_t M2 = TempGPRMaskForWrapper(IR, Op->Src2);
          if (M1 != 0 && (M2 & M1) == 0 &&
              ((LiveAfterGpr[CurOpIndex] & M1) == 0 ||
               TempGPRBit(IR::PhysicalRegister(CodeNode)) == M1)) {
            const IR::PhysicalRegister R1 =
              Op->Src1.IsImmediate() ? IR::PhysicalRegister(Op->Src1) : IR::PhysicalRegister(IR.GetNode(Op->Src1));
            Function.SetConsumeDeadLocal(LocalForRegister(R1));
          }
        }
        Context.Op_Add(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        break;
      }
      case IR::IROps::OP_SUB: {
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit && CurOpIndex + 1 < BlockOps.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Sub>(CodeNode);
          const IR::PhysicalRegister DestReg(CodeNode);
          size_t NextIdx = CurOpIndex + 1;
          while (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
              ++NextIdx;
              continue;
            }
            break;
          }
          if (NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_SBFE &&
              BlockOps[NextIdx].second->Size == IR::OpSize::i64Bit) {
            const IR::Ref NextNode = BlockOps[NextIdx].first;
            const auto* Sbfe = IR.GetOp<IR::IROp_Sbfe>(NextNode);
            const IR::PhysicalRegister SbfeDest(NextNode);
            const auto SbfeSrc = PhysicalRegForValue(IR, Sbfe->Src);
            const uint32_t DestBit = TempGPRBit(DestReg);
            const bool DestDeadAfter =
              DestReg == SbfeDest ||
              (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
            if (Sbfe->Width == 32 && Sbfe->lsb == 0 && SbfeSrc.has_value() && *SbfeSrc == DestReg &&
                DestDeadAfter && (SbfeDest.AsRegClass() == IR::RegClass::GPR || SbfeDest.AsRegClass() == IR::RegClass::GPRFixed) &&
                !Op->Src1.IsInvalid() && !Op->Src2.IsInvalid()) {
              EmitI32Value(Function, IR, Op->Src1, GuestEntry);
              EmitI32Value(Function, IR, Op->Src2, GuestEntry);
              Function.I32Sub();
              Function.I64ExtendI32S();
              Function.LocalSet(LocalForRegister(SbfeDest));
              if (DeadFlagSkip.size() <= NextIdx) {
                DeadFlagSkip.resize(NextIdx + 1, 0);
              }
              DeadFlagSkip[NextIdx] = 1;
              Context.ClearKnownGPRConstants();
              break;
            }
          }
        }
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Sub>(CodeNode);
          const uint32_t M1 = TempGPRMaskForWrapper(IR, Op->Src1);
          const uint32_t M2 = TempGPRMaskForWrapper(IR, Op->Src2);
          if (M1 != 0 && (M2 & M1) == 0 &&
              ((LiveAfterGpr[CurOpIndex] & M1) == 0 ||
               TempGPRBit(IR::PhysicalRegister(CodeNode)) == M1)) {
            const IR::PhysicalRegister R1 =
              Op->Src1.IsImmediate() ? IR::PhysicalRegister(Op->Src1) : IR::PhysicalRegister(IR.GetNode(Op->Src1));
            Function.SetConsumeDeadLocal(LocalForRegister(R1));
          }
        }
        Context.Op_Sub(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        break;
      }
      case IR::IROps::OP_WASMMADD: Context.Op_WasmMAdd(CodeNode, IROp); break;
      case IR::IROps::OP_WASMADDRSCALEADD: Context.Op_WasmAddrScaleAdd(CodeNode, IROp); break;
      case IR::IROps::OP_WASMBITFIELDANDSHIFT: Context.Op_WasmBitfieldAndShift(CodeNode, IROp); break;
      case IR::IROps::OP_WASMROTXOR: Context.Op_WasmRotXor(CodeNode, IROp); break;
      case IR::IROps::OP_WASMXORMUL: Context.Op_WasmXorMul(CodeNode, IROp); break;
      case IR::IROps::OP_WASMMASKALU: Context.Op_WasmMaskALU(CodeNode, IROp); break;
      case IR::IROps::OP_WASMSHIFTALU: Context.Op_WasmShiftALU(CodeNode, IROp); break;
      case IR::IROps::OP_WASMBITSELECT: Context.Op_WasmBitSelect(CodeNode, IROp); break;
      case IR::IROps::OP_WASMEXTENDALU: Context.Op_WasmExtendALU(CodeNode, IROp); break;
      case IR::IROps::OP_WASMMINMAX: Context.Op_WasmMinMax(CodeNode, IROp); break;
      case IR::IROps::OP_WASMABS: Context.Op_WasmAbs(CodeNode, IROp); break;
      case IR::IROps::OP_WASMTHREEWAYCMP: Context.Op_WasmThreeWayCmp(CodeNode, IROp); break;
      case IR::IROps::OP_NEG: {
        // General bit-mask fusion: (x & 1); neg; (...disjoint ops...); and mask
        // -> select(mask, 0, x & 1). Saves 6 Wasm ops per iteration in bitwise CRC/hash loops.
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit && CurOpIndex + 1 < BlockOps.size()) {
          const auto* Neg = IR.GetOp<IR::IROp_Neg>(CodeNode);
          const IR::PhysicalRegister NegDest(CodeNode);
          const auto NegSrc = PhysicalRegForValue(IR, Neg->Src);
          auto TryConst64Local = [&](IR::OrderedNodeWrapper W, uint64_t& Out) noexcept -> bool {
            if (W.IsInvalid() || W.IsImmediate()) {
              return false;
            }
            const auto* H = IR.GetOp<IR::IROp_Header>(W);
            if (H->Op == IR::IROps::OP_INLINECONSTANT) {
              Out = IR.GetOp<IR::IROp_InlineConstant>(W)->Constant;
              return true;
            }
            if (H->Op == IR::IROps::OP_CONSTANT) {
              Out = IR.GetOp<IR::IROp_Constant>(W)->Constant;
              return true;
            }
            return false;
          };
          auto IsBool01FromPrev = [&]() -> bool {
            if (!NegSrc.has_value()) {
              return false;
            }
            for (size_t Back = CurOpIndex; Back > 0; --Back) {
              const size_t Idx = Back - 1;
              const auto* BH = BlockOps[Idx].second;
              if (BH->Op == IR::IROps::OP_GUESTOPCODE || BH->Op == IR::IROps::OP_INLINECONSTANT ||
                  BH->Op == IR::IROps::OP_CONSTANT || BH->Op == IR::IROps::OP_INVALIDATEFLAGS ||
                  (Idx < DeadFlagSkip.size() && DeadFlagSkip[Idx])) {
                continue;
              }
              if (BH->Op == IR::IROps::OP_AND || BH->Op == IR::IROps::OP_ANDWITHFLAGS) {
                const IR::PhysicalRegister BDest(BlockOps[Idx].first);
                if (BDest == *NegSrc && BH->Size == IR::OpSize::i32Bit) {
                  uint64_t C = 0;
                  if (BH->Op == IR::IROps::OP_AND) {
                    const auto* A = IR.GetOp<IR::IROp_And>(BlockOps[Idx].first);
                    return (TryConst64Local(A->Src2, C) && C == 1) || (TryConst64Local(A->Src1, C) && C == 1);
                  } else {
                    const auto* A = IR.GetOp<IR::IROp_AndWithFlags>(BlockOps[Idx].first);
                    return (TryConst64Local(A->Src2, C) && C == 1) || (TryConst64Local(A->Src1, C) && C == 1);
                  }
                }
              }
              return false;
            }
            return false;
          };
          if (Neg->Cond == IR::CondClass::AL && NegSrc.has_value() &&
              (NegDest.AsRegClass() == IR::RegClass::GPR || NegDest.AsRegClass() == IR::RegClass::GPRFixed) &&
              IsBool01FromPrev()) {
            size_t NextIdx = CurOpIndex + 1;
            bool SafeSkip = true;
            for (; NextIdx < BlockOps.size() && NextIdx <= CurOpIndex + 8; ++NextIdx) {
              const auto NOp = BlockOps[NextIdx].second->Op;
              if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
                continue;
              }
              if (NOp == IR::IROps::OP_AND) {
                break;
              }
              // Allow skipping a single disjoint shift/add/sub (e.g., x86_64 `shr $1, %edx`).
              if (NOp == IR::IROps::OP_LSHR || NOp == IR::IROps::OP_LSHL || NOp == IR::IROps::OP_ASHR) {
                const IR::PhysicalRegister SDest(BlockOps[NextIdx].first);
                const auto* S = IR.GetOp<IR::IROp_Lshr>(BlockOps[NextIdx].first);
                const auto SS1 = PhysicalRegForValue(IR, S->Src1);
                const auto SS2 = PhysicalRegForValue(IR, S->Src2);
                if (SDest == NegDest || SDest == *NegSrc || (SS1 && *SS1 == NegDest) || (SS2 && *SS2 == NegDest)) {
                  SafeSkip = false;
                  break;
                }
                continue;
              }
              SafeSkip = false;
              break;
            }
            if (SafeSkip && NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_AND &&
                BlockOps[NextIdx].second->Size == IR::OpSize::i32Bit) {
              const IR::Ref AndNode = BlockOps[NextIdx].first;
              const auto* AndOp = IR.GetOp<IR::IROp_And>(AndNode);
              const IR::PhysicalRegister AndDest(AndNode);
              const auto A1 = PhysicalRegForValue(IR, AndOp->Src1);
              const auto A2 = PhysicalRegForValue(IR, AndOp->Src2);
              IR::OrderedNodeWrapper OtherWrap {};
              if (A1.has_value() && *A1 == NegDest && (!A2.has_value() || *A2 != NegDest)) {
                OtherWrap = AndOp->Src2;
              } else if (A2.has_value() && *A2 == NegDest && (!A1.has_value() || *A1 != NegDest)) {
                OtherWrap = AndOp->Src1;
              }
              const auto OtherReg = PhysicalRegForValue(IR, OtherWrap);
              const uint32_t DestBit = TempGPRBit(NegDest);
              const bool DestDeadAfter =
                NegDest == AndDest ||
                (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
              bool SkippedClobbersOtherOrSrc = false;
              for (size_t K = CurOpIndex + 1; K < NextIdx; ++K) {
                const auto KOp = BlockOps[K].second->Op;
                if (KOp == IR::IROps::OP_LSHR || KOp == IR::IROps::OP_LSHL || KOp == IR::IROps::OP_ASHR) {
                  const IR::PhysicalRegister KDest(BlockOps[K].first);
                  const auto* KS = IR.GetOp<IR::IROp_Lshr>(BlockOps[K].first);
                  const auto KS1 = PhysicalRegForValue(IR, KS->Src1);
                  const auto KS2 = PhysicalRegForValue(IR, KS->Src2);
                  if ((OtherReg && KDest == *OtherReg) || KDest == AndDest ||
                      (KS1 && *KS1 == AndDest) || (KS2 && *KS2 == AndDest)) {
                    SkippedClobbersOtherOrSrc = true;
                    break;
                  }
                }
              }
              if (!OtherWrap.IsInvalid() && DestDeadAfter && !SkippedClobbersOtherOrSrc &&
                  (AndDest.AsRegClass() == IR::RegClass::GPR || AndDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                EmitI32Value(Function, IR, OtherWrap, GuestEntry);
                Function.I32Const(0);
                EmitI32Value(Function, IR, Neg->Src, GuestEntry);
                Function.Select();
                Function.I64ExtendI32U();
                Function.LocalSet(LocalForRegister(AndDest));
                if (DeadFlagSkip.size() <= NextIdx) {
                  DeadFlagSkip.resize(NextIdx + 1, 0);
                }
                DeadFlagSkip[NextIdx] = 1;
                Context.ClearKnownGPRConstants();
                break;
              }
            }
          }
        }
        Context.Op_Neg(CodeNode, IROp);
        break;
      }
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
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const auto* Op = IR.GetOp<IR::IROp_Mul>(CodeNode);
          const uint32_t M1 = TempGPRMaskForWrapper(IR, Op->Src1);
          const uint32_t M2 = TempGPRMaskForWrapper(IR, Op->Src2);
          if (M1 != 0 && (M2 & M1) == 0 &&
              ((LiveAfterGpr[CurOpIndex] & M1) == 0 ||
               TempGPRBit(IR::PhysicalRegister(CodeNode)) == M1)) {
            const IR::PhysicalRegister R1 =
              Op->Src1.IsImmediate() ? IR::PhysicalRegister(Op->Src1) : IR::PhysicalRegister(IR.GetNode(Op->Src1));
            Function.SetConsumeDeadLocal(LocalForRegister(R1));
          }
        }
        Context.Op_Multiply(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        break;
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
      case IR::IROps::OP_WASMSHA256RNDS2:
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
      case IR::IROps::OP_RMIFNZCV: Context.Op_RmifNZCV(CodeNode, IROp); break;
      case IR::IROps::OP_SETSMALLNZV: Context.Op_SetSmallNZV(CodeNode, IROp); break;
      case IR::IROps::OP_TESTNZ:
      case IR::IROps::OP_TESTZ: Context.Op_TestFlags(CodeNode, IROp); break;
      case IR::IROps::OP_CMPPAIRZ: EmitCmpPairZ(Context, CodeNode, IROp); break;
      case IR::IROps::OP_ANDWITHFLAGS:
        if (CurOpIndex < DeadFlagDowngrade.size() && DeadFlagDowngrade[CurOpIndex]) {
          Context.Op_AndNoFlags(CodeNode, IROp);
        } else {
          Context.Op_AndWithFlags(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_ADDWITHFLAGS:
      case IR::IROps::OP_SUBWITHFLAGS:
        if (CurOpIndex < DeadFlagDowngrade.size() && DeadFlagDowngrade[CurOpIndex]) {
          Context.Op_AddSubNoFlags(CodeNode, IROp);
        } else {
          Context.Op_AddSubFlags(CodeNode, IROp);
        }
        break;
      case IR::IROps::OP_ADDNZCV:
      case IR::IROps::OP_SUBNZCV: Context.Op_AddSubFlags(CodeNode, IROp); break;
      case IR::IROps::OP_NOT: Context.Op_Not(CodeNode, IROp); break;
      case IR::IROps::OP_ANDN:
      case IR::IROps::OP_ADDSHIFT:
      case IR::IROps::OP_SUBSHIFT: EmitScalarCompound(Context, CodeNode, IROp); break;
      case IR::IROps::OP_AND:
      case IR::IROps::OP_OR:
      case IR::IROps::OP_XOR:
        if (!CheckTF && IROp->Size == IR::OpSize::i32Bit && CurOpIndex + 1 < BlockOps.size()) {
          const auto* Op = IR.GetOp<IR::IROp_And>(CodeNode);
          const IR::PhysicalRegister DestReg(CodeNode);
          size_t NextIdx = CurOpIndex + 1;
          while (NextIdx < BlockOps.size()) {
            const auto NOp = BlockOps[NextIdx].second->Op;
            if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
              ++NextIdx;
              continue;
            }
            break;
          }
          if (NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_SBFE &&
              BlockOps[NextIdx].second->Size == IR::OpSize::i64Bit) {
            const IR::Ref NextNode = BlockOps[NextIdx].first;
            const auto* Sbfe = IR.GetOp<IR::IROp_Sbfe>(NextNode);
            const IR::PhysicalRegister SbfeDest(NextNode);
            const auto SbfeSrc = PhysicalRegForValue(IR, Sbfe->Src);
            const uint32_t DestBit = TempGPRBit(DestReg);
            const bool DestDeadAfter =
              DestReg == SbfeDest ||
              (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
            if (Sbfe->Width == 32 && Sbfe->lsb == 0 && SbfeSrc.has_value() && *SbfeSrc == DestReg &&
                DestDeadAfter && (SbfeDest.AsRegClass() == IR::RegClass::GPR || SbfeDest.AsRegClass() == IR::RegClass::GPRFixed) &&
                !Op->Src1.IsInvalid() && !Op->Src2.IsInvalid()) {
              EmitI32Value(Function, IR, Op->Src1, GuestEntry);
              EmitI32Value(Function, IR, Op->Src2, GuestEntry);
              if (IROp->Op == IR::IROps::OP_AND) {
                Function.I32And();
              } else if (IROp->Op == IR::IROps::OP_OR) {
                Function.I32Or();
              } else {
                Function.I32Xor();
              }
              Function.I64ExtendI32S();
              Function.LocalSet(LocalForRegister(SbfeDest));
              if (DeadFlagSkip.size() <= NextIdx) {
                DeadFlagSkip.resize(NextIdx + 1, 0);
              }
              DeadFlagSkip[NextIdx] = 1;
              Context.ClearKnownGPRConstants();
              break;
            }
          }
        }
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex < LiveAfterGpr.size()) {
          const auto* Op = IR.GetOp<IR::IROp_And>(CodeNode);
          const uint32_t M1 = TempGPRMaskForWrapper(IR, Op->Src1);
          const uint32_t M2 = TempGPRMaskForWrapper(IR, Op->Src2);
          if (M1 != 0 && (M2 & M1) == 0 &&
              ((LiveAfterGpr[CurOpIndex] & M1) == 0 ||
               TempGPRBit(IR::PhysicalRegister(CodeNode)) == M1)) {
            const IR::PhysicalRegister R1 =
              Op->Src1.IsImmediate() ? IR::PhysicalRegister(Op->Src1) : IR::PhysicalRegister(IR.GetNode(Op->Src1));
            Function.SetConsumeDeadLocal(LocalForRegister(R1));
          }
        }
        Context.Op_Bitwise(CodeNode, IROp);
        Function.ClearConsumeDeadLocal();
        break;
      case IR::IROps::OP_ORLSHL:
      case IR::IROps::OP_ORLSHR:
      case IR::IROps::OP_ORNROR: Context.Op_OrShift(CodeNode, IROp); break;
      case IR::IROps::OP_LSHL:
      case IR::IROps::OP_LSHR:
      case IR::IROps::OP_ASHR: {
        // Fuse shift + bitwise (e.g., x86_64 xorshift64 `x ^= x << k` / `x ^= x >> k`)
        // directly on the Wasm operand stack, eliminating the temp local round-trip.
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex + 1 < BlockOps.size()) {
          IR::OrderedNodeWrapper ShiftSrc1 {};
          IR::OrderedNodeWrapper ShiftSrc2 {};
          if (IROp->Op == IR::IROps::OP_LSHL) {
            const auto* S = IR.GetOp<IR::IROp_Lshl>(CodeNode);
            ShiftSrc1 = S->Src1;
            ShiftSrc2 = S->Src2;
          } else if (IROp->Op == IR::IROps::OP_LSHR) {
            const auto* S = IR.GetOp<IR::IROp_Lshr>(CodeNode);
            ShiftSrc1 = S->Src1;
            ShiftSrc2 = S->Src2;
          } else {
            const auto* S = IR.GetOp<IR::IROp_Ashr>(CodeNode);
            ShiftSrc1 = S->Src1;
            ShiftSrc2 = S->Src2;
          }
          const IR::PhysicalRegister ShiftDest(CodeNode);
          uint64_t ConstShift = 0;
          if (!ShiftSrc1.IsInvalid() &&
              (ShiftDest.AsRegClass() == IR::RegClass::GPR || ShiftDest.AsRegClass() == IR::RegClass::GPRFixed) &&
              TryGetIntegerConstant(IR, ShiftSrc2, ConstShift)) {
            const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
            const uint32_t MaskedShift = static_cast<uint32_t>(ConstShift & (BitWidth - 1));
            size_t NextIdx = CurOpIndex + 1;
            while (NextIdx < BlockOps.size()) {
              const auto NOp = BlockOps[NextIdx].second->Op;
              if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                  NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                  (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
                ++NextIdx;
                continue;
              }
              break;
            }
            if (NextIdx < BlockOps.size()) {
              const auto* NextHdr = BlockOps[NextIdx].second;
              const auto NOp = NextHdr->Op;
              if ((NOp == IR::IROps::OP_XOR || NOp == IR::IROps::OP_AND || NOp == IR::IROps::OP_OR ||
                   NOp == IR::IROps::OP_ADD || NOp == IR::IROps::OP_SUB) &&
                  NextHdr->Size == IROp->Size) {
                const IR::Ref BinNode = BlockOps[NextIdx].first;
                IR::OrderedNodeWrapper BinSrc1 {};
                IR::OrderedNodeWrapper BinSrc2 {};
                if (NOp == IR::IROps::OP_ADD) {
                  const auto* Op = IR.GetOp<IR::IROp_Add>(BinNode);
                  BinSrc1 = Op->Src1;
                  BinSrc2 = Op->Src2;
                } else if (NOp == IR::IROps::OP_SUB) {
                  const auto* Op = IR.GetOp<IR::IROp_Sub>(BinNode);
                  BinSrc1 = Op->Src1;
                  BinSrc2 = Op->Src2;
                } else {
                  const auto* Op = IR.GetOp<IR::IROp_And>(BinNode);
                  BinSrc1 = Op->Src1;
                  BinSrc2 = Op->Src2;
                }
                const IR::PhysicalRegister BinDest(BinNode);
                const auto B1 = PhysicalRegForValue(IR, BinSrc1);
                const auto B2 = PhysicalRegForValue(IR, BinSrc2);
                const bool ShiftIsLeft = (B1.has_value() && *B1 == ShiftDest && (!B2.has_value() || *B2 != ShiftDest));
                const bool ShiftIsRight = (B2.has_value() && *B2 == ShiftDest && (!B1.has_value() || *B1 != ShiftDest));
                IR::OrderedNodeWrapper OtherWrap {};
                if (ShiftIsLeft) {
                  OtherWrap = BinSrc2;
                } else if (ShiftIsRight) {
                  OtherWrap = BinSrc1;
                }
                const uint32_t DestBit = TempGPRBit(ShiftDest);
                const bool FixedDeadAfter = [&]() noexcept {
                  if (ShiftDest.AsRegClass() != IR::RegClass::GPRFixed || ShiftDest.Reg >= Wasm64FixedGPRCount) {
                    return false;
                  }
                  const size_t Limit = std::min(BlockOps.size(), NextIdx + 8);
                  for (size_t K = NextIdx + 1; K < Limit; ++K) {
                    const auto* H = BlockOps[K].second;
                    const auto Op = H->Op;
                    if (Op == IR::IROps::OP_GUESTOPCODE || Op == IR::IROps::OP_INLINECONSTANT ||
                        Op == IR::IROps::OP_CONSTANT || Op == IR::IROps::OP_INVALIDATEFLAGS ||
                        (K < DeadFlagSkip.size() && DeadFlagSkip[K])) {
                      continue;
                    }
                    const uint8_t NumArgs = IR::GetRAArgs(Op);
                    for (uint8_t A = 0; A < NumArgs; ++A) {
                      const auto R = PhysicalRegForValue(IR, H->Args[A]);
                      if (R.has_value() && *R == ShiftDest) {
                        return false;
                      }
                    }
                    const bool IsPureOverwrite =
                      Op == IR::IROps::OP_LSHL || Op == IR::IROps::OP_LSHR || Op == IR::IROps::OP_ASHR ||
                      Op == IR::IROps::OP_OR || Op == IR::IROps::OP_XOR || Op == IR::IROps::OP_AND ||
                      Op == IR::IROps::OP_ADD || Op == IR::IROps::OP_SUB || Op == IR::IROps::OP_MUL ||
                      Op == IR::IROps::OP_BFE || Op == IR::IROps::OP_SBFE;
                    if (IsPureOverwrite && (H->Size == IR::OpSize::i64Bit || H->Size == IR::OpSize::i32Bit)) {
                      const IR::PhysicalRegister KDest(BlockOps[K].first);
                      if (KDest.AsRegClass() == IR::RegClass::GPRFixed && KDest.Reg == ShiftDest.Reg) {
                        return true;
                      }
                      continue;
                    }
                    return false;
                  }
                  return false;
                }();
                const bool DestDeadAfter =
                  ShiftDest == BinDest ||
                  (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0) ||
                  FixedDeadAfter;
                if (!OtherWrap.IsInvalid() && DestDeadAfter &&
                    (BinDest.AsRegClass() == IR::RegClass::GPR || BinDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                  const bool EmitShiftFirst = (NOp == IR::IROps::OP_SUB && ShiftIsLeft);
                  auto EmitShifted = [&]() {
                    if (BitWidth == 32) {
                      EmitI32Value(Function, IR, ShiftSrc1, GuestEntry);
                      if (MaskedShift != 0) {
                        Function.I32Const(static_cast<int32_t>(MaskedShift));
                        if (IROp->Op == IR::IROps::OP_LSHL) Function.I32Shl();
                        else if (IROp->Op == IR::IROps::OP_LSHR) Function.I32ShrU();
                        else Function.I32ShrS();
                      }
                    } else {
                      EmitValue(Function, IR, ShiftSrc1, GuestEntry);
                      if (MaskedShift != 0) {
                        Function.I64Const(static_cast<int64_t>(MaskedShift));
                        if (IROp->Op == IR::IROps::OP_LSHL) Function.I64Shl();
                        else if (IROp->Op == IR::IROps::OP_LSHR) Function.I64ShrU();
                        else Function.I64ShrS();
                      }
                    }
                  };
                  if (BitWidth == 32) {
                    if (EmitShiftFirst) {
                      EmitShifted();
                      EmitI32Value(Function, IR, OtherWrap, GuestEntry);
                    } else {
                      EmitI32Value(Function, IR, OtherWrap, GuestEntry);
                      EmitShifted();
                    }
                    if (NOp == IR::IROps::OP_XOR) Function.I32Xor();
                    else if (NOp == IR::IROps::OP_AND) Function.I32And();
                    else if (NOp == IR::IROps::OP_OR) Function.I32Or();
                    else if (NOp == IR::IROps::OP_ADD) Function.I32Add();
                    else Function.I32Sub();
                    Function.I64ExtendI32U();
                  } else {
                    if (EmitShiftFirst) {
                      EmitShifted();
                      EmitValue(Function, IR, OtherWrap, GuestEntry);
                    } else {
                      EmitValue(Function, IR, OtherWrap, GuestEntry);
                      EmitShifted();
                    }
                    if (NOp == IR::IROps::OP_XOR) Function.I64Xor();
                    else if (NOp == IR::IROps::OP_AND) Function.I64And();
                    else if (NOp == IR::IROps::OP_OR) Function.I64Or();
                    else if (NOp == IR::IROps::OP_ADD) Function.I64Add();
                    else Function.I64Sub();
                  }
                  Function.LocalSet(LocalForRegister(BinDest));
                  if (DeadFlagSkip.size() <= NextIdx) {
                    DeadFlagSkip.resize(NextIdx + 1, 0);
                  }
                  DeadFlagSkip[NextIdx] = 1;
                  Context.ClearKnownGPRConstants();
                  break;
                }
              }
            }
          }
        }
        Context.Op_Shift(CodeNode, IROp);
        break;
      }
      case IR::IROps::OP_ROR: Context.Op_Rotate(CodeNode, IROp); break;
      case IR::IROps::OP_SHIFTFLAGS:
      case IR::IROps::OP_ROTATEFLAGS: EmitShiftFlags(Context, CodeNode, IROp); break;
      case IR::IROps::OP_BFXIL:
      case IR::IROps::OP_BFI: Context.Op_InsertBits(CodeNode, IROp); break;
      case IR::IROps::OP_BFE:
      case IR::IROps::OP_SBFE: {
        // General bit-mask fusion: sbfx(x, 0, 1); (...disjoint ops...); and mask
        // -> select(mask, 0, x & 1). Saves 5 Wasm ops per iteration in arm64 bitwise CRC/hash loops.
        if (!CheckTF && (IROp->Size == IR::OpSize::i32Bit || IROp->Size == IR::OpSize::i64Bit) &&
            CurOpIndex + 1 < BlockOps.size()) {
          const auto* Sbfe = IR.GetOp<IR::IROp_Sbfe>(CodeNode);
          const IR::PhysicalRegister SbfeDest(CodeNode);
          const auto SbfeSrc = PhysicalRegForValue(IR, Sbfe->Src);
          if (Sbfe->Width == 1 && Sbfe->lsb == 0 && !Sbfe->Src.IsInvalid() &&
              (SbfeDest.AsRegClass() == IR::RegClass::GPR || SbfeDest.AsRegClass() == IR::RegClass::GPRFixed)) {
            size_t NextIdx = CurOpIndex + 1;
            bool SafeSkip = true;
            for (; NextIdx < BlockOps.size() && NextIdx <= CurOpIndex + 8; ++NextIdx) {
              const auto NOp = BlockOps[NextIdx].second->Op;
              if (NOp == IR::IROps::OP_GUESTOPCODE || NOp == IR::IROps::OP_INLINECONSTANT ||
                NOp == IR::IROps::OP_CONSTANT || NOp == IR::IROps::OP_INVALIDATEFLAGS ||
                (NextIdx < DeadFlagSkip.size() && DeadFlagSkip[NextIdx])) {
                continue;
              }
              if (NOp == IR::IROps::OP_AND) {
                break;
              }
              // Allow skipping disjoint arm64 `subs w3, w3, #1` between `sbfx` and `and`.
              if (NOp == IR::IROps::OP_SUBWITHFLAGS) {
                const IR::PhysicalRegister SDest(BlockOps[NextIdx].first);
                const auto* Sub = IR.GetOp<IR::IROp_SubWithFlags>(BlockOps[NextIdx].first);
                const auto SS1 = PhysicalRegForValue(IR, Sub->Src1);
                const auto SS2 = PhysicalRegForValue(IR, Sub->Src2);
                if (SDest == SbfeDest || (SbfeSrc && SDest == *SbfeSrc) ||
                    (SS1 && *SS1 == SbfeDest) || (SS2 && *SS2 == SbfeDest)) {
                  SafeSkip = false;
                  break;
                }
                continue;
              }
              SafeSkip = false;
              break;
            }
            if (SafeSkip && NextIdx < BlockOps.size() && BlockOps[NextIdx].second->Op == IR::IROps::OP_AND &&
                BlockOps[NextIdx].second->Size == IR::OpSize::i32Bit) {
              const IR::Ref AndNode = BlockOps[NextIdx].first;
              const auto* AndOp = IR.GetOp<IR::IROp_And>(AndNode);
              const IR::PhysicalRegister AndDest(AndNode);
              const auto A1 = PhysicalRegForValue(IR, AndOp->Src1);
              const auto A2 = PhysicalRegForValue(IR, AndOp->Src2);
              IR::OrderedNodeWrapper OtherWrap {};
              if (A1.has_value() && *A1 == SbfeDest && (!A2.has_value() || *A2 != SbfeDest)) {
                OtherWrap = AndOp->Src2;
              } else if (A2.has_value() && *A2 == SbfeDest && (!A1.has_value() || *A1 != SbfeDest)) {
                OtherWrap = AndOp->Src1;
              }
              const auto OtherReg = PhysicalRegForValue(IR, OtherWrap);
              const uint32_t DestBit = TempGPRBit(SbfeDest);
              const bool DestDeadAfter =
                SbfeDest == AndDest ||
                (DestBit != 0 && NextIdx < LiveAfterGpr.size() && (LiveAfterGpr[NextIdx] & DestBit) == 0);
              bool SkippedClobbersOtherOrDest = false;
              for (size_t K = CurOpIndex + 1; K < NextIdx; ++K) {
                if (BlockOps[K].second->Op == IR::IROps::OP_SUBWITHFLAGS) {
                  const IR::PhysicalRegister KDest(BlockOps[K].first);
                  const auto* KSub = IR.GetOp<IR::IROp_SubWithFlags>(BlockOps[K].first);
                  const auto KS1 = PhysicalRegForValue(IR, KSub->Src1);
                  const auto KS2 = PhysicalRegForValue(IR, KSub->Src2);
                  if ((OtherReg && KDest == *OtherReg) || KDest == AndDest ||
                      (KS1 && *KS1 == AndDest) || (KS2 && *KS2 == AndDest)) {
                    SkippedClobbersOtherOrDest = true;
                    break;
                  }
                }
              }
              if (!OtherWrap.IsInvalid() && DestDeadAfter && !SkippedClobbersOtherOrDest &&
                  (AndDest.AsRegClass() == IR::RegClass::GPR || AndDest.AsRegClass() == IR::RegClass::GPRFixed)) {
                EmitI32Value(Function, IR, OtherWrap, GuestEntry);
                Function.I32Const(0);
                EmitI32Value(Function, IR, Sbfe->Src, GuestEntry);
                Function.I32Const(1);
                Function.I32And();
                Function.Select();
                Function.I64ExtendI32U();
                Function.LocalSet(LocalForRegister(AndDest));
                if (DeadFlagSkip.size() <= NextIdx) {
                  DeadFlagSkip.resize(NextIdx + 1, 0);
                }
                DeadFlagSkip[NextIdx] = 1;
                Context.ClearKnownGPRConstants();
                break;
              }
            }
          }
        }
        Context.Op_ExtractBits(CodeNode, IROp);
        break;
      }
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
      case IR::IROps::OP_VUSDOT4:
      case IR::IROps::OP_VSDOT4: EmitVectorDot(Context, CodeNode, IROp); break;
      case IR::IROps::OP_VFCVTL2: EmitVectorFloatWidenHigh(Context, CodeNode, IROp); break;
      default: EmitUnsupported(IROp);
      }

      if (Context.RegionDeferredExtRetFlagKinds != 0) {
        const bool IsDowngraded = CurOpIndex < DeadFlagDowngrade.size() && DeadFlagDowngrade[CurOpIndex];
        bool WroteNZCV = false;
        if (!IsDowngraded) {
          switch (IROp->Op) {
          case IR::IROps::OP_STORENZCV:
          case IR::IROps::OP_AXFLAG:
          case IR::IROps::OP_ADDNZCV:
          case IR::IROps::OP_SUBNZCV:
          case IR::IROps::OP_ADDWITHFLAGS:
          case IR::IROps::OP_SUBWITHFLAGS:
          case IR::IROps::OP_ANDWITHFLAGS:
          case IR::IROps::OP_TESTNZ:
          case IR::IROps::OP_TESTZ:
          case IR::IROps::OP_CARRYINVERT:
          case IR::IROps::OP_ADCNZCV:
          case IR::IROps::OP_SBBNZCV:
          case IR::IROps::OP_ADCWITHFLAGS:
          case IR::IROps::OP_SBBWITHFLAGS:
          case IR::IROps::OP_ADCZEROWITHFLAGS:
          case IR::IROps::OP_CONDSUBNZCV:
          case IR::IROps::OP_CONDADDNZCV:
          case IR::IROps::OP_RMIFNZCV:
          case IR::IROps::OP_SETSMALLNZV:
          case IR::IROps::OP_SHIFTFLAGS:
          case IR::IROps::OP_ROTATEFLAGS:
          case IR::IROps::OP_NEG:
          case IR::IROps::OP_FCMP:
          case IR::IROps::OP_RDRAND:
            WroteNZCV = true;
            break;
          case IR::IROps::OP_STORECONTEXTINDEXED:
          case IR::IROps::OP_CONTEXTCLEAR:
            WroteNZCV = true;
            break;
          case IR::IROps::OP_STORECONTEXT: {
            const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
            WroteNZCV = ContextAccessOverlapsRawFlags(Store->Offset, ContextAccessBytes(IROp->Size));
            break;
          }
          case IR::IROps::OP_STORECONTEXTPAIR: {
            const auto* Store = IR.GetOp<IR::IROp_StoreContextPair>(CodeNode);
            WroteNZCV = ContextAccessOverlapsRawFlags(Store->Offset, ContextAccessBytes(IROp->Size) * 2);
            break;
          }
          default:
            break;
          }
        }
        if (WroteNZCV) {
          Function.I64Const(0);
          Function.LocalSet(WasmDeferredRetKindLocal);
        }
      }

      if (!Context.SawTerminator) {
        const auto BitMask = [IROp]() noexcept {
          const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
          return BitWidth == 64 ? ~uint64_t {0} : ((uint64_t {1} << BitWidth) - 1);
        };
        switch (IROp->Op) {
        case IR::IROps::OP_BEGINBLOCK:
        case IR::IROps::OP_ENDBLOCK:
        case IR::IROps::OP_INVALIDATEFLAGS:
        case IR::IROps::OP_GUESTOPCODE:
        case IR::IROps::OP_INLINECONSTANT:
        case IR::IROps::OP_INLINEENTRYPOINTOFFSET:
        case IR::IROps::OP_STOREPF:
        case IR::IROps::OP_STOREAF:
        case IR::IROps::OP_STORENZCV:
        case IR::IROps::OP_STOREMEM:
        case IR::IROps::OP_STOREMEMTSO:
          break;
        case IR::IROps::OP_CONSTANT:
          Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode),
                                      IR.GetOp<IR::IROp_Constant>(CodeNode)->Constant & BitMask());
          break;
        case IR::IROps::OP_ENTRYPOINTOFFSET: {
          const uint64_t Target =
            GuestEntry + static_cast<uint64_t>(IR.GetOp<IR::IROp_EntrypointOffset>(CodeNode)->Offset);
          Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), Target & BitMask());
          break;
        }
        case IR::IROps::OP_STOREREGISTER: {
          uint64_t Val = 0;
          const auto ValueWrapper = IR.GetOp<IR::IROp_StoreRegister>(CodeNode)->Value;
          if (Context.TryResolveConstantValue(ValueWrapper, Val)) {
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), Val & BitMask());
          } else {
            const auto BasePage = Context.TryResolveReadOnlyBasePage(ValueWrapper);
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), std::nullopt);
            Context.SetKnownReadOnlyBasePage(IR::PhysicalRegister(CodeNode), BasePage);
          }
          break;
        }
        case IR::IROps::OP_COPY: {
          uint64_t Val = 0;
          const auto SourceWrapper = IR.GetOp<IR::IROp_Copy>(CodeNode)->Source;
          if (Context.TryResolveConstantValue(SourceWrapper, Val)) {
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), Val & BitMask());
          } else {
            const auto BasePage = Context.TryResolveReadOnlyBasePage(SourceWrapper);
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), std::nullopt);
            Context.SetKnownReadOnlyBasePage(IR::PhysicalRegister(CodeNode), BasePage);
          }
          break;
        }
        case IR::IROps::OP_ADDSHIFT: {
          const auto* AS = IR.GetOp<IR::IROp_AddShift>(CodeNode);
          std::optional<uint64_t> BasePage;
          if (IROp->Size == IR::OpSize::i64Bit && AS->Shift == IR::ShiftType::LSL) {
            BasePage = Context.TryResolveReadOnlyBasePage(AS->Src1);
          }
          const IR::PhysicalRegister Dst(CodeNode);
          Context.SetKnownGPRConstant(Dst, std::nullopt);
          if (BasePage) {
            Context.SetKnownReadOnlyBasePage(Dst, BasePage);
          }
          break;
        }
        case IR::IROps::OP_STORECONTEXT: {
          const auto* Store = IR.GetOp<IR::IROp_StoreContext>(CodeNode);
          const uint64_t Bytes = ContextAccessBytes(IROp->Size);
          for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t RegOff = offsetof(FEXCore::Core::CPUState, gregs[0]) + i * sizeof(uint64_t);
            if (Store->Offset < RegOff + sizeof(uint64_t) && Store->Offset + Bytes > RegOff) {
              Context.KnownFixedGPRConstants[i].reset();
              Context.KnownFixedReadOnlyBasePage[i].reset();
            }
          }
          break;
        }
        default:
          if (IR::GetHasDest(IROp->Op) &&
              IROp->Op != IR::IROps::OP_POP && IROp->Op != IR::IROps::OP_POPTWO &&
              IROp->Op != IR::IROps::OP_DIV && IROp->Op != IR::IROps::OP_UDIV &&
              IROp->Op != IR::IROps::OP_CPUID && IROp->Op != IR::IROps::OP_XGETBV &&
              IROp->Op != IR::IROps::OP_CASPAIR && IROp->Op != IR::IROps::OP_LOADMEMPAIR &&
              IROp->Op != IR::IROps::OP_LOADCONTEXTPAIR && IROp->Op != IR::IROps::OP_STORECONTEXTPAIR &&
              IROp->Op != IR::IROps::OP_THUNK && IROp->Op != IR::IROps::OP_MEMCPY &&
              IROp->Op != IR::IROps::OP_MEMSET && IROp->Op != IR::IROps::OP_PUSHTWO) {
            Context.SetKnownGPRConstant(IR::PhysicalRegister(CodeNode), std::nullopt);
          } else {
            Context.ClearKnownGPRConstants();
          }
          break;
        }
      }
      if (HasDeferredSyscallR11 &&
          IROp->Op != IR::IROps::OP_SYSCALL && IROp->Op != IR::IROps::OP_WASMSYSCALL &&
          (IR::GetHasDest(IROp->Op) || IROp->Op == IR::IROps::OP_STOREREGISTER)) {
        const IR::PhysicalRegister DstReg(CodeNode);
        if (DstReg.AsRegClass() == IR::RegClass::GPRFixed && DstReg.Reg == FEXCore::X86State::REG_R11) {
          Function.I64Const(0);
          Function.LocalSet(WasmMruWriteDeltaLocal);
        }
      }
      if (Context.HasMruPageCache || Context.HasHoistedStackPage) {
        UpdateRegBaseLocal(Context.RegBaseLocals, CodeNode, IROp);
      }
      return true;
    };

    auto OverlapsSpecialControl = [&](size_t K) noexcept -> bool {
      if (DeferredTail && (K == DeferredTail->CondJumpIdx || DeferredTail->ShouldSkip(K))) {
        return true;
      }
      if (DeferredCondTail && (K == DeferredCondTail->TriggerIdx || DeferredCondTail->ShouldSkip(K))) {
        return true;
      }
      if (DeferredReturnFlags && (K == DeferredReturnFlags->AluIdx || DeferredReturnFlags->ShouldSkip(K))) {
        return true;
      }
      if (DirectJumpTable && K == DirectJumpTable->TriggerIdx) {
        return true;
      }
      return false;
    };

    auto CanStart64BitSpan = [&](size_t Idx, const IR::IROp_Header* IROp) noexcept -> bool {
      if (Context.SawTerminator || Context.Span.Next != Context.Span.Count ||
          Context.GuestAddressSize != IR::OpSize::i64Bit || !Context.HasHoistedPageCache || Context.FastMem == nullptr ||
          Context.SkipStackPushUntil != nullptr || Context.SkipStackPopOps != 0) {
        return false;
      }
      if (OverlapsSpecialControl(Idx) || (Idx < DeadFlagSkip.size() && DeadFlagSkip[Idx])) {
        return false;
      }
      const auto CheckLoad = [&](auto* Load, bool AllowFPRVec) noexcept {
        if (!Load->Addr.IsImmediate()) {
          return false;
        }
        if (Load->Class == IR::RegClass::GPR) {
          return true;
        }
        return AllowFPRVec && Load->Class == IR::RegClass::FPR && IROp->Size == IR::OpSize::i128Bit;
      };
      const auto CheckStore = [&](auto* Store, bool AllowFPRVec) noexcept {
        if (!Store->Addr.IsImmediate()) {
          return false;
        }
        if (Store->Class == IR::RegClass::GPR) {
          return true;
        }
        return AllowFPRVec && Store->Class == IR::RegClass::FPR && IROp->Size == IR::OpSize::i128Bit;
      };
      const IR::Ref CodeNode = BlockOps[Idx].first;
      switch (IROp->Op) {
      case IR::IROps::OP_LOADMEM: return CheckLoad(IR.GetOp<IR::IROp_LoadMem>(CodeNode), true);
      case IR::IROps::OP_WASMLOADMEM: return CheckLoad(IR.GetOp<IR::IROp_WasmLoadMem>(CodeNode), true);
      case IR::IROps::OP_LOADMEMTSO: return CheckLoad(IR.GetOp<IR::IROp_LoadMemTSO>(CodeNode), false);
      case IR::IROps::OP_WASMLOADMEMTSO: return CheckLoad(IR.GetOp<IR::IROp_WasmLoadMemTSO>(CodeNode), false);
      case IR::IROps::OP_STOREMEM: return CheckStore(IR.GetOp<IR::IROp_StoreMem>(CodeNode), true);
      case IR::IROps::OP_STOREMEMTSO: return CheckStore(IR.GetOp<IR::IROp_StoreMemTSO>(CodeNode), false);
      default: return false;
      }
    };

    for (size_t Idx = 0; Idx < BlockOps.size(); ++Idx) {
      const auto [CodeNode, IROp] = BlockOps[Idx];
      if ((BlockInLoop[BlockIndex] || Context.HasHoistedStackPage) && CanStart64BitSpan(Idx, IROp)) {
        if (auto PlannedSpan = Plan64BitSpan(Context, CodeNode)) {
          const bool AcyclicStackOnly =
            !BlockInLoop[BlockIndex] &&
            (PlannedSpan->Stream1.Count != 0 || PlannedSpan->Stream0.Count < 2 ||
             PlannedSpan->Stream0.BaseLocal != Context.StackBaseLocal ||
             PlannedSpan->Stream0.IndexLocal != UINT32_MAX);
          if (AcyclicStackOnly) {
            Context.Span.Next = 0;
            Context.Span.Count = 0;
            Context.Span.LastNode = nullptr;
            Context.Span.Mode = Wasm64::LoweringContext::MemorySpan::EmitMode::PerOp;
          }
          if (!AcyclicStackOnly && Context.Span.Next < Context.Span.Count && Context.Span.LastNode != nullptr) {
            std::optional<size_t> EndIdx;
            bool CleanRange = true;
            for (size_t K = Idx; K < BlockOps.size(); ++K) {
              if (OverlapsSpecialControl(K)) {
                CleanRange = false;
                break;
              }
              if (BlockOps[K].first == Context.Span.LastNode) {
                EndIdx = K;
                break;
              }
            }
            if (CleanRange && EndIdx.has_value()) {
              using EmitMode = Wasm64::LoweringContext::MemorySpan::EmitMode;
              const uint32_t SavedCount = Context.Span.Count;
              const uint64_t SavedGuestRIP = Context.CurrentGuestRIP;
              const bool SavedPendingGuestRIP = Context.PendingGuestRIP;
              const auto SavedKnownGPRConstants = Context.KnownGPRConstants;
              const auto SavedKnownFixedGPRConstants = Context.KnownFixedGPRConstants;
              const auto SavedKnownReadOnlyBasePage = Context.KnownReadOnlyBasePage;
              const auto SavedKnownFixedReadOnlyBasePage = Context.KnownFixedReadOnlyBasePage;
              const auto SavedRegBaseLocals = Context.RegBaseLocals;
              const auto SavedReadAliases = Function.SaveLocalReadAliases();

              // The slow and fast arms lower the same IR independently. A fused
              // producer marks its consumer skipped in DeadFlagSkip. Reusing those
              // marks in the fast arm can drop the consumer's register write.
              Scratch.SpanSkipSnapshot = DeadFlagSkip;
              const auto SavedNTConsumed = CoalescedNTConsumed;
              const auto SavedNTCount = CoalescedNTCount;

              Function.Block();
              const uint32_t DoneDepth = Function.CurrentControlDepth();
              Function.Block();
              const uint32_t FastDepth = Function.CurrentControlDepth();
              Function.Block();
              const uint32_t SlowDepth = Function.CurrentControlDepth();
              Emit64BitSpanProbe(Context, *PlannedSpan, SlowDepth);
              Require(Function.Br(Function.CurrentControlDepth() - FastDepth),
                      "Wasm64 whole-span probe could not branch to fast arm");
              Function.End();

              Context.Span.Mode = EmitMode::Slow;
              Context.Span.Next = 0;
              for (size_t K = Idx; K <= *EndIdx; ++K) {
                EmitBlockOp(K, BlockOps[K].first, BlockOps[K].second);
              }
              Require(Context.Span.Next == SavedCount, "Wasm64 whole-span slow arm did not consume all span ops");
              Require(Function.Br(Function.CurrentControlDepth() - DoneDepth),
                      "Wasm64 whole-span slow arm could not branch to done");
              Function.End();

              Context.CurrentGuestRIP = SavedGuestRIP;
              Context.PendingGuestRIP = SavedPendingGuestRIP;
              Context.KnownGPRConstants = SavedKnownGPRConstants;
              Context.KnownFixedGPRConstants = SavedKnownFixedGPRConstants;
              Context.KnownReadOnlyBasePage = SavedKnownReadOnlyBasePage;
              Context.KnownFixedReadOnlyBasePage = SavedKnownFixedReadOnlyBasePage;
              Context.RegBaseLocals = SavedRegBaseLocals;
              Function.RestoreLocalReadAliases(SavedReadAliases);
              DeadFlagSkip.swap(Scratch.SpanSkipSnapshot);
              CoalescedNTConsumed = SavedNTConsumed;
              CoalescedNTCount = SavedNTCount;
              Context.Span.Mode = EmitMode::Fast;
              Context.Span.Next = 0;
              for (size_t K = Idx; K <= *EndIdx; ++K) {
                EmitBlockOp(K, BlockOps[K].first, BlockOps[K].second);
              }
              Require(Context.Span.Next == SavedCount, "Wasm64 whole-span fast arm did not consume all span ops");
              Function.End();

              Context.Span.Mode = EmitMode::PerOp;
              Context.Span.Next = SavedCount;
              Context.Span.LastNode = nullptr;
              Idx = *EndIdx;
              continue;
            }
            Emit64BitSpanProbe(Context, *PlannedSpan, std::nullopt);
            Context.Span.Mode = Wasm64::LoweringContext::MemorySpan::EmitMode::PerOp;
          }
        }
      }
      if (!EmitBlockOp(Idx, CodeNode, IROp)) {
        break;
      }
    }
    Function.ClearAllLocalReadAliases();
    Function.ClearConsumeDeadLocal();
    Context.CurrentStoreValueDeadAfterOp = false;

    Require(Context.SawTerminator, "Wasm64 IR block {} has no supported terminator", Block.Header->ID);
    if ((SelfLoopBranch && !DeferredTail) || (DeferredTail && !DeferredLoopClosed)) {
      Function.End();
    }
    if (!UseBlockLabels) {
      Function.End();
    }
  }
  if (UseDispatchTable || SingleLoopHeaderMultiEntry) {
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
  if (HasDeferredSyscallR11) {
    EmitFlushDeferredSyscallR11(Function, &FastMem);
  }
  if (HasLocalBudget) {
    EmitFlushLocalBudget(Function);
  }
  if (RegionDeferredExtRetFlagKinds != 0) {
    EmitRegionDeferredExtRetFlagsReplay(Function, RegionDeferredExtRetFlagKinds);
  }
  EmitMaterializeGuestRegisters(Function, DirtyRegisters);
  EmitPublishGuestRIP(Function);
  Function.Return();
  if (SharedInvalidateExitDepth != 0) {
    Function.End();
    Function.LocalSet(WasmScratchLocal1);
    if (HasDeferredSyscallR11) {
      EmitFlushDeferredSyscallR11(Function, &FastMem);
    }
    if (HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    if (RegionDeferredExtRetFlagKinds != 0) {
      EmitRegionDeferredExtRetFlagsReplay(Function, RegionDeferredExtRetFlagKinds);
    }
    EmitMaterializeGuestRegisters(Function, DirtyRegisters);
    EmitPublishGuestRIP(Function);
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal1);
    Function.Call(ImportTracker.Map(*SystemImports.InvalidateCode));
    Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
    Function.Return();
  }
  if (SharedTailExitDepth != 0) {
    Function.End();
    EmitTailExitSequence(Function, DirtyRegisters, &SystemImports, &ImportTracker, WritesCsIdx,
                         GuestAddressSize == IR::OpSize::i64Bit, SharedConstExitRIP,
                         GuestEntry, &SelfReturnCallRelocs, HasLocalBudget, HasDeferredSyscallR11, &FastMem);
  }
  const uint32_t BlockFuncIdx = SystemImports.DirectFunctionBaseIndex.value_or(
    static_cast<uint32_t>(ImportTracker.UsedImports.size()));
  if (!SelfReturnCallRelocs.empty()) {
    const uint32_t SelfFuncIdx = BlockFuncIdx;
    Require(SelfFuncIdx < 128, "Wasm64 self function index {} exceeds 1-byte ULEB128", SelfFuncIdx);
    for (size_t PatchOffset : SelfReturnCallRelocs) {
      Require(Function.PatchCall1Byte(PatchOffset, static_cast<uint8_t>(SelfFuncIdx)),
              "Wasm64 could not patch self return_call at offset {}", PatchOffset);
    }
  }
  fextl::vector<WasmCompiledInternalHelper> InternalHelpers;
  if (!FastMem.Specs.empty()) {
    const uint32_t BaseHelperIdx = BlockFuncIdx + 1u;
    Require(BaseHelperIdx + FastMem.Specs.size() < 128,
            "Wasm64 FastMem helper index {} exceeds 1-byte ULEB128", BaseHelperIdx + FastMem.Specs.size());
    for (const auto& Reloc : FastMem.Relocs) {
      Require(Function.PatchCall1Byte(Reloc.PatchOffset, static_cast<uint8_t>(BaseHelperIdx + Reloc.HelperSlot)),
              "Wasm64 could not patch FastMem call at offset {}", Reloc.PatchOffset);
    }
    InternalHelpers.reserve(FastMem.Specs.size());
    for (const auto& Spec : FastMem.Specs) {
      InternalHelpers.push_back(GetCachedFastMemHelper(Spec.Kind, Spec.FallbackLocalImport, GuestAddressSize == IR::OpSize::i32Bit));
    }
  }
  auto Body = Function.FinishAndTake();
  auto BranchHints = Function.TakeBranchHints();
  Require(!Body.empty(), "Wasm64 IR compilation produced an empty function body");
  return Wasm64IRCompileResult {
    .FunctionBody = std::move(Body),
    .GuestEntry = GuestEntry,
    .GuestEntries = std::move(GuestEntries),
    .UsedImports = std::move(ImportTracker.UsedImports),
    .InternalHelpers = std::move(InternalHelpers),
    .BranchHints = std::move(BranchHints),
    .ExtraCodePages = std::move(ExtraCodePages),
  };
}

} // namespace FEXCore::CPU
