// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Dispatcher/ExitReason.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/RegisterAllocationData.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "DualStreamVectorCopy.h"

#include <CodeEmitter/Wasm/Emitter.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/fextl/unordered_map.h>
#include <FEXCore/fextl/vector.h>

#include <array>
#include <bit>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <utility>

namespace FEXCore::CPU {
inline constexpr uint32_t Wasm64AllocatedGPRCount = 31;
inline constexpr uint32_t Wasm64FixedGPRCount = 18;
inline constexpr uint32_t Wasm64AllocatedFPRCount = 31;
inline constexpr uint32_t Wasm64FixedFPRCount = 16;

enum class WasmFastMemKind : uint8_t {
  Load8,
  Load16,
  Load32,
  Load64,
  Load128,
  Store8,
  Store16,
  Store32,
  Store64,
  Store128,
  ProbeReadSpan,
  ProbeWriteSpan,
  F80FromF32,
  F80FromF64,
  F80ToF32,
  F80ToF64,
  F80Add,
  F80Sub,
  F80Mul,
  F80Div,
  F80Cmp,
  X87BinaryStack,
  FlushDeferredR11,
  InlineTlbProbe,
  InlineTlbProbeAddr32,
  FlushSubnormalsF32,
  FlushSubnormalsF64,
  SSEExceptionCheck,
  VectorFloatBinaryF32Slow,
  VectorFloatBinaryF64Slow,
  VectorFloatSqrtF32Slow,
  VectorFloatSqrtF64Slow,
  VectorFloatMinMaxF32Slow,
  VectorFloatMinMaxF64Slow,
  VectorFloatCompareF32Slow,
  VectorFloatCompareF64Slow,
  VectorF32ToI32Slow,
  VectorI32ToF32Slow,
  VectorFloatRoundF32Slow,
  VectorFloatRoundF64Slow,
  FusedFloatCommitStatus,
  AESSubBytesFwd,
  AESSubBytesInv,
  VectorRecipF32,
  VectorF64ToF32Slow,
  VectorF32ToF64Slow,
  VectorHalfNarrow,
  ContextClear,
  VectorMaskedLoad,
  VectorMaskedStore,
  VectorFloatAddPF32Slow,
  VectorFloatAddPF64Slow,
  VectorFloatAddVF32Slow,
  VectorFloatAddVF64Slow,
  VectorGatherRestartable,
  Count,
};

struct WasmCompiledInternalHelper {
  CodeEmitter::FunctionType Type;
  fextl::vector<uint8_t> Body;
  fextl::vector<CodeEmitter::BranchHint> BranchHints {};
};

struct WasmReadOnlyMemoryReader {
  bool (*Read)(void* UserData, uint64_t GuestAddress, void* HostDestination, size_t Length) noexcept = nullptr;
  bool (*TranslatePage)(void* UserData, uint64_t GuestPage, uint64_t* HostPageOut) noexcept = nullptr;
  void* UserData = nullptr;
};

struct Wasm64IRCompileResult {
  fextl::vector<uint8_t> FunctionBody;
  uint64_t GuestEntry {};
  fextl::vector<uint64_t> GuestEntries;
  fextl::vector<uint32_t> UsedImports;
  fextl::vector<WasmCompiledInternalHelper> InternalHelpers;
  fextl::vector<CodeEmitter::BranchHint> BranchHints {};
  fextl::vector<uint64_t> ExtraCodePages;
  uint32_t PrivateGlobalCount = 0;
};

struct WasmImportTracker {
  static constexpr size_t MaxTrackedImports = 64;
  bool IdentityMode = false;
  fextl::vector<uint32_t> UsedImports;
  std::array<int16_t, MaxTrackedImports> GlobalToLocal;

  WasmImportTracker() {
    GlobalToLocal.fill(-1);
    UsedImports.reserve(8);
  }

  uint32_t Map(uint32_t GlobalIndex) {
    if (IdentityMode) {
      if (GlobalIndex < MaxTrackedImports) {
        if (GlobalToLocal[GlobalIndex] < 0) {
          UsedImports.push_back(GlobalIndex);
          GlobalToLocal[GlobalIndex] = 1;
        }
      } else {
        bool Seen = false;
        for (uint32_t Existing : UsedImports) {
          if (Existing == GlobalIndex) {
            Seen = true;
            break;
          }
        }
        if (!Seen) {
          UsedImports.push_back(GlobalIndex);
        }
      }
      return GlobalIndex;
    }
    if (GlobalIndex < MaxTrackedImports) {
      if (GlobalToLocal[GlobalIndex] >= 0) {
        return static_cast<uint32_t>(GlobalToLocal[GlobalIndex]);
      }
      const uint32_t LocalIndex = static_cast<uint32_t>(UsedImports.size());
      UsedImports.push_back(GlobalIndex);
      GlobalToLocal[GlobalIndex] = static_cast<int16_t>(LocalIndex);
      return LocalIndex;
    }
    for (size_t I = 0; I < UsedImports.size(); ++I) {
      if (UsedImports[I] == GlobalIndex) {
        return static_cast<uint32_t>(I);
      }
    }
    const uint32_t LocalIndex = static_cast<uint32_t>(UsedImports.size());
    UsedImports.push_back(GlobalIndex);
    return LocalIndex;
  }
};

struct WasmDirectModuleTarget {
  uint64_t GuestRIP {};
  uint32_t WasmFuncIndex {};
};

struct WasmSystemImports {
  std::optional<uint32_t> MemoryLoad;
  std::optional<uint32_t> MemoryStore;
  std::optional<uint32_t> MemoryLoadVector;
  std::optional<uint32_t> MemoryStoreVector;
  std::optional<uint32_t> MemoryAtomic;
  std::optional<uint32_t> MemoryCAS128;
  std::optional<uint32_t> MemoryBulkSet;
  std::optional<uint32_t> MemoryBulkCopy;
  std::optional<uint32_t> ValidateCodeBytes;
  std::optional<uint32_t> CPUID;
  std::optional<uint32_t> XGetBV;
  std::optional<uint32_t> CycleCounter;
  std::optional<uint32_t> ProcessorID;
  std::optional<uint32_t> SegmentDescriptor;
  std::optional<uint32_t> TelemetrySetValue;
  std::optional<uint32_t> Random;
  std::optional<uint32_t> InvalidateCode;
  std::optional<uint32_t> SoftFloatBinary;
  std::optional<uint32_t> SoftFloatConvert;
  std::optional<uint32_t> SoftFloatFromInteger;
  std::optional<uint32_t> SoftFloatToInteger;
  std::optional<uint32_t> SoftFloatUnary;
  std::optional<uint32_t> SoftFloatCompare;
  std::optional<uint32_t> SSEFloat32;
  std::optional<uint32_t> SSEFloat64;
  std::optional<uint32_t> SSEFMA32;
  std::optional<uint32_t> SSEFMA64;
  std::optional<uint32_t> SSEHalfConvert;
  std::optional<uint32_t> ResolveTailTarget;
  std::optional<uint32_t> FastSyscall;
  std::optional<uint32_t> InlineArm64GetpidOffset;
  uint32_t InlineGetpidResultReg = 0;
  uint32_t InlineGetpidNrOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.SyscallNr);
  uint64_t InlineGetpidNr = 172;
  uint64_t InlineGetpidRipAdvance = 0;
  std::optional<uint32_t> RawSyscall0;
  std::optional<uint32_t> RawSyscall3;
  std::optional<uint32_t> RawSyscallFlags;
  std::optional<uint32_t> TailBlockType;
  // Optional compile-time pointer to FEX's static NamedVectorConstants table.
  // When provided, LoadNamedVectorConstant emits inline v128.const instead of
  // reading CpuStateFrame::Pointers.NamedVectorConstants at runtime.
  const void* NamedVectorConstants = nullptr;
  bool DirectFlatGuestMemory = false;
  // Emit direct native Wasm IEEE-754 scalar/vector float ops without x86
  // MXCSR checks or SSE runtime helper imports (for non-x86 guests).
  bool NativeFloatMath = false;
  bool UseRelaxedFma = false;
  bool IsArm64Guest = false;
  bool IsX86Guest = false;
  // Adaptive memory32/table32 lowering for memory32 hosts (e.g. vmlinux32.wasm).
  // False preserves 100% zero-overhead bit-identical mem64/table64 emission.
  bool UseMem32Table32 = false;
  // Opt-in FastMem helper hoisting: when true and FastMem* import indices are
  // provided by the host runtime (e.g. memory.o), emit direct calls to shared
  // imports instead of duplicating 74-100 B helper bodies in every block.
  bool HoistFastMemHelpers = false;
  // Opt-in inline FastMem TLB + L0 MRU check (flag 0x2000). Default false so
  // compile-heavy workloads keep compact WafexFastMem* helper calls.
  bool InlineExternalTLB = false;
  // Opt-in: omit the redundant per-block entry cooperative budget/poll check
  // on provably acyclic DAG regions when an outer dispatcher enforces
  // budget==0 and poll between blocks (incompatible with tail chaining).
  bool ElideStraightlineBudgetCheck = false;
  bool EnableMultiblock = false;
  // Opt-in zero-ABI per-block private mutable Wasm-global MIC around Mode 3
  // inline tail lookups. Callers enabling this must emit PrivateGlobalCount
  // mutable i64 globals (init 0) starting at PrivateGlobalBase in ModuleBuilder.
  bool EnablePrivateGlobalMIC = false;
  uint32_t PrivateGlobalBase = 0;
  // Base sentinel import ID for the 12 hoistable FastMem helpers
  // (WasmFastMemKind::Load8..ProbeWriteSpan). Disjoint from Runtime.FunctionImports
  // and ResolveTailTarget so ImportTracker assigns compact indices 1:1 with Builder.
  std::optional<uint32_t> HoistFastMemImportBase;
  // Z2-W616: Disjoint sentinel import ID for hoisted WafexTailProbe helper
  // ((frame: i64, newRip: i64) -> slot: i32 on mem32 / i64 on mem64).
  std::optional<uint32_t> HoistTailProbeImport;
  // Z2-W617: Disjoint sentinel import IDs for hoisted cold MIC epoch guard
  // ((frame: i64) -> ep: i64) and cold SMC redispatch ((frame: i64, payload: i64) -> rip: i64).
  std::optional<uint32_t> HoistMicRefillEpochImport;
  std::optional<uint32_t> HoistSmcExitImport;
  // Z2-W619: Disjoint sentinel import ID for hoisted WafexColdRet helper
  // ((frame: i64, faultRip: i64, flagsAndBudget: i64) -> exitReason: i64).
  std::optional<uint32_t> HoistColdRetImport;
  // Static AOT mode: skip SMC TailCache epoch checks on cross-region direct calls/returns.
  bool OmitDirectModuleEpochCheck = false;
  // When set, CompileWasm64IR keeps global function indices unremapped and
  // places the block function at *DirectFunctionBaseIndex (with InternalHelpers
  // at *DirectFunctionBaseIndex + 1 + i).
  std::optional<uint32_t> DirectFunctionBaseIndex;
  std::span<const WasmDirectModuleTarget> DirectModuleTargets {};
  std::span<const WasmDirectModuleTarget> DirectModuleReturnTargets {};
  std::span<const WasmDirectModuleTarget> DirectModuleIndirectTargets {};

  std::optional<uint32_t> FindDirectModuleTarget(uint64_t GuestRIP) const {
    for (const auto& Target : DirectModuleTargets) {
      if (Target.GuestRIP == GuestRIP) {
        return Target.WasmFuncIndex;
      }
    }
    return std::nullopt;
  }
};

[[nodiscard]] Wasm64IRCompileResult CompileWasm64IR(const IR::IRListView& IR, uint64_t Entry, bool CheckTF,
                                                    std::optional<uint32_t> ThunkImport = std::nullopt,
                                                    const WasmSystemImports& SystemImports = {},
                                                    IR::OpSize GuestAddressSize = IR::OpSize::i64Bit,
                                                    WasmReadOnlyMemoryReader ReadOnlyMemory = {});

namespace Wasm64 {
  // These checks guard unsupported IR and ABI boundaries in release builds too.
  template<typename... Args>
  void Require(bool Condition, const char* Format, const Args&... Values) {
    if (!Condition) {
      ERROR_AND_DIE_FMT(Format, Values...);
    }
  }

  constexpr uint32_t WasmStateParameter = 0;
  constexpr uint32_t WasmGPRLocalBase = 1;
  constexpr uint32_t WasmGPRLocalCount = Wasm64AllocatedGPRCount;
  constexpr uint32_t GuestGPRCount = 16;
  constexpr uint32_t GuestFixedRegisterCount = Wasm64FixedGPRCount; // GPRs followed by fixed PF/AF slots.
  constexpr uint32_t GuestPFRegister = FEXCore::Core::CPUState::PF_AS_GREG;
  constexpr uint32_t GuestAFRegister = FEXCore::Core::CPUState::AF_AS_GREG;
  static_assert(GuestPFRegister == GuestGPRCount && GuestAFRegister == GuestPFRegister + 1 && GuestAFRegister < GuestFixedRegisterCount);
  constexpr uint32_t WasmFixedRegisterLocalBase = WasmGPRLocalBase + WasmGPRLocalCount;
  constexpr uint32_t WasmScratchLocalBase = WasmFixedRegisterLocalBase + GuestFixedRegisterCount;
  constexpr uint32_t WasmScratchLocal0 = WasmScratchLocalBase;
  constexpr uint32_t WasmScratchLocal1 = WasmScratchLocalBase + 1;
  constexpr uint32_t WasmBlockIndexLocal = WasmScratchLocalBase + 2;
  constexpr uint32_t WasmArithmeticResultLocal = WasmScratchLocalBase + 3;
  constexpr uint32_t WasmScratchLocal2 = WasmScratchLocalBase + 4;
  // Per-op scratch local (must not overlap with live foreign-generation tracking across calls).
  // Reused inside individual float/compare ops as a temporary DAZ flag or scalar bit scratch.
  constexpr uint32_t WasmForeignGenerationLocal = WasmScratchLocalBase + 5;
  constexpr uint32_t WasmActiveGuestRIPLocal = WasmScratchLocalBase + 6;
  constexpr uint32_t WasmMemoryResultLocal = WasmScratchLocalBase + 7;
  constexpr uint32_t WasmScratchLocalCount = 8;
  constexpr uint32_t WasmFPRLocalBase = WasmScratchLocalBase + WasmScratchLocalCount;
  constexpr uint32_t WasmFPRLocalCount = Wasm64AllocatedFPRCount;
  constexpr uint32_t WasmFixedFPRLocalBase = WasmFPRLocalBase + WasmFPRLocalCount;
  constexpr uint32_t WasmMemoryVectorLocal = WasmFixedFPRLocalBase + Wasm64FixedFPRCount;
  constexpr uint32_t WasmSystemVectorLocal = WasmMemoryVectorLocal + 1;
  constexpr uint32_t WasmSecondaryVectorLocal = WasmSystemVectorLocal + 1;
  // i256 IR values have an explicit low/high v128 pair for the few lowering
  // paths that support them. Keep these locals after all existing temporaries
  // so the established register and helper local indices remain unchanged.
  constexpr uint32_t WasmFPRHighLocalBase = WasmSecondaryVectorLocal + 1;
  constexpr uint32_t WasmFixedFPRHighLocalBase = WasmFPRHighLocalBase + WasmFPRLocalCount;
  constexpr uint32_t WasmFPRHighLocalCount = WasmFPRLocalCount + Wasm64FixedFPRCount;
  // Dedicated inline fast-path locals for Micro-TLB and bulk string helpers
  // (placed after WasmFPRHighLocalCount so all existing local indices stay unchanged).
  constexpr uint32_t WasmMemFastAddrLocal = WasmFPRHighLocalBase + WasmFPRHighLocalCount;
  constexpr uint32_t WasmMemFastValLocal = WasmMemFastAddrLocal + 1;
  constexpr uint32_t WasmMemFastPtrLocal = WasmMemFastAddrLocal + 2;
  constexpr uint32_t WasmMemFastVecLocal = WasmMemFastAddrLocal + 3;
  constexpr uint32_t WasmNZCVLocal = WasmMemFastAddrLocal + 4;
  constexpr uint32_t WasmPageCacheLocal = WasmNZCVLocal + 1;
  constexpr uint32_t WasmMemorySeqReadTagLocal = WasmNZCVLocal + 2;
  constexpr uint32_t WasmPackedSysFlagsLocal = WasmNZCVLocal + 3;
  constexpr uint32_t WasmStackGuestPageLocal = WasmNZCVLocal + 4;
  constexpr uint32_t WasmStackHostDeltaLocal = WasmNZCVLocal + 5;
  constexpr uint32_t WasmMruReadPageLocal = WasmNZCVLocal + 6;
  constexpr uint32_t WasmMruReadDeltaLocal = WasmNZCVLocal + 7;
  constexpr uint32_t WasmMruWritePageLocal = WasmNZCVLocal + 8;
  constexpr uint32_t WasmMruWriteDeltaLocal = WasmNZCVLocal + 9;
  constexpr uint32_t WasmBudgetLocal = WasmNZCVLocal + 10;
  constexpr uint32_t WasmDeferredRetSrc1Local = WasmNZCVLocal + 11;
  constexpr uint32_t WasmDeferredRetSrc2Local = WasmNZCVLocal + 12;
  constexpr uint32_t WasmDefaultMxcsrLocal = WasmNZCVLocal + 13;
  constexpr uint32_t GuestExtGPRCount = 16;
  constexpr uint32_t WasmExtGPRLocalBase = WasmDefaultMxcsrLocal + 1;
  constexpr uint32_t GuestExtVecCount = 16;
  constexpr uint32_t WasmExtVecLocalBase = WasmExtGPRLocalBase + GuestExtGPRCount;
  constexpr uint32_t WasmMruWrite2PageLocal = WasmExtVecLocalBase + GuestExtVecCount;
  constexpr uint32_t WasmMruWrite2DeltaLocal = WasmMruWrite2PageLocal + 1;
  constexpr uint32_t WasmMruRead2PageLocal = WasmMruWrite2DeltaLocal + 1;
  constexpr uint32_t WasmMruRead2DeltaLocal = WasmMruRead2PageLocal + 1;
  constexpr uint32_t WasmMruWrite3PageLocal = WasmMruRead2DeltaLocal + 1;
  constexpr uint32_t WasmMruWrite3DeltaLocal = WasmMruWrite3PageLocal + 1;
  constexpr uint32_t WasmMruWrite4PageLocal = WasmMruWrite3DeltaLocal + 1;
  constexpr uint32_t WasmMruWrite4DeltaLocal = WasmMruWrite4PageLocal + 1;
  constexpr uint32_t WasmMruRead3PageLocal = WasmMruWrite4DeltaLocal + 1;
  constexpr uint32_t WasmMruRead3DeltaLocal = WasmMruRead3PageLocal + 1;
  constexpr uint32_t WasmMruRead4PageLocal = WasmMruRead3DeltaLocal + 1;
  constexpr uint32_t WasmMruRead4DeltaLocal = WasmMruRead4PageLocal + 1;
  constexpr uint32_t WasmDeferredRetKindLocal = WasmMruRead4DeltaLocal + 1;
  constexpr uint32_t WasmMemFastPtr32Local = WasmDeferredRetKindLocal + 1;
  // C1-w157: dedicated i32 boolean for DeferredCondJumpTail (eliminates i64.extend_i32_u
  // + i32.wrap_i64 round-trips on both w64 and w32).
  constexpr uint32_t WasmDeferredCondBoolLocal = WasmMemFastPtr32Local + 1;
  constexpr uint64_t WasmInvalidStackPageSentinel = UINT64_C(0x5A5A5A5A5A5A5001);

  inline uint64_t ResolveSignedGuestOffset(uint64_t Base, uint32_t Offset) noexcept {
    return Base + static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(Offset)));
  }

  inline std::optional<uint32_t> TryGetExtGPRIndex(uint32_t Offset, IR::OpSize Size) noexcept {
    if (Size != IR::OpSize::i64Bit) {
      return std::nullopt;
    }
    constexpr uint32_t Base = offsetof(FEXCore::Core::CPUState, GuestExt.ExtGPR[0]);
    constexpr uint32_t End = Base + GuestExtGPRCount * sizeof(uint64_t);
    if (Offset < Base || Offset >= End || ((Offset - Base) & 7u) != 0) {
      return std::nullopt;
    }
    return static_cast<uint32_t>((Offset - Base) >> 3);
  }

  inline bool ContextAccessOverlapsExtGPR(uint32_t Offset, uint64_t Bytes) noexcept {
    constexpr uint64_t Base = offsetof(FEXCore::Core::CPUState, GuestExt.ExtGPR[0]);
    constexpr uint64_t End = Base + GuestExtGPRCount * sizeof(uint64_t);
    const uint64_t Start = Offset;
    return Start < End && (Start + Bytes) > Base;
  }

  inline std::optional<uint32_t> TryGetExtVecIndex(uint32_t Offset, IR::OpSize Size) noexcept {
    if (Size != IR::OpSize::i128Bit) {
      return std::nullopt;
    }
    constexpr uint32_t Base = offsetof(FEXCore::Core::CPUState, GuestExt.ExtVec[0][0]);
    constexpr uint32_t End = Base + GuestExtVecCount * 16u;
    if (Offset < Base || Offset >= End || ((Offset - Base) & 15u) != 0) {
      return std::nullopt;
    }
    return static_cast<uint32_t>((Offset - Base) >> 4);
  }

  inline bool ContextAccessOverlapsExtVec(uint32_t Offset, uint64_t Bytes) noexcept {
    constexpr uint64_t Base = offsetof(FEXCore::Core::CPUState, GuestExt.ExtVec[0][0]);
    constexpr uint64_t End = Base + GuestExtVecCount * 16u;
    const uint64_t Start = Offset;
    return Start < End && (Start + Bytes) > Base;
  }


  inline uint32_t LocalForRegister(IR::PhysicalRegister Register) {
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
  inline uint32_t HighLocalForRegister(IR::PhysicalRegister Register) {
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
  uint32_t ScalarSize(IR::OpSize Size);
  uint32_t ContextAccessBytes(IR::OpSize Size);
  void EmitContextLoad(CodeEmitter::FunctionEmitter& Function, uint32_t Offset, IR::OpSize Size);
  void EmitContextStore(CodeEmitter::FunctionEmitter& Function, uint32_t Offset, IR::OpSize Size);
  void ValidateContextAccess(uint32_t Offset, IR::OpSize Size);
  inline void EmitValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry) {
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
  void EmitI32Value(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry);
  void EmitVectorValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry);
  void EmitFPRValue(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value);
  uint32_t MemoryAlignmentLog2(IR::OpSize Align, IR::OpSize AccessSize);
  void EmitMemoryAddress(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Addr,
                         IR::OrderedNodeWrapper Offset, IR::MemOffsetType OffsetType, uint8_t OffsetScale, uint64_t GuestEntry);
  uint32_t RequireIntegerBitWidth(IR::OpSize Size);
  void NormalizeIntegerTop(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size);
  uint64_t LowBitsMask(uint32_t Width);
  void EmitShiftCount(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Count, uint32_t BitWidth,
                      uint64_t GuestEntry);
  void EmitNZCVCondition(CodeEmitter::FunctionEmitter& Function, IR::CondClass Condition);
  uint64_t RequireInlineConstant(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Description);
  void EmitCompareOperand(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t Width,
                          uint64_t GuestEntry, bool Signed = false);
  void EmitSubtractionSignCondition(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, const IR::IROp_CondJump* CondJump,
                                    uint32_t Width, bool SignedOverflow, uint64_t GuestEntry);
  void EmitCondJumpCondition(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, const IR::IROp_CondJump* CondJump,
                             uint64_t GuestEntry, bool Invert = false, bool AllowNonCanonicalTruthy = false);
  struct GuestRegisterMask {
    uint32_t GPRMask = 0;
    bool PF = false;
    bool AF = false;
    bool NZCV = false;
    uint32_t XMMMask = 0;
    uint16_t ExtGPRMask = 0;
    uint16_t ExtVecMask = 0;

    static constexpr GuestRegisterMask All() {
      return {0xFFFFu, true, true, true, 0xFFFFu, 0u, 0u};
    }
  };

  void EmitUnsupported(const IR::IROp_Header* IROp);
  void EmitMaterializeGuestRegisters(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask);
  void EmitRestoreGuestRegisters(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask);
  void EmitBeginForeignCall(CodeEmitter::FunctionEmitter& Function);
  void EmitFinishPureForeignCall(CodeEmitter::FunctionEmitter& Function);
  void EmitFinishForeignCall(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask);
  void EmitPublishGuestRIP(CodeEmitter::FunctionEmitter& Function);
  struct WasmFastMemTracker;
  struct WasmPrivateGlobalMICTracker {
    // Cap private mutable globals per block (<= 10 dynamic 3-global or 16 const 2-global exits;
    // covers py_re_6448ab's 13 distinct const exit RIPs without spilling to FallbackDynMicBase).
    static constexpr uint32_t MaxGlobals = 32u;
    uint32_t BaseIndex = 0;
    uint32_t Allocated = 0;

    std::optional<uint32_t> Allocate(uint32_t Count) noexcept {
      if (Count == 0 || Allocated + Count > MaxGlobals) {
        return std::nullopt;
      }
      const uint32_t Start = BaseIndex + Allocated;
      Allocated += Count;
      return Start;
    }
  };
  void EmitFlushLocalBudget(CodeEmitter::FunctionEmitter& Function);
  void EmitFlushDeferredSyscallR11(CodeEmitter::FunctionEmitter& Function, WasmFastMemTracker* FastMem = nullptr);
  bool TryGetIntegerConstant(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t& Out);
  bool TryGetRIPConstant(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry, uint64_t& Out);
  void EmitTailExitSequence(CodeEmitter::FunctionEmitter& Function, const GuestRegisterMask& Mask,
                            const WasmSystemImports* SystemImports, WasmImportTracker* ImportTracker,
                            bool CheckCsIdx = true, bool Is64BitGuest = false,
                            std::optional<uint64_t> ConstNewRIP = std::nullopt, uint64_t GuestEntry = 0,
                            fextl::vector<size_t>* SelfReturnCallRelocs = nullptr,
                            bool HasLocalBudget = false, bool HasDeferredSyscallR11 = false,
                            WasmFastMemTracker* FastMem = nullptr, bool IsReturnExit = false,
                            fextl::vector<size_t>* TailProbeRelocs = nullptr,
                            WasmPrivateGlobalMICTracker* PrivateGlobalMIC = nullptr,
                            bool IsIndirectCallExit = false);

  using BlockIndexMap = fextl::unordered_map<uint32_t, uint32_t>;
  using SpillLocalMap = fextl::unordered_map<uint64_t, uint32_t>;
  uint64_t SpillLocalKey(uint32_t Slot, IR::RegClass Class);

  struct WasmFastMemTracker {
    struct HelperSpec {
      WasmFastMemKind Kind;
      uint32_t FallbackLocalImport;
    };
    struct CallReloc {
      size_t PatchOffset;
      uint8_t HelperSlot;
    };

    std::array<int8_t, static_cast<size_t>(WasmFastMemKind::Count)> Slots;
    fextl::vector<HelperSpec> Specs;
    fextl::vector<CallReloc> Relocs;

    static constexpr uint32_t HoistableFastMemCount = 12u;
    WasmImportTracker* HoistTracker = nullptr;
    uint32_t HoistImportBase = 0;

    static constexpr bool IsHoistableKind(WasmFastMemKind Kind) noexcept {
      return static_cast<uint32_t>(Kind) < HoistableFastMemCount;
    }

    WasmFastMemTracker() {
      Slots.fill(-1);
    }

    uint8_t Register(WasmFastMemKind Kind, uint32_t FallbackLocalImport) {
      const size_t Idx = static_cast<size_t>(Kind);
      if (Slots[Idx] >= 0) {
        return static_cast<uint8_t>(Slots[Idx]);
      }
      const uint8_t Slot = static_cast<uint8_t>(Specs.size());
      Slots[Idx] = static_cast<int8_t>(Slot);
      Specs.push_back({Kind, FallbackLocalImport});
      return Slot;
    }

    void EmitCall(CodeEmitter::FunctionEmitter& Function, WasmFastMemKind Kind, uint32_t FallbackLocalImport) {
      if (HoistTracker && IsHoistableKind(Kind)) {
        Function.Call(HoistTracker->Map(HoistImportBase + static_cast<uint32_t>(Kind)));
        return;
      }
      const uint8_t Slot = Register(Kind, FallbackLocalImport);
      Relocs.push_back({Function.CallPlaceholder(), Slot});
    }
  };

  // One lowering session retains locals and CPU state across its IR blocks.
  struct LoweringContext {
    CodeEmitter::FunctionEmitter& Function;
    const IR::IRListView& IR;
    uint64_t GuestEntry;
    std::optional<uint32_t> ThunkImport;
    const BlockIndexMap& BlockIndexByNode;
    bool SawTerminator = false;
    const SpillLocalMap* SpillLocals = nullptr;
    uint32_t SHA256LocalBase = 0;
    const WasmSystemImports* SystemImports = nullptr;
    uint64_t CurrentGuestRIP = 0;
    bool PendingGuestRIP = false;
    bool DeferredFastSpanGuestRIP = false;
    void EmitPendingGuestRIP() {
      // Z2 W336-W342: Inside proven-fault-free EmitMode::Fast spans (no CheckTF),
      // per-op LocalSet(WasmActiveGuestRIPLocal) stores are dead; defer and
      // flush once on EmitMode::Fast exit.
      if (CanElideDeadGuestRIPInFastSpan(Span.Mode == MemorySpan::EmitMode::Fast, CheckTF, false)) {
        DeferredFastSpanGuestRIP = true;
        return;
      }
      Function.I64Const(std::bit_cast<int64_t>(CurrentGuestRIP));
      Function.LocalSet(WasmActiveGuestRIPLocal);
      DeferredFastSpanGuestRIP = false;
    }
    uint32_t SharedColdExitDepth = 0;
    uint32_t EntryColdReloadGPRMask = 0;
    uint8_t EntryColdReloadFlagMask = 0; // bit0=PF, bit1=AF, bit2=NZCV
    uint32_t SharedSmcColdExitDepth = 0;
    uint32_t SharedInvalidateExitDepth = 0;
    uint32_t SharedTailDispatchDepth = 0;
    uint32_t SharedTailExitDepth = 0;
    GuestRegisterMask CommonTailDirtyRegisters {};
    uint32_t DispatchLoopDepth = 0;
    uint32_t BlockBodyDepth = 0;
    // H2-w293/w295: Zero-call inner MRU loop (break out to cold miss tail).
    std::optional<uint32_t> MruMissBreakDepth {};
    bool* MruMissBreakEmitted = nullptr;
    bool MruMissSkipL0Check = false;
    uint32_t MruMissExtraDepth = 0;
    uint32_t MruInnerLoopLastBlock = 0;
    std::optional<uint32_t> MruInnerLoopHeaderBlock {};
    // In the nested block layout, label zero leads to the next IR body.
    // The linear search layout has no such labels.
    std::optional<uint32_t> NextBlockIndex {};
    bool LoopStartsAtEntry = false;
    IR::OpSize GuestAddressSize = IR::OpSize::i64Bit;
    bool WritesCsIdx = true;
    GuestRegisterMask UsedRegisters = GuestRegisterMask::All();
    GuestRegisterMask DirtyRegisters = GuestRegisterMask::All();
    GuestRegisterMask ExitDirtyRegisters = GuestRegisterMask::All();
    uint32_t ExternalExitFunctionCount = 0;
    WasmImportTracker* ImportTracker = nullptr;
    WasmFastMemTracker* FastMem = nullptr;
    WasmPrivateGlobalMICTracker* PrivateGlobalMIC = nullptr;
    std::optional<uint64_t> LastConstantRIP {};
    std::optional<uint64_t> LastConstantArm64SyscallNr {};
    std::array<uint64_t, Wasm64AllocatedGPRCount> KnownGPRConstants;
    std::array<uint64_t, Wasm64FixedGPRCount> KnownFixedGPRConstants;
    uint32_t KnownGPRConstMask = 0;
    uint32_t KnownFixedGPRConstMask = 0;
    WasmReadOnlyMemoryReader ReadOnlyMemory {};
    fextl::vector<uint64_t>* ExtraCodePages = nullptr;
    std::array<uint64_t, Wasm64AllocatedGPRCount> KnownReadOnlyBasePage;
    std::array<uint64_t, Wasm64FixedGPRCount> KnownFixedReadOnlyBasePage;
    uint32_t KnownROBasePageMask = 0;
    uint32_t KnownFixedROBasePageMask = 0;
    // H2-w362: BB-local zero-extended i32 GPR tracking (strictly cleared on any
    // clobber, merge, call, thunk, MRU cold-tail, or overlapping StoreContext).
    uint32_t KnownZeroExt32GPRMask = 0;
    uint32_t KnownFixedZeroExt32GPRMask = 0;
    static_assert(Wasm64AllocatedGPRCount <= 32 && Wasm64FixedGPRCount <= 32,
                  "H2-w362 zero-ext32 masks require <= 32 GPRs each");
    bool TryResolveConstantValue(IR::OrderedNodeWrapper Value, uint64_t& Out) const;
    void SetKnownGPRConstant(IR::PhysicalRegister Reg, std::optional<uint64_t> Value);
    void ClearKnownGPRConstants();
    bool IsKnownZeroExt32Wrapper(IR::OrderedNodeWrapper Value) const;
    void SetKnownZeroExt32GPR(IR::PhysicalRegister Reg, bool IsZExt32);
    std::optional<uint64_t> TryResolveReadOnlyBasePage(IR::OrderedNodeWrapper Value) const;
    void SetKnownReadOnlyBasePage(IR::PhysicalRegister Reg, std::optional<uint64_t> Page);
    void ClearKnownReadOnlyBasePages();
    struct EntryPointTarget {
      uint64_t GuestRIP;
      uint32_t BlockIndex;
    };
    const fextl::vector<EntryPointTarget>* EntryPointTargets = nullptr;
    const fextl::vector<EntryPointTarget>* ReturnTargets = nullptr;
    struct FusedNZCVSelectInfo {
      IR::OrderedNodeWrapper Cmp1 {};
      IR::OrderedNodeWrapper Cmp2 {};
      IR::OpSize CompareSize {IR::OpSize::i64Bit};
      bool IsTest {false};
    };
    const FusedNZCVSelectInfo* ActiveFusedNZCVSelect {nullptr};
    bool CheckTF = false;
    fextl::vector<size_t>* SelfReturnCallRelocs = nullptr;
    bool HasHoistedPageCache = false;
    bool HasHoistedSysFlags = false;
    bool HasHoistedStackPage = false;
    bool HasMruPageCache = false;
    bool HasDualWriteMru = false;
    // H2-w384: BB-local same-page span verification tracker (strictly separated
    // read vs write permission; cleared on any call, branch, label, or base write).
    struct ProvenPageSpan {
      uint32_t BaseLocal = UINT32_MAX;
      uint32_t MinOff = 0;
      uint32_t MaxEnd = 0;
      bool IsValidFor(uint32_t Local, uint32_t Off, uint32_t Width) const noexcept {
        if (BaseLocal == UINT32_MAX || Local != BaseLocal || Width == 0 || MaxEnd == 0 || MaxEnd > 4096u) {
          return false;
        }
        if (Off < MinOff || Off > MaxEnd || Width > (MaxEnd - Off)) {
          return false;
        }
        return true;
      }
      void Clear() noexcept { BaseLocal = UINT32_MAX; MinOff = 0; MaxEnd = 0; }
    };
    ProvenPageSpan ProvenReadPageSpan {};
    ProvenPageSpan ProvenWritePageSpan {};
    void ClearProvenPageSpans() noexcept {
      ProvenReadPageSpan.Clear();
      ProvenWritePageSpan.Clear();
    }
    bool TryMatchProvenPageSpan(bool IsLoad, uint32_t Local, uint32_t Off, uint32_t Width) const noexcept {
      return (IsLoad ? ProvenReadPageSpan : ProvenWritePageSpan).IsValidFor(Local, Off, Width);
    }
    // H2-w387: Single-use caller hint consumed & cleared by EmitGuestMemory*.
    struct CoalescedSpanHint {
      uint32_t BaseLocal = UINT32_MAX;
      uint32_t Offset = 0;
      bool IsLoad = false;
      void Clear() noexcept { BaseLocal = UINT32_MAX; Offset = 0; IsLoad = false; }
    };
    CoalescedSpanHint ActiveCoalescedSpan {};
    bool HasMultiPageBucketMru = false;
    bool HasQuadReadMru = false;
    std::array<uint32_t, 4> QuadReadMruBases {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    bool HasLocalBudget = false;
    bool ExactInsnBudgetMode = false;
    uint32_t CurrentBlockGuestInsns = 0;
    uint32_t CurrentBlockCompletedInsns = 0;
    bool CurrentBlockSeenMarker = false;
    bool PendingCarryInvert = false;
    bool HasHoistedFastSyscall = false;
    bool HasDeferredSyscallR11 = false;
    bool HasHoistedDefaultMxcsr = false;
    // H2-w350 + H3-w274: Per-BB bitmask of FPRFixed [0..15] (bits 0..15) and
    // allocated FPR [0..30] (bits 16..46) locals guaranteed FTZ-flushed along
    // the MXCSR==0x9FC0 path (valid only when HasHoistedDefaultMxcsr == true,
    // which guarantees !WritesMXCSR). Cleared at BB start, control-flow/calls,
    // and on any non-0x9FC0-flushed write to dst.
    static_assert(Wasm64FixedFPRCount + Wasm64AllocatedFPRCount <= 64u,
                  "FlushedF32XmmMask must cover all FPRFixed + FPR locals");
    uint64_t FlushedF32XmmMask = 0;

    static inline std::optional<uint32_t> FlushedF32XmmBit(IR::PhysicalRegister Reg) noexcept {
      if (Reg.IsInvalid()) {
        return std::nullopt;
      }
      if (Reg.AsRegClass() == IR::RegClass::FPRFixed && Reg.Reg < Wasm64FixedFPRCount) {
        return static_cast<uint32_t>(Reg.Reg);
      }
      if (Reg.AsRegClass() == IR::RegClass::FPR && Reg.Reg < Wasm64AllocatedFPRCount) {
        return static_cast<uint32_t>(Wasm64FixedFPRCount + Reg.Reg);
      }
      return std::nullopt;
    }
    // H2-w352: When nonzero, caller hoisted the MXCSR mode check over a contiguous
    // pure f32x4 run (1=0x1F80 native, 2=0x9FC0 FTZ+DAZ, 3=slow fallback).
    uint8_t ForcedMxcsrRunMode = 0;
    bool CacheExtGPR = false;
    bool CacheExtVec = false;
    bool CurrentStoreValueDeadAfterOp = false;
    // H2-w330: lazy i32 scratch locals for EmitI32AddSubFlags operand caching.
    uint32_t FlagI32ScratchLeft = UINT32_MAX;
    uint32_t FlagI32ScratchRight = UINT32_MAX;
    // H2-w355: lazy i64 scratch local holding exact `(Base & ~WasmMemoryPageMask)`
    // when unconditionally hoisted for >=2 consecutive same-base (disp=0) memops
    // in one BB (zero stale-page risk even when a cold miss executes).
    uint32_t CachedPageMaskScratch = UINT32_MAX;
    uint32_t CachedPageBaseRaw = 0;
    bool CachedPageBaseValid = false;
    bool HasLastSnapshotLocation = false;
    uint64_t LastSnapshotAccessPC = 0;
    uint64_t LastSnapshotCompleted = 0;
    uint32_t StackBaseLocal = WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RSP;
    uint32_t VerifiedAlign16BaseKey = 0;
    uint64_t VerifiedAlign16BaseID = 0;
    uint32_t VerifiedAlign16DispMod16 = 0;
    // H3-w276: BB-local verified single-page span proof for constant-offset
    // same-base Emit64BitSpanProbe hoisting (strictly perm-ordered: Write
    // satisfies Read/Write; Read satisfies Read only). Cleared on base def,
    // call/branch/invalidation, delta overwrite, or ResetBlockMruHints().
    bool VerifiedSpanValid = false;
    bool VerifiedSpanHasWrite = false;
    uint32_t VerifiedSpanBaseLocal = UINT32_MAX;
    uint32_t VerifiedSpanBaseRaw = 0;
    uint32_t VerifiedSpanDeltaLocal = UINT32_MAX;
    int64_t VerifiedSpanLow = 0;
    int64_t VerifiedSpanHigh = 0;
    // H3-w293: 2nd verified span slot for alternating 2-base loops (e.g. libz deflate_ab78).
    bool VerifiedSpan2Valid = false;
    bool VerifiedSpan2HasWrite = false;
    uint32_t VerifiedSpan2BaseLocal = UINT32_MAX;
    uint32_t VerifiedSpan2BaseRaw = 0;
    uint32_t VerifiedSpan2DeltaLocal = UINT32_MAX;
    int64_t VerifiedSpan2Low = 0;
    int64_t VerifiedSpan2High = 0;
    std::array<uint32_t, 8> BlockStoreBaseLocals {};
    uint32_t BlockStoreBaseCount = 0;
    std::array<uint32_t, 8> BlockWriteSlot1Locals {};
    uint32_t BlockWriteSlot1Count = 0;
    std::array<uint32_t, 64> RegBaseLocals;

    void ResetBlockMruHints() noexcept {
      VerifiedAlign16BaseKey = 0;
      VerifiedAlign16BaseID = 0;
      VerifiedAlign16DispMod16 = 0;
      CachedPageBaseRaw = 0;
      CachedPageBaseValid = false;
      VerifiedSpanValid = false;
      VerifiedSpanHasWrite = false;
      VerifiedSpanBaseLocal = UINT32_MAX;
      VerifiedSpanBaseRaw = 0;
      VerifiedSpanDeltaLocal = UINT32_MAX;
      VerifiedSpanLow = 0;
      VerifiedSpanHigh = 0;
      VerifiedSpan2Valid = false;
      VerifiedSpan2HasWrite = false;
      VerifiedSpan2BaseLocal = UINT32_MAX;
      VerifiedSpan2BaseRaw = 0;
      VerifiedSpan2DeltaLocal = UINT32_MAX;
      VerifiedSpan2Low = 0;
      VerifiedSpan2High = 0;
      BlockStoreBaseCount = 0;
      BlockWriteSlot1Count = 0;
      RegBaseLocals.fill(UINT32_MAX);
    }

    // Z3-w296: Invalidate any VerifiedSpan/VerifiedSpan2 entry backed by DeltaLocal
    // so mutating an MRU delta (Read/Read2/Write/Bucket/Quad) can never alias a
    // prior RW proof onto a different guest page (incl. W-only Perms=2 pages).
    void InvalidateVerifiedSpansForDelta(uint32_t DeltaLocal) noexcept {
      if (VerifiedSpanValid && VerifiedSpanDeltaLocal == DeltaLocal) {
        VerifiedSpanValid = false;
        VerifiedSpanBaseRaw = 0;
        VerifiedSpanDeltaLocal = UINT32_MAX;
      }
      if (VerifiedSpan2Valid && VerifiedSpan2DeltaLocal == DeltaLocal) {
        VerifiedSpan2Valid = false;
        VerifiedSpan2BaseRaw = 0;
        VerifiedSpan2DeltaLocal = UINT32_MAX;
      }
    }

    // H2-w355: Store `(WasmMemFastAddrLocal & ~WasmMemoryPageMask)` into TargetPageLocal,
    // reusing CachedPageMaskScratch when Base+0 was unconditionally hoisted in this BB.
    void EmitSetMaskedPageFromAddr(IR::OrderedNodeWrapper Addr, IR::OrderedNodeWrapper Offset, uint32_t TargetPageLocal) {
      if (CachedPageBaseValid && CachedPageMaskScratch != UINT32_MAX &&
          Offset.IsInvalid() && !Addr.IsInvalid() && !Addr.IsImmediate()) {
        const IR::PhysicalRegister Reg {IR.GetNode(Addr)};
        if (!Reg.IsInvalid() && Reg.Raw == CachedPageBaseRaw) {
          Function.LocalGet(CachedPageMaskScratch);
          Function.LocalSet(TargetPageLocal);
          return;
        }
      }
      Function.LocalGet(WasmMemFastAddrLocal);
      Function.I64Const(std::bit_cast<int64_t>(~uint64_t {4095ull}));
      Function.I64And();
      Function.LocalSet(TargetPageLocal);
    }

    uint8_t GetWriteSlotForBaseLocal(uint32_t BaseLocal) const noexcept {
      if (!HasDualWriteMru || BaseLocal == UINT32_MAX) {
        return 0;
      }
      for (uint32_t I = 0; I < BlockWriteSlot1Count; ++I) {
        if (BlockWriteSlot1Locals[I] == BaseLocal) {
          return 1;
        }
      }
      return 0;
    }

    bool IsStoreBaseLocal(uint32_t BaseLocal) const noexcept {
      if (BaseLocal == UINT32_MAX) {
        return false;
      }
      for (uint32_t I = 0; I < BlockStoreBaseCount; ++I) {
        if (BlockStoreBaseLocals[I] == BaseLocal) {
          return true;
        }
      }
      return false;
    }

    std::pair<uint32_t, uint32_t> GetWriteMruLocals(uint32_t BaseLocal) const noexcept {
      if (GetWriteSlotForBaseLocal(BaseLocal) == 1) {
        return {WasmMruWrite2PageLocal, WasmMruWrite2DeltaLocal};
      }
      return {WasmMruWritePageLocal, WasmMruWriteDeltaLocal};
    }

    static std::pair<uint32_t, uint32_t> GetBucketWriteMruLocals(uint32_t Bucket) noexcept {
      switch (Bucket & 3u) {
      case 1: return {WasmMruWrite2PageLocal, WasmMruWrite2DeltaLocal};
      case 2: return {WasmMruWrite3PageLocal, WasmMruWrite3DeltaLocal};
      case 3: return {WasmMruWrite4PageLocal, WasmMruWrite4DeltaLocal};
      default: return {WasmMruWritePageLocal, WasmMruWriteDeltaLocal};
      }
    }

    static std::pair<uint32_t, uint32_t> GetBucketReadMruLocals(uint32_t Bucket) noexcept {
      switch (Bucket & 3u) {
      case 1: return {WasmMruRead2PageLocal, WasmMruRead2DeltaLocal};
      case 2: return {WasmMruRead3PageLocal, WasmMruRead3DeltaLocal};
      case 3: return {WasmMruRead4PageLocal, WasmMruRead4DeltaLocal};
      default: return {WasmMruReadPageLocal, WasmMruReadDeltaLocal};
      }
    }

    static uint32_t ExtractStaticPageBucket(const IR::IRListView& IRView, IR::OrderedNodeWrapper Addr,
                                            IR::OrderedNodeWrapper Offset = IR::OrderedNodeWrapper {},
                                            int64_t ExtraOffset = 0) noexcept {
      int64_t Total = ExtraOffset;
      auto TryConst = [&](IR::OrderedNodeWrapper W, int64_t& Out) noexcept -> bool {
        if (W.IsInvalid() || W.IsImmediate()) {
          return false;
        }
        const auto* H = IRView.GetOp<IR::IROp_Header>(W);
        if (H->Op == IR::IROps::OP_CONSTANT) {
          Out = static_cast<int64_t>(IRView.GetOp<IR::IROp_Constant>(W)->Constant);
          return true;
        }
        if (H->Op == IR::IROps::OP_INLINECONSTANT) {
          Out = static_cast<int64_t>(IRView.GetOp<IR::IROp_InlineConstant>(W)->Constant);
          return true;
        }
        return false;
      };
      int64_t ConstOff = 0;
      if (TryConst(Offset, ConstOff)) {
        Total += ConstOff;
      }
      IR::OrderedNodeWrapper Cur = Addr;
      for (int Depth = 0; Depth < 4 && !Cur.IsInvalid() && !Cur.IsImmediate(); ++Depth) {
        const auto* H = IRView.GetOp<IR::IROp_Header>(Cur);
        if (H->Op == IR::IROps::OP_COPY) {
          Cur = IRView.GetOp<IR::IROp_Copy>(Cur)->Source;
          continue;
        }
        if (H->Op == IR::IROps::OP_ADD) {
          const auto* Add = IRView.GetOp<IR::IROp_Add>(Cur);
          if (TryConst(Add->Src2, ConstOff)) {
            Total += ConstOff;
            Cur = Add->Src1;
            continue;
          }
          if (TryConst(Add->Src1, ConstOff)) {
            Total += ConstOff;
            Cur = Add->Src2;
            continue;
          }
          break;
        }
        if (H->Op == IR::IROps::OP_WASMADDRSCALEADD) {
          Total += static_cast<int64_t>(IRView.GetOp<IR::IROp_WasmAddrScaleAdd>(Cur)->Disp);
          break;
        }
        break;
      }
      return static_cast<uint32_t>((static_cast<uint64_t>(Total) >> 12) & 3u);
    }

    bool IsQuadReadMruBase(uint32_t BaseLocal) const noexcept {
      if (!HasQuadReadMru || BaseLocal == UINT32_MAX) {
        return false;
      }
      for (uint32_t B : QuadReadMruBases) {
        if (B == BaseLocal) {
          return true;
        }
      }
      return false;
    }

    void GetReadMruLocals(uint32_t BaseLocal, bool FallbackPreferWrite,
                          uint32_t& FirstPageLocal, uint32_t& FirstDeltaLocal,
                          uint32_t& SecondPageLocal, uint32_t& SecondDeltaLocal) const noexcept {
      // Z2 W374: Pure-store inline probes may cache W-only (Perms=2, Read bit clear) pages in
      // WasmMruWrite* locals. Never reuse WasmMruWrite* to authorize guest reads; consult only
      // WasmMruRead* slots populated by Read/RW (Perms&1) probes.
      (void)FallbackPreferWrite;
      if (HasQuadReadMru && BaseLocal != UINT32_MAX) {
        for (uint32_t I = 0; I < QuadReadMruBases.size(); ++I) {
          if (QuadReadMruBases[I] == BaseLocal) {
            const auto [P1, D1] = GetBucketReadMruLocals(I);
            const auto [P2, D2] = GetBucketReadMruLocals((I + 1u) & 3u);
            FirstPageLocal = P1;
            FirstDeltaLocal = D1;
            SecondPageLocal = P2;
            SecondDeltaLocal = D2;
            return;
          }
        }
      }
      FirstPageLocal = WasmMruReadPageLocal;
      FirstDeltaLocal = WasmMruReadDeltaLocal;
      SecondPageLocal = WasmMruRead2PageLocal;
      SecondDeltaLocal = WasmMruRead2DeltaLocal;
    }

    static std::optional<uint32_t> SlotIndexForReg(IR::PhysicalRegister Reg) noexcept {
      if (Reg.AsRegClass() == IR::RegClass::GPRFixed && Reg.Reg < GuestGPRCount) {
        return static_cast<uint32_t>(Reg.Reg);
      }
      if (Reg.AsRegClass() == IR::RegClass::GPR && Reg.Reg < WasmGPRLocalCount) {
        return GuestGPRCount + Reg.Reg;
      }
      return std::nullopt;
    }

    uint32_t ResolveBaseLocal(IR::OrderedNodeWrapper Addr) const noexcept {
      if (Addr.IsInvalid()) {
        return UINT32_MAX;
      }
      if (!Addr.IsImmediate()) {
        const auto* Header = IR.GetOp<IR::IROp_Header>(Addr);
        if (Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
          return UINT32_MAX;
        }
      }
      const IR::PhysicalRegister Reg = Addr.IsImmediate() ? IR::PhysicalRegister(Addr) : IR::PhysicalRegister(IR.GetNode(Addr));
      if (const auto Slot = SlotIndexForReg(Reg)) {
        if (*Slot < RegBaseLocals.size() && RegBaseLocals[*Slot] != UINT32_MAX) {
          return RegBaseLocals[*Slot];
        }
        return LocalForRegister(Reg);
      }
      return UINT32_MAX;
    }
    std::optional<uint64_t> DeferredSyscallRipStore {};
    struct DeferredReturnFlagsState {
      uint32_t Width = 0; // 32 or 64
      bool IsSub = false;
      bool ReplayCarryInvert = false;
      bool ReplayPF = false;
      bool ReplayAF = false;
      IR::OpSize AfHelperSize = IR::OpSize::i64Bit;
    };
    std::optional<DeferredReturnFlagsState> ActiveDeferredReturnFlags {};
    void EmitDeferredReturnFlagsReplay();
    struct ColdLoadFlagReplayState {
      enum class Kind : uint8_t {
        AddSub = 0,
        ShrImm = 1,
        ShlImm = 2,
        SarImm = 3,
      };
      Kind ReplayKind = Kind::AddSub;
      uint8_t ShiftAmt = 0; // Shift imm kinds only: strictly in [1, Width - 1]
      uint32_t Width = 0;   // 32 or 64
      bool IsSub = false;
      bool InvertCarry = false;
      bool Src1IsDest = false;
      bool Src2IsImm = false;
      uint32_t DestLocal = 0;
      uint32_t Src1Local = 0;
      uint32_t Src2Local = 0;
      uint64_t Src2Imm = 0;
    };
    std::optional<ColdLoadFlagReplayState> ActiveColdLoadFlagReplay {};
    void EmitColdLoadFlagReplay();
    std::function<void()> EmitColdEdgeFlagReplay {};
    uint8_t RegionDeferredExtRetFlagKinds {0};
    void EmitRegionDeferredExtRetFlagsReplay();

    // Per-block, in emission order. A Flat32 group can also contain stores.
    // The host addresses are valid only on the successful arm of the probe.
    struct MemorySpan {
      enum class EmitMode : uint8_t {
        PerOp = 0,
        Fast = 1,
        Slow = 2,
      };
      std::array<int32_t, 16> Offsets;
      std::array<IR::Ref, 16> ElidedAlignNodes;
      uint32_t ElidedAlignCount {};
      uint32_t WriteMask {};
      uint32_t StreamMask {};
      uint32_t VectorMask {};
      uint32_t Next {};
      uint32_t Count {};
      IR::Ref LastNode = nullptr;
      EmitMode Mode = EmitMode::PerOp;
      bool Stream0Ptr32Valid {false};

      bool IsElidedAlignNode(IR::Ref Node) const noexcept {
        for (uint32_t I = 0; I < ElidedAlignCount; ++I) {
          if (ElidedAlignNodes[I] == Node) {
            return true;
          }
        }
        return false;
      }

      bool NextIsStore() const {
        return (WriteMask & (1U << Next)) != 0;
      }
      bool NextUsesSecondStream() const {
        return (StreamMask & (1U << Next)) != 0;
      }
      bool NextIsVector() const {
        return (VectorMask & (1U << Next)) != 0;
      }
    } Span {};
    uint32_t SkipStackPopOps = 0;
    IR::Ref SkipStackPushUntil = nullptr;

    void CallImport(uint32_t GlobalIndex) const {
      Function.Call(ImportTracker != nullptr ? ImportTracker->Map(GlobalIndex) : GlobalIndex);
    }

    bool EmitFastMemCall(WasmFastMemKind Kind, uint32_t FallbackGlobalImport) const {
      if (FastMem == nullptr) {
        return false;
      }
      if (FastMem->HoistTracker && WasmFastMemTracker::IsHoistableKind(Kind)) {
        // Hoisted FastMem helper carries its own fallback import in the helper module.
        // Do not register FallbackGlobalImport in the block's ImportTracker.
        FastMem->EmitCall(Function, Kind, 0u);
        return true;
      }
      const uint32_t LocalImport =
        ImportTracker != nullptr ? ImportTracker->Map(FallbackGlobalImport) : FallbackGlobalImport;
      FastMem->EmitCall(Function, Kind, LocalImport);
      return true;
    }

    bool EmitFastMemMemoryCall(WasmFastMemKind Kind, uint32_t FallbackGlobalImport) const {
      if (FastMem == nullptr) {
        return false;
      }
      if (GuestAddressSize == IR::OpSize::i64Bit) {
        Require(HasHoistedPageCache, "Wasm64 FastMem memory helper requires hoisted PageCache locals");
        Function.LocalGet(WasmPageCacheLocal);
        Function.LocalGet(WasmMemorySeqReadTagLocal);
      }
      return EmitFastMemCall(Kind, FallbackGlobalImport);
    }

    uint32_t GetBlockIndex(IR::OrderedNodeWrapper Target, const char* BranchKind) const;
    void Op_Constant(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_EntrypointOffset(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_ConditionalSelect(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_LoadRegister(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_LoadFlag(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_StoreRegister(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_StoreFlag(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_LoadContext(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_StoreContext(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_FormContextAddress(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_LoadMem(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_StoreMem(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_LoadConditionFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_StoreConditionFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_LoadDirectionFlag(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Thunk(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Jump(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_CondJump(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Syscall(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Copy(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Add(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Sub(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmMAdd(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmAddrScaleAdd(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmBitfieldAndShift(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmRotXor(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmXorMul(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmMaskALU(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmShiftALU(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmBitSelect(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmExtendALU(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmMinMax(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmAbs(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_WasmThreeWayCmp(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_AddSubFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_AddSubNoFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void EmitAddSubFlags(IR::OrderedNodeWrapper Left, IR::OrderedNodeWrapper Right, uint32_t Width, bool Subtract,
                         std::optional<uint32_t> Destination = std::nullopt);
    void Op_Not(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Bitwise(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_OrShift(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Shift(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Rotate(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_InsertBits(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_ExtractBits(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Parity(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_ExitFunction(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Multiply(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Atomic(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Fence(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Vector(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_CarryArithmetic(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_TestFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_RmifNZCV(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_SetSmallNZV(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_AndWithFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_AndNoFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Stack(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Neg(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_BitCount(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_ByteSwap(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_Spill(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_StringMemory(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_SystemInfo(IR::Ref CodeNode, const IR::IROp_Header* IROp);
    void Op_VectorTransfer(IR::Ref CodeNode, const IR::IROp_Header* IROp);
  };

  void EmitRegionDeferredExtRetFlagsReplay(CodeEmitter::FunctionEmitter& Function, uint8_t Kinds);

  void EmitAtomicPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitConditionalFlags(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitTSOScalarLoad(LoweringContext& Context, IR::OpSize Size);
  void EmitTSOScalarStore(LoweringContext& Context, IR::OpSize Size);
  void EmitVectorConditionalSelect(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorPairwiseLong(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitCmpPairZ(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitBitManipulation(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitProcessorInfo(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  std::optional<int32_t> ReadSpanDisplacement(const IR::IRListView& IR, IR::OrderedNodeWrapper Value);
  void BeginFlatSpan(LoweringContext& Context, IR::Ref First);
  struct Planned64BitSpanStream {
    IR::PhysicalRegister Base = IR::PhysicalRegister::Invalid();
    IR::PhysicalRegister Index = IR::PhysicalRegister::Invalid();
    uint32_t BaseLocal {UINT32_MAX};
    uint32_t IndexLocal {UINT32_MAX};
    uint8_t Shift {0};
    int32_t Low {0};
    int32_t High {0};
    uint32_t Count {0};
    uint32_t RequiredAlign {0};
    bool HasRead {false};
    bool HasWrite {false};
  };
  struct Planned64BitSpan {
    Planned64BitSpanStream Stream0 {};
    Planned64BitSpanStream Stream1 {};
  };
  std::optional<Planned64BitSpan> Plan64BitSpan(LoweringContext& Context, IR::Ref First);
  void Emit64BitSpanProbe(LoweringContext& Context, const Planned64BitSpan& Plan, std::optional<uint32_t> SlowBranchDepth);
  void EmitScalarCompound(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitMemoryPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorShuffle(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorIntegerInsert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitScalarIntegerToFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitX87FloatToInteger(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper Scalar, IR::OpSize SourceSize,
                             IR::OpSize DestinationSize, bool Truncate);
  void EmitVectorFromGPR(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorRoundedNarrow(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitScalarFloatRound(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorFloatInteger(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorWiden(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorSignedWidenShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorSaturatingShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitSSEConvertF32ToF64Lane(CodeEmitter::FunctionEmitter& Function, uint8_t Lane);
  void EmitVectorFloatWidenHigh(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorNonTemporal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  uint32_t TryEmitVectorNonTemporalRun(LoweringContext& Context, IR::Ref FirstNode, const IR::IROp_Header* FirstOp,
                                       std::array<IR::Ref, 4>& ConsumedOut);

  // Bit-exact IEEE-754 subnormal flush (DAZ/FTZ): preserves normals, +/-0, +/-Inf, NaN;
  // flushes subnormals to signed zero. Stack effect: [] -> [v128].
  inline void EmitFlushSubnormalsToZero(CodeEmitter::FunctionEmitter& Function, uint32_t SrcLocal, bool IsF32) {
    static constexpr std::array<uint8_t, 16> F32SignMask = {
      0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80};
    static constexpr std::array<uint8_t, 16> F32AbsMask = {
      0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0x7F};
    static constexpr std::array<uint8_t, 16> F32MinNormal = {
      0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x80, 0x00};
    static constexpr std::array<uint8_t, 16> F64SignMask = {
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80};
    static constexpr std::array<uint8_t, 16> F64AbsMask = {
      0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F};
    static constexpr std::array<uint8_t, 16> F64MinNormal = {
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00};
    Function.LocalGet(SrcLocal);
    Function.V128Const(IsF32 ? F32SignMask : F64SignMask);
    Function.V128And();
    Function.LocalGet(SrcLocal);
    Function.LocalGet(SrcLocal);
    Function.V128Const(IsF32 ? F32AbsMask : F64AbsMask);
    Function.V128And();
    Function.V128Const(IsF32 ? F32MinNormal : F64MinNormal);
    if (IsF32) {
      Function.F32x4Lt();
    } else {
      Function.F64x2Lt();
    }
    Function.V128Bitselect();
  }

  inline void EmitFlushSubnormals(LoweringContext& Context, uint32_t SrcLocal, bool IsF32) {
    if (Context.FastMem != nullptr) {
      Context.Function.LocalGet(SrcLocal);
      Context.FastMem->EmitCall(Context.Function,
                                IsF32 ? WasmFastMemKind::FlushSubnormalsF32 : WasmFastMemKind::FlushSubnormalsF64, 0u);
      return;
    }
    EmitFlushSubnormalsToZero(Context.Function, SrcLocal, IsF32);
  }

  // Push i32 == 1 iff guest (MXCSR & 0xFFC0) == 0x9FC0 (FTZ+DAZ+RNE+all exceptions masked).
  inline void EmitCheckFtzDazMXCSR(LoweringContext& Context) {
    if (Context.HasHoistedDefaultMxcsr) {
      Context.Function.LocalGet(WasmDefaultMxcsrLocal);
      Context.Function.I32WrapI64();
      Context.Function.I32Const(2);
      Context.Function.I32Eq();
      return;
    }
    constexpr uint32_t Offset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
    Context.Function.LocalGet(WasmStateParameter);
    Require(Context.Function.I64Load32U(Offset, 2), "Wasm64 could not load MXCSR for FTZ/DAZ fast-path");
    Context.Function.I64Const(0xFFC0);
    Context.Function.I64And();
    Context.Function.I64Const(0x9FC0);
    Context.Function.I64Eq();
  }

  // Pure int<->float only; never use for float<->float width conversions (which must apply DAZ/FTZ).
  // Push i32 == 1 iff guest MXCSR is 0x1F80 (default) or 0x9FC0 (FTZ+DAZ+RNE+masked exceptions).
  // Safe ONLY for ops where subnormals behave identically (int<->float conversions, cmp/minmax inputs).
  inline void EmitCheckDefaultOrFtzDazMXCSR(LoweringContext& Context) {
    auto& Function = Context.Function;
    if (Context.HasHoistedDefaultMxcsr) {
      Function.LocalGet(WasmDefaultMxcsrLocal);
      Function.I32WrapI64();
      return;
    }
    constexpr uint32_t Offset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(Offset, 2), "Wasm64 could not load MXCSR for default/FTZ/DAZ fast-path");
    Function.I64Const(0xFFC0);
    Function.I64And();
    Function.LocalTee(WasmScratchLocal2);
    Function.I64Const(0x1F80);
    Function.I64Eq();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(0x9FC0);
    Function.I64Eq();
    Function.I32Or();
  }
  void EmitRandom(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitContextPair(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitShiftFlags(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitIndexedVectorConstant(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  bool ContextAccessOverlapsRawFlags(uint32_t Offset, uint32_t Bytes);
  void EmitFlushContextRawFlags(CodeEmitter::FunctionEmitter& Function);
  void EmitReloadContextRawFlags(CodeEmitter::FunctionEmitter& Function);
  void EmitVectorMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorDot(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorReduction(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorShiftImmediate(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorUnary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorSaturating(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorScalarShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitScalarFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitWasmFloatMulAdd(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitScalarFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitFusedFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitCacheLineZero(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitCacheMaintenance(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitScalarFloatWidthConversion(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp,
                                      const IR::IROp_VFToFScalarInsert* Op);
  void EmitScalarFloatCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitCallbackReturn(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitDispatchBudgetCheck(LoweringContext& Context, uint64_t GuestRIP);
  void EmitChargeCurrentBlockBudget(LoweringContext& Context);
  bool TryEmitSharedColdExit(LoweringContext& Context, WasmExitReason Reason);
  // Emits operation-specific frame updates after generic fault materialization.
  using GuestMemoryFaultEmitter = void (*)(LoweringContext&);
  // Address/value operands are already on the stack. These preserve all scratch locals.
  void EmitGuestMemoryLoad(LoweringContext& Context, IR::OpSize Size, GuestMemoryFaultEmitter EmitFaultState = nullptr, uint32_t FlatOffset = 0, bool AllowInlineTLB = true);
  void EmitGuestMemoryStore(LoweringContext& Context, IR::OpSize Size, GuestMemoryFaultEmitter EmitFaultState = nullptr, uint32_t FlatOffset = 0, bool AllowInlineTLB = true);
  void EmitGuestMemoryVectorLoad(LoweringContext& Context, IR::OpSize Size, uint32_t FlatOffset = 0, bool AllowInlineTLB = true);
  void EmitGuestMemoryVectorStore(LoweringContext& Context, IR::OpSize Size, uint32_t FlatOffset = 0, bool AllowInlineTLB = true);
  bool TryExtractFlatConstOffset(const LoweringContext& Ctx, IR::OrderedNodeWrapper Offset,
                                 IR::MemOffsetType OffsetType, uint8_t OffsetScale, uint32_t& OutDisp);
  void EmitWideStoreSpanPreProbe(LoweringContext& Context, uint32_t SpanWidth);
  void EmitWideStoreSpanPreProbeDynamic(LoweringContext& Context);
  void EmitGuestMemoryFaultCheck(LoweringContext& Context, bool MaterializeGuestState = true, GuestMemoryFaultEmitter EmitFaultState = nullptr);
  void EmitSegmentDescriptor(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitTelemetrySetValue(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  // Atomic operands are address, value, expected. CAS128 operands are address, expected, desired.
  void EmitGuestMemoryAtomic(LoweringContext& Context, IR::OpSize Size, WasmGuestAtomicOperation Operation);
  void EmitGuestMemoryCAS128(LoweringContext& Context);
  void EmitVectorFloatCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitIntegerFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitFloatIntegerConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorIntegerFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorHalfNarrow(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitValidateCodeBytes(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitThreadRemoveCodeEntry(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, uint32_t Import);
  void EmitDivision(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorNarrow(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorBitMask(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitWasmVectorFloatMulAdd(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorFloatSign(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorFloatReciprocal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitScalarFloatReciprocal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitFloatCondition(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitSoftFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitGuestFaultExit(LoweringContext& Context, IR::BreakDefinition Fault, bool SetInstructionRIP,
                          IR::OrderedNodeWrapper FaultAddress = IR::OrderedNodeWrapper {});
  void EmitX87PendingInvalidCheck(LoweringContext& Context, IR::Ref CodeNode);
  void EmitSoftFloatInteger(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitSoftFloatUnary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitReducedFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitRMWHandle(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitSoftFloatCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitChecksum(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitContextIndexed(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitCheckedContextIndexedAddress(LoweringContext& Context, IR::OrderedNodeWrapper Index, uint32_t BaseOffset, uint32_t Stride,
                                        uint32_t AccessBytes);
  void EmitContextClear(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitCarrylessMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitAESCrypto(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitSHA1(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitSHA256(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitScalarLogicalShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorUnsignedCompare(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorMemoryElement(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorMemoryTransfer(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitWasmVLoadNonTemporal(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorBroadcast(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitWasmAlignmentCheck(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorMaskedStoreProbeReset(LoweringContext& Context);
  void EmitVectorMaskedStoreProbeAccum(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorMaskedStoreProbeCheck(LoweringContext& Context);
  void EmitVectorMaskedMemory(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp,
                              bool DeferLoadCommit = false, std::optional<uint32_t>* OutDeferredDst = nullptr);
  void EmitVectorGather(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorFloatReduction(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorFloatRound(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitRoundingState(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitXStateValidation(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorWidenMultiply(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorAverage(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorMultiplyHigh(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorAbsoluteDifference(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorPairwise(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorVariableShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorNarrowShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitScalarFloatMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  void EmitVectorFloatMinMax(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp);
  WasmCompiledInternalHelper BuildVectorFloatMinMaxSlowHelper(bool IsF32, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorFloatCompareSlowHelper(bool IsF32, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorF32ToI32SlowHelper(bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorI32ToF32SlowHelper(bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorFloatRoundSlowHelper(bool IsF32, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildFusedFloatCommitStatusHelper(bool UseMem32Table32);
  WasmCompiledInternalHelper BuildAESSubBytesHelper(bool Inverse, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorRecipF32Helper(bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorF64ToF32SlowHelper(bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorF32ToF64SlowHelper(bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorHalfNarrowHelper(uint32_t FallbackLocalImport, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildContextClearHelper(bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorMaskedLoadHelper(uint32_t FallbackLocalImport, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorMaskedStoreHelper(uint32_t FallbackLocalImport, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorFloatAddPSlowHelper(bool IsF32, uint32_t FallbackLocalImport, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorFloatAddVSlowHelper(bool IsF32, uint32_t FallbackLocalImport, bool UseMem32Table32);
  WasmCompiledInternalHelper BuildVectorGatherRestartableHelper(uint32_t FallbackLocalImport, bool UseMem32Table32);
  void EmitCondJumpFromLocal(LoweringContext& Context, IR::Ref CodeNode, uint32_t CondLocal, bool CondIsI32 = false);

  [[nodiscard]] inline bool IsSameOperand(IR::OrderedNodeWrapper A, IR::OrderedNodeWrapper B) {
    if (A.IsInvalid() || B.IsInvalid()) {
      return false;
    }
    if (A.IsImmediate() || B.IsImmediate()) {
      return A.IsImmediate() && B.IsImmediate() && A.GetImmediate() == B.GetImmediate();
    }
    A.ClearKill();
    B.ClearKill();
    return A == B;
  }
} // namespace Wasm64
} // namespace FEXCore::CPU
