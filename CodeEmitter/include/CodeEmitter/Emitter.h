// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: WebAssembly module and function body emission.
Two-layer split mirroring the jit-interface proposal's boundaries:
 - FunctionEmitter emits a *bare function body* (locals + instruction stream),
   i.e. a WasmFunctionBody -- no module wrapper ever leaks into callers. This
   is the exact artifact a future `func.new` consumes directly.
 - ModuleBuilder wraps bodies into a module (type/import/func/table/memory/
   export/code sections) for today's WebAssembly.compile pipeline.
Single source of truth for the uniform block ABI signature lives in
BlockABI::Type; the dispatcher, the enter stub, CodeManager and emitted blocks
must all reference it.
$end_info$
*/

#pragma once

#include <FEXCore/fextl/map.h>
#include <FEXCore/fextl/string.h>
#include <utility>
#include <FEXCore/fextl/vector.h>

#include "Buffer.h"
#include "Types.h"

#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace CodeEmitter {

/**
 * @brief Function signature with structural equality (type pool dedup key).
 */
struct FunctionType {
  fextl::vector<ValType> Params;
  fextl::vector<ValType> Results;

  bool operator==(const FunctionType& Other) const {
    return Params == Other.Params && Results == Other.Results;
  }
};

/**
 * @brief The uniform block signature: (param i64 state) (result i64 reason).
 *
 * wasm64 pointers ARE i64, so `long (*)(CpuStateFrame*)`-shaped guest blocks
 * land exactly on this type. One table type means call_indirect always
 * type-checks and a future func.new/call_ref switch touches nothing else.
 */
inline FunctionType BlockABIType() {
  return FunctionType {{ValType::I64}, {ValType::I64}};
}

/**
 * @brief A bare function body: locals declaration + instruction stream.
 * Bytes are owned by the producer (FunctionEmitter keeps them alive until its
 * destruction; ModuleBuilder copies on insertion).
 */
struct WasmFunctionBody {
  const uint8_t* Data = nullptr;
  size_t Size = 0;
};

enum class BranchHintKind : uint8_t {
  Unlikely = 0,
  Likely = 1,
};

struct BranchHint {
  uint32_t Offset = 0;
  uint8_t Value = 0; // 0 = unlikely, 1 = likely
};

/**
 * @brief Zero-allocation export name (module emission has no heap strings).
 */
struct WasmName {
  static constexpr uint8_t Capacity = 32;
  char Buf[Capacity + 1] {};
  uint8_t Len = 0;
  bool Valid = true;

  WasmName() = default;
  WasmName(const char* Str) {
    if (Str == nullptr) {
      Valid = false;
      return;
    }
    while (Len < Capacity && Str[Len] != '\0') {
      Buf[Len] = Str[Len];
      ++Len;
    }
    Valid = Str[Len] == '\0';
    Buf[Len] = '\0';
  }
  const char* CStr() const {
    return Buf;
  }
  uint8_t Size() const {
    return Len;
  }
  bool IsValid() const {
    return Valid;
  }
};

/**
 * @brief Emits one function's body (locals + instruction stream).
 * Structured-control-flow depth is tracked so relative branch depths can be
 * encoded later; opened Block/If/Loop scopes are closed explicitly with End.
 */
class FunctionEmitter {
public:
  enum class LocalLayout { Declared, FirstUse };

  FunctionEmitter() {
    LocalReadAlias.fill(UINT32_MAX);
  }

  FunctionEmitter(fextl::vector<ValType> Params, fextl::vector<ValType> Locals = {},
                  LocalLayout Layout = LocalLayout::Declared, uint32_t MaxRelocatedCallIndex = 127,
                  size_t InitialBodyReserve = 0)
    : FunctionEmitter() {
    Reset(Params.size(), Locals, Layout, MaxRelocatedCallIndex, InitialBodyReserve);
  }

  void Reset(size_t ParamCount, const fextl::vector<ValType>& Locals,
             LocalLayout Layout = LocalLayout::Declared, uint32_t MaxRelocatedCallIndex = 127,
             size_t InitialBodyReserve = 0) {
    UsedTypes.clear();
    BranchHints.clear();
    ZExtFrames.clear();
    Body.Clear();
    Body.ShrinkIfExceeds(131072);
    NumParams = static_cast<uint32_t>(ParamCount);
    IsFirstUseLayout = false;
    ControlDepth = 0;
    LastLocalSetOffset = SIZE_MAX;
    LastLocalSetEnd = 0;
    LastLocalSetIndex = 0;
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    LastZeroConstEnd = 0;
    Wrap32Aliases = {};
    Wrap32AliasNext = 0;
    ClearAllLocalReadAliases();
    ConsumeDeadLocal = UINT32_MAX;
    ZExt32Locals = 0;
    ZExt32Reachable = true;
    LastZExt32ProducerEnd = SIZE_MAX;
    LastZExtLocalGetOffset = SIZE_MAX;
    PrevOperandWasZExt32Local = false;
    PrevOperandZExt32End = SIZE_MAX;
    LastExtendU32Offset = SIZE_MAX;
    LastExtendU32End = SIZE_MAX;
    LastWrapFromZExt32Offset = SIZE_MAX;
    LastWrapFromZExt32End = SIZE_MAX;
    PrevZExtWrapOffset = SIZE_MAX;
    PrevZExtWrapEnd = SIZE_MAX;
    CurZExtLocalGetStart = SIZE_MAX;
    FoldBitwiseWrapA = SIZE_MAX;
    FoldBitwiseWrapB = SIZE_MAX;
    FoldBitwiseEnd = SIZE_MAX;
    FoldBitwiseOp64 = 0;
    LastI64ConstVal = 0;
    LastI64ConstEnd = SIZE_MAX;
    LastPureLocalGetEnd = SIZE_MAX;
    LastSimpleValOff = SIZE_MAX;
    LastSimpleValEnd = SIZE_MAX;
    LastSimpleValPrevWasLocalGet = false;
    LastI32ConstVal = 0;
    LastI32ConstOff = SIZE_MAX;
    LastI32ConstEnd = SIZE_MAX;
    LastI32ConstWrapOff = SIZE_MAX;
    FoldShrUWrapOff = SIZE_MAX;
    FoldShrUEnd = SIZE_MAX;
    FoldShrUShift = 0;
    LastDeadTeeOffset = SIZE_MAX;
    LastDeadTeeEnd = 0;
    LastDeadTeeLocal = UINT32_MAX;
    WrapMem32Addresses = false;
    CallIndexBytes = 1;
    WrapTable32Indices = false;
    ScratchI32A = UINT32_MAX;
    ScratchI32B = UINT32_MAX;
    ScratchI64A = UINT32_MAX;
    ScratchI64B = UINT32_MAX;
    ScratchF32 = UINT32_MAX;
    ScratchF64 = UINT32_MAX;
    ScratchV128 = UINT32_MAX;
    PrevSimpleValLocalGetOff = SIZE_MAX;
    CachedI32Param = UINT32_MAX;
    CachedI32Local = UINT32_MAX;
    CachedI32InitSetOff = SIZE_MAX;
    CachedI32InitSetEnd = SIZE_MAX;
    LastI64ConstOff = SIZE_MAX;
    LastTeeFromLocal = UINT32_MAX;
    LastTeePrevGetOff = SIZE_MAX;
    LastConstI64Local = UINT32_MAX;
    LastConstI64LocalVal = 0;
    LastConstI64LocalDepth = UINT32_MAX;
    std::memset(ConstI64Cache, 0, sizeof(ConstI64Cache));
    ConstI64CacheCount = 0;
    while (MaxRelocatedCallIndex >= 128) {
      ++CallIndexBytes;
      MaxRelocatedCallIndex >>= 7;
    }
    const size_t DefaultReserve = Locals.size() * 2 + 2048;
    Body.Reserve(InitialBodyReserve > DefaultReserve ? InitialBodyReserve : DefaultReserve);
    if (Layout == LocalLayout::FirstUse) {
      // The IR allocator names the whole register file. Keep its numbering
      // outside the emitter, but allocate only referenced Wasm locals.
      IsFirstUseLayout = true;
      const bool CacheHit =
        LocalMapMatchesCache &&
        Locals.size() == CachedLocals.size() &&
        (Locals.empty() ||
         std::memcmp(Locals.data(), CachedLocals.data(), Locals.size() * sizeof(ValType)) == 0);
      if (CacheHit) {
        for (const uint32_t Slot : UsedLocalSlots) {
          if (Slot < LocalMap.size()) {
            LocalMap[Slot].Index = UINT32_MAX;
          }
        }
        if (LocalMap.size() > Locals.size()) {
          LocalMap.resize(Locals.size());
        }
      } else {
        LocalMap.clear();
        LocalMap.reserve(Locals.size());
        for (const auto Type : Locals) {
          LocalMap.push_back({Type, UINT32_MAX});
        }
        CachedLocals.assign(Locals.begin(), Locals.end());
        LocalMapMatchesCache = true;
      }
      UsedLocalSlots.clear();
      return;
    }
    LocalMapMatchesCache = false;
    LocalMap.clear();
    UsedLocalSlots.clear();
    EmitLocalDeclarations(Body, Locals);
  }

  // Fast-path prologue restore: emits `local.get StateParam; <LoadOp> Offset; local.set LogicalDst`
  // bypassing LocalSet's peephole scans while keeping Mem64/Mem32/FirstUse/ZExt32 exact.
  bool EmitRestoreStateLocal(uint32_t StateParam, uint8_t LoadOp, uint32_t AlignLog2,
                             uint64_t Offset, uint32_t LogicalDst, bool IsZExt32,
                             bool ResetTrackers = true) {
    if (__builtin_expect(!WrapMem32Addresses && ActiveReadAliasMask == 0 &&
                         ControlDepth == 0 && ConsumeDeadLocal == UINT32_MAX, 1)) {
      if (ZExt32Reachable && LogicalDst < MaxTrackedAliasLocal) {
        if (IsZExt32) {
          ZExt32Locals |= (uint64_t {1} << LogicalDst);
        } else {
          ZExt32Locals &= ~(uint64_t {1} << LogicalDst);
        }
      }
      Body.EmitOpcodeAndULEB128(Wasm::LocalGet, StateParam);
      Body.EmitOpcodeAndMemArg(LoadOp, AlignLog2, Offset);
      Body.EmitOpcodeAndULEB128(Wasm::LocalSet, LocalIndex(LogicalDst));
      if (ResetTrackers) {
        ResetPeepholeTrackers();
      }
      return true;
    }
    LocalGet(StateParam);
    const bool Ok = EmitMemoryAccess(LoadOp, Offset, AlignLog2, AlignLog2, 0);
    if (Ok) {
      LocalSet(LogicalDst);
    }
    return Ok;
  }

  // Fast-path epilogue store: emits `local.get StateParam; local.get LogicalVal; <StoreOp> Offset`
  // bypassing LocalGet's alias/peephole scans while keeping Mem64/Mem32/FirstUse 100% byte-exact.
  bool EmitStoreStateLocal(uint32_t StateParam, uint32_t LogicalVal, uint8_t StoreOp,
                           uint32_t AlignLog2, uint64_t Offset,
                           bool ResetTrackers = true) {
    if (__builtin_expect(!WrapMem32Addresses && ActiveReadAliasMask == 0 &&
                         ConsumeDeadLocal == UINT32_MAX, 1)) {
      Body.EmitOpcodeAndULEB128(Wasm::LocalGet, StateParam);
      Body.EmitOpcodeAndULEB128(Wasm::LocalGet, LocalIndex(LogicalVal));
      Body.EmitOpcodeAndMemArg(StoreOp, AlignLog2, Offset);
      if (ResetTrackers) {
        ResetPeepholeTrackers();
      }
      return true;
    }
    LocalGet(StateParam);
    LocalGet(LogicalVal);
    return EmitMemoryAccess(StoreOp, Offset, AlignLog2, AlignLog2, 0);
  }

  void FlushPeepholeTrackers() {
    ResetPeepholeTrackers();
  }

private:
  static void EmitLocalDeclarations(CodeBuffer& Out, std::span<const ValType> Locals) {
    // The prefix counts runs, not locals. Coalesce adjacent types only so
    // all register and spill indices retain their original meaning.
    size_t Runs = Locals.empty() ? 0 : 1;
    for (size_t I = 1; I < Locals.size(); ++I) {
      Runs += Locals[I] != Locals[I - 1];
    }
    Out.EmitULEB128(Runs);
    for (size_t Begin = 0; Begin < Locals.size();) {
      size_t End = Begin + 1;
      while (End < Locals.size() && Locals[End] == Locals[Begin]) {
        ++End;
      }
      Out.EmitULEB128(End - Begin);
      Out.Emit8(static_cast<uint8_t>(Locals[Begin]));
      Begin = End;
    }
  }

  uint32_t LocalIndex(uint32_t Index) {
    // Parameters are part of the ABI. Out-of-range indices must remain
    // invalid, even when the declared register file is compacted.
    if (Index < NumParams || Index - NumParams >= LocalMap.size()) {
      return Index;
    }
    auto& Local = LocalMap[Index - NumParams];
    if (Local.Index == UINT32_MAX) {
      Local.Index = NumParams + static_cast<uint32_t>(UsedTypes.size());
      UsedTypes.push_back(Local.Type);
      UsedLocalSlots.push_back(Index - NumParams);
    }
    return Local.Index;
  }

public:
  // -- Scoped local aliasing & copy-elision helpers -------------------------
  void SetLocalReadAlias(uint32_t FromLocal, uint32_t ToLocal) {
    if (FromLocal < MaxTrackedAliasLocal && FromLocal != ToLocal) {
      LocalReadAlias[FromLocal] = ToLocal;
      ActiveReadAliasMask |= (uint64_t {1} << FromLocal);
    }
  }
  void ClearLocalReadAlias(uint32_t FromLocal) {
    if (FromLocal < MaxTrackedAliasLocal) {
      LocalReadAlias[FromLocal] = UINT32_MAX;
      ActiveReadAliasMask &= ~(uint64_t {1} << FromLocal);
    }
  }
  void ClearAllLocalReadAliases() {
    while (ActiveReadAliasMask != 0) {
      const uint32_t Bit = static_cast<uint32_t>(std::countr_zero(ActiveReadAliasMask));
      LocalReadAlias[Bit] = UINT32_MAX;
      ActiveReadAliasMask &= ActiveReadAliasMask - 1;
    }
    ClearAllWrap32Aliases();
  }
  struct LocalReadAliasSnapshot {
    std::array<uint32_t, 64> Aliases {};
    uint64_t Mask = 0;
  };
  LocalReadAliasSnapshot SaveLocalReadAliases() const {
    return {LocalReadAlias, ActiveReadAliasMask};
  }
  void RestoreLocalReadAliases(const LocalReadAliasSnapshot& Snapshot) {
    LocalReadAlias = Snapshot.Aliases;
    ActiveReadAliasMask = Snapshot.Mask;
    ClearAllWrap32Aliases();
  }
  void SetConsumeDeadLocal(uint32_t Local) {
    ConsumeDeadLocal = Local;
  }
  void ClearConsumeDeadLocal() {
    ConsumeDeadLocal = UINT32_MAX;
  }
  bool IsLastEmitZExt32() const noexcept {
    return LastZExt32ProducerEnd != SIZE_MAX && Body.Size() == LastZExt32ProducerEnd;
  }
  void MarkTopZExt32() noexcept {
    LastZExt32ProducerEnd = Body.Size();
  }
  bool TryRetargetLastLocalSet(uint32_t ExpectedFromLocal, uint32_t NewTargetLocal) {
    if (LastLocalSetOffset == SIZE_MAX || Body.Size() != LastLocalSetEnd ||
        LastLocalSetIndex != ExpectedFromLocal) {
      return false;
    }
    if (!BranchHints.empty() && BranchHints.back().Offset >= LastLocalSetOffset) {
      return false;
    }
    Body.Truncate(LastLocalSetOffset);
    InvalidateLocalStateOnRetract(ExpectedFromLocal);
    ResetPeepholeTrackers();
    LocalSet(NewTargetLocal);
    return true;
  }

  // -- Operand stack helpers ------------------------------------------------
  void LocalGet(uint32_t Index) {
    if (ActiveReadAliasMask != 0 && Index < MaxTrackedAliasLocal &&
        (ActiveReadAliasMask & (uint64_t {1} << Index)) != 0) {
      Index = LocalReadAlias[Index];
    }
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    if (ConsumeDeadLocal == Index && LastLocalSetOffset != SIZE_MAX &&
        Body.Size() == LastLocalSetEnd && LastLocalSetIndex == Index &&
        (BranchHints.empty() || BranchHints.back().Offset < LastLocalSetOffset)) {
      Body.Truncate(LastLocalSetOffset);
      InvalidateLocalStateOnRetract(Index);
      ResetPeepholeTrackers();
      return;
    }
    ConsumeDeadLocal = UINT32_MAX;
    if (LastLocalSetOffset != SIZE_MAX && Body.Size() == LastLocalSetEnd &&
        LastLocalSetIndex == Index) {
      Body.PatchByte(LastLocalSetOffset, Wasm::LocalTee);
      LastDeadTeeOffset = LastLocalSetOffset;
      LastDeadTeeEnd = Body.Size();
      LastDeadTeeLocal = Index;
      LastLocalSetOffset = SIZE_MAX;
      if (Index < MaxTrackedAliasLocal && (ZExt32Locals & (uint64_t {1} << Index)) != 0) {
        LastZExt32ProducerEnd = Body.Size();
      }
      return;
    }
    LastLocalSetOffset = SIZE_MAX;
    const size_t GetOff = Body.Size();
    const bool PrevWasLocalGet = (LastPureLocalGetEnd == GetOff);
    const bool PrevZExt = PrevWasLocalGet && (LastZExt32ProducerEnd == GetOff);
    PrevSimpleValLocalGetOff = PrevWasLocalGet ? LastSimpleValOff : SIZE_MAX;
    Body.EmitOpcodeAndULEB128(Wasm::LocalGet, LocalIndex(Index));
    LastSimpleValPrevWasLocalGet = PrevWasLocalGet;
    LastSimpleValOff = GetOff;
    LastSimpleValEnd = Body.Size();
    LastPureLocalGetEnd = Body.Size();
    PrevOperandWasZExt32Local = PrevZExt;
    PrevOperandZExt32End = PrevZExt ? Body.Size() : SIZE_MAX;
    if (Index < MaxTrackedAliasLocal && (ZExt32Locals & (uint64_t {1} << Index)) != 0) {
      LastZExt32ProducerEnd = Body.Size();
      LastZExtLocalGetOffset = GetOff;
    }
  }
  void LocalSet(uint32_t Index) {
    // Elide literal no-op `local.get X; local.set X` (e.g. left behind when ZExt32
    // strips wrap+extend on an i32Bit self-move). Zero new FunctionEmitter members.
    uint32_t CachedPhysIdx = UINT32_MAX;
    if (LastPureLocalGetEnd == Body.Size() && LastSimpleValOff != SIZE_MAX &&
        LastSimpleValEnd == Body.Size() &&
        (BranchHints.empty() || BranchHints.back().Offset < LastSimpleValOff)) {
      const uint8_t* Data = Body.Ptr();
      if (Data[LastSimpleValOff] == Wasm::LocalGet) {
        uint64_t GotIdx = 0;
        unsigned Shift = 0;
        size_t Pos = LastSimpleValOff + 1;
        bool Ok = false;
        while (Pos < Body.Size() && Shift < 64) {
          const uint8_t B = Data[Pos++];
          GotIdx |= static_cast<uint64_t>(B & 0x7Fu) << Shift;
          Shift += 7;
          if ((B & 0x80u) == 0) {
            Ok = (Pos == Body.Size());
            break;
          }
        }
        if (Ok) {
          CachedPhysIdx = LocalIndex(Index);
          if (GotIdx == static_cast<uint64_t>(CachedPhysIdx)) {
            Body.Truncate(LastSimpleValOff);
            InvalidateAliasesTouching(Index);
            ResetPeepholeTrackers();
            return;
          }
        }
      }
    }
    const bool IsZExt = (LastZExt32ProducerEnd != SIZE_MAX && Body.Size() == LastZExt32ProducerEnd);
    // H1-w291: Rewrite masked self-copy `local.get X; local.tee Y; local.set X`
    // into `local.get X; local.set Y` (or elide all 3 ops when Y == X).
    if (LastDeadTeeOffset != SIZE_MAX && LastDeadTeeEnd == Body.Size() &&
        LastTeeFromLocal == LocalIndex(Index) &&
        (BranchHints.empty() || BranchHints.back().Offset < LastDeadTeeOffset) &&
        Body.Ptr()[LastDeadTeeOffset] == Wasm::LocalTee) {
      if (LastDeadTeeLocal == Index) {
        Body.Truncate(LastTeePrevGetOff);
        ResetPeepholeTrackers();
        return;
      }
      const uint32_t TargetIdx = LastDeadTeeLocal;
      const size_t SetOff = LastDeadTeeOffset;
      const size_t SetEnd = LastDeadTeeEnd;
      Body.PatchByte(SetOff, Wasm::LocalSet);
      if (LastConstI64Local == TargetIdx) {
        ResetConstI64Local();
      }
      InvalidateConstI64CacheLocal(TargetIdx);
      ResetPeepholeTrackers();
      LastLocalSetOffset = SetOff;
      LastLocalSetIndex = TargetIdx;
      LastLocalSetEnd = SetEnd;
      return;
    }
    // H1-w291: Elide dominated duplicate `i64.const V; local.set X` when X
    // already holds V at an enclosing or equal control depth.
    const bool FromI64Const = (LastI64ConstOff != SIZE_MAX && LastI64ConstEnd == Body.Size());
    const uint64_t ConstVal = LastI64ConstVal;
    const size_t ConstOff = LastI64ConstOff;
    if (FromI64Const && LastConstI64Local == Index &&
        LastConstI64LocalDepth <= ControlDepth && LastConstI64LocalVal == ConstVal &&
        (BranchHints.empty() || BranchHints.back().Offset < ConstOff)) {
      Body.Truncate(ConstOff);
      ResetPeepholeTrackers();
      return;
    }
    TryElideDeadLocalTeeBeforeSet(Index);
    InvalidateAliasesTouching(Index);
    InvalidateCachedI32Touching(Index);
    if (ZExt32Reachable && Index < MaxTrackedAliasLocal) {
      if (IsZExt) {
        ZExt32Locals |= (uint64_t {1} << Index);
      } else {
        ZExt32Locals &= ~(uint64_t {1} << Index);
      }
    }
    ConsumeDeadLocal = UINT32_MAX;
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    LastI64ConstOff = SIZE_MAX;
    if (FromI64Const) {
      LastConstI64Local = Index;
      LastConstI64LocalVal = ConstVal;
      LastConstI64LocalDepth = ControlDepth;
      RecordConstI64CacheLocal(Index, ConstVal, ControlDepth);
    } else {
      if (LastConstI64Local == Index) {
        ResetConstI64Local();
      }
      InvalidateConstI64CacheLocal(Index);
    }
    ResetZExt32Peephole();
    LastLocalSetOffset = Body.Size();
    LastLocalSetIndex = Index;
    Body.EmitOpcodeAndULEB128(Wasm::LocalSet,
                              CachedPhysIdx != UINT32_MAX ? CachedPhysIdx : LocalIndex(Index));
    LastLocalSetEnd = Body.Size();
  }
  void GlobalGet(uint32_t Index) {
    ResetPeepholeTrackers();
    Body.EmitOpcodeAndULEB128(Wasm::GlobalGet, Index);
  }
  void GlobalSet(uint32_t Index) {
    ResetPeepholeTrackers();
    Body.EmitOpcodeAndULEB128(Wasm::GlobalSet, Index);
  }
  void LocalTee(uint32_t Index) {
    uint32_t SavedTeeFromLocal = UINT32_MAX;
    size_t SavedTeePrevGetOff = SIZE_MAX;
    if (LastPureLocalGetEnd == Body.Size() && LastSimpleValOff != SIZE_MAX &&
        LastSimpleValEnd == Body.Size() &&
        (BranchHints.empty() || BranchHints.back().Offset < LastSimpleValOff)) {
      const uint8_t* Data = Body.Ptr();
      if (Data[LastSimpleValOff] == Wasm::LocalGet) {
        uint64_t GotIdx = 0;
        unsigned Shift = 0;
        size_t Pos = LastSimpleValOff + 1;
        while (Pos < Body.Size() && Shift < 64) {
          const uint8_t B = Data[Pos++];
          GotIdx |= static_cast<uint64_t>(B & 0x7Fu) << Shift;
          Shift += 7;
          if ((B & 0x80u) == 0) {
            if (Pos == Body.Size() && GotIdx <= UINT32_MAX) {
              SavedTeeFromLocal = static_cast<uint32_t>(GotIdx);
              SavedTeePrevGetOff = LastSimpleValOff;
            }
            break;
          }
        }
      }
    }
    const bool IsZExt = (LastZExt32ProducerEnd != SIZE_MAX && Body.Size() == LastZExt32ProducerEnd);
    // H3-w309: Preserve i64.const value in ConstI64Cache across local.tee so subsequent
    // identical multi-byte constants (e.g. MRU sentinel init) reuse local.get (2 B vs 10 B).
    const bool FromI64Const = (LastI64ConstOff != SIZE_MAX && LastI64ConstEnd == Body.Size() &&
                               (BranchHints.empty() || BranchHints.back().Offset < LastI64ConstOff));
    const uint64_t ConstVal = LastI64ConstVal;
    LastI64ConstOff = SIZE_MAX;
    LastI64ConstEnd = SIZE_MAX;
    InvalidateAliasesTouching(Index);
    InvalidateCachedI32Touching(Index);
    if (FromI64Const) {
      LastConstI64Local = Index;
      LastConstI64LocalVal = ConstVal;
      LastConstI64LocalDepth = ControlDepth;
      RecordConstI64CacheLocal(Index, ConstVal, ControlDepth);
    } else {
      if (LastConstI64Local == Index) {
        ResetConstI64Local();
      }
      InvalidateConstI64CacheLocal(Index);
    }
    if (ZExt32Reachable && Index < MaxTrackedAliasLocal) {
      if (IsZExt) {
        ZExt32Locals |= (uint64_t {1} << Index);
      } else {
        ZExt32Locals &= ~(uint64_t {1} << Index);
      }
    }
    ResetPeepholeTrackers();
    LastDeadTeeOffset = Body.Size();
    Body.EmitOpcodeAndULEB128(Wasm::LocalTee, LocalIndex(Index));
    LastDeadTeeEnd = Body.Size();
    LastDeadTeeLocal = Index;
    LastTeeFromLocal = SavedTeeFromLocal;
    LastTeePrevGetOff = SavedTeePrevGetOff;
    if (IsZExt) {
      LastZExt32ProducerEnd = Body.Size();
    }
  }
  void I32Const(int32_t V) {
    LastLocalSetOffset = SIZE_MAX;
    const size_t ConstOff = Body.Size();
    const bool PrevWasLocalGet = (LastPureLocalGetEnd == ConstOff);
    PrevSimpleValLocalGetOff = PrevWasLocalGet ? LastSimpleValOff : SIZE_MAX;
    const bool AfterZExtWrap = (LastWrapFromZExt32Offset != SIZE_MAX && Body.Size() == LastWrapFromZExt32End);
    const size_t SavedWrapOff = AfterZExtWrap ? LastWrapFromZExt32Offset : SIZE_MAX;
    if (V == 0) {
      LastZeroConstKind = ZeroConstKind::I32;
      LastZeroConstOffset = Body.Size();
      Body.EmitOpcodeAndSLEB128(Wasm::I32Const, 0);
      LastZeroConstEnd = Body.Size();
      LastI32ConstVal = 0;
      LastI32ConstEnd = Body.Size();
      LastI32ConstWrapOff = SavedWrapOff;
      LastI32ConstOff = ConstOff;
      LastSimpleValPrevWasLocalGet = PrevWasLocalGet;
      LastSimpleValOff = ConstOff;
      LastSimpleValEnd = Body.Size();
      return;
    }
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    Body.EmitOpcodeAndSLEB128(Wasm::I32Const, V);
    LastI32ConstVal = static_cast<uint32_t>(V);
    LastI32ConstEnd = Body.Size();
    LastI32ConstWrapOff = SavedWrapOff;
    LastI32ConstOff = ConstOff;
    LastSimpleValPrevWasLocalGet = PrevWasLocalGet;
    LastSimpleValOff = ConstOff;
    LastSimpleValEnd = Body.Size();
  }
  void F32Const(float V) {
    static_assert(sizeof(float) == sizeof(uint32_t) && std::numeric_limits<float>::is_iec559);
    static_assert(std::endian::native == std::endian::little);
    Body.EmitOpcodeAnd32(Wasm::F32Const, std::bit_cast<uint32_t>(V));
  }
  void V128Const(const std::array<uint8_t, 16>& Bytes) {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Wasm::SIMD::V128Const);
    Body.Append(Bytes.data(), Bytes.size());
  }
  void I64Const(int64_t V) {
    LastLocalSetOffset = SIZE_MAX;
    const size_t ConstOff = Body.Size();
    const bool PrevWasLocalGet = (LastPureLocalGetEnd == ConstOff);
    const bool PrevZExt = PrevWasLocalGet && (LastZExt32ProducerEnd == ConstOff);
    PrevSimpleValLocalGetOff = PrevWasLocalGet ? LastSimpleValOff : SIZE_MAX;
    const uint64_t UV = static_cast<uint64_t>(V);
    const bool IsU32 = (UV <= 0xFFFFFFFFULL);
    ResetZExt32Peephole();
    PrevOperandWasZExt32Local = PrevZExt;
    if (V == 0) {
      LastZeroConstKind = ZeroConstKind::I64;
      LastZeroConstOffset = ConstOff;
      Body.EmitOpcodeAndSLEB128(Wasm::I64Const, 0);
      LastZeroConstEnd = Body.Size();
      LastZExt32ProducerEnd = Body.Size();
      LastI64ConstVal = 0;
      LastI64ConstOff = ConstOff;
      LastI64ConstEnd = Body.Size();
      LastSimpleValPrevWasLocalGet = PrevWasLocalGet;
      LastSimpleValOff = ConstOff;
      LastSimpleValEnd = Body.Size();
      PrevOperandZExt32End = PrevOperandWasZExt32Local ? Body.Size() : SIZE_MAX;
      return;
    }
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    if (ConstI64CacheCount != 0) {
      if (const uint32_t CachedLocal = FindShorterConstI64CacheLocal(V); CachedLocal != UINT32_MAX) {
        Body.EmitOpcodeAndULEB128(Wasm::LocalGet, LocalIndex(CachedLocal));
        LastI64ConstOff = SIZE_MAX;
        LastI64ConstEnd = SIZE_MAX;
        LastPureLocalGetEnd = Body.Size();
        LastSimpleValPrevWasLocalGet = PrevWasLocalGet;
        LastSimpleValOff = ConstOff;
        LastSimpleValEnd = Body.Size();
        PrevOperandZExt32End = PrevOperandWasZExt32Local ? Body.Size() : SIZE_MAX;
        if (IsU32) {
          LastZExt32ProducerEnd = Body.Size();
        }
        return;
      }
    }
    Body.EmitOpcodeAndSLEB128(Wasm::I64Const, V);
    LastI64ConstVal = UV;
    LastI64ConstOff = ConstOff;
    LastI64ConstEnd = Body.Size();
    LastSimpleValPrevWasLocalGet = PrevWasLocalGet;
    LastSimpleValOff = ConstOff;
    LastSimpleValEnd = Body.Size();
    PrevOperandZExt32End = PrevOperandWasZExt32Local ? Body.Size() : SIZE_MAX;
    if (IsU32) {
      LastZExt32ProducerEnd = Body.Size();
    }
  }
  void F64Const(double V) {
    static_assert(sizeof(double) == sizeof(uint64_t) && std::numeric_limits<double>::is_iec559);
    static_assert(std::endian::native == std::endian::little);
    Body.EmitOpcodeAnd64(Wasm::F64Const, std::bit_cast<uint64_t>(V));
  }

  // -- Arithmetic / comparison ----------------------------------------------
  void I32Eqz() {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::I32Eqz);
  }
  void I32Eq() {
    if (TryFoldZeroConst(ZeroConstKind::I32)) {
      Body.Emit8(Wasm::I32Eqz);
      return;
    }
    Body.Emit8(Wasm::I32Eq);
  }
  void I32Ne() {
    Body.Emit8(Wasm::I32Ne);
  }
  void I32LtS() {
    Body.Emit8(Wasm::I32LtS);
  }
  void I32LtU() {
    Body.Emit8(Wasm::I32LtU);
  }
  void I32GtS() {
    Body.Emit8(Wasm::I32GtS);
  }
  void I32GtU() {
    Body.Emit8(Wasm::I32GtU);
  }
  void I32LeS() {
    Body.Emit8(Wasm::I32LeS);
  }
  void I32LeU() {
    Body.Emit8(Wasm::I32LeU);
  }
  void I32GeS() {
    Body.Emit8(Wasm::I32GeS);
  }
  void I32GeU() {
    Body.Emit8(Wasm::I32GeU);
  }
  void I64Eqz() {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::I64Eqz);
  }
  void I64Eq() {
    if (TryFoldZeroConst(ZeroConstKind::I64)) {
      Body.Emit8(Wasm::I64Eqz);
      return;
    }
    Body.Emit8(Wasm::I64Eq);
  }
  void I64Ne() {
    Body.Emit8(Wasm::I64Ne);
  }
  void I64LtS() {
    Body.Emit8(Wasm::I64LtS);
  }
  void I64LtU() {
    Body.Emit8(Wasm::I64LtU);
  }
  void I64GtS() {
    Body.Emit8(Wasm::I64GtS);
  }
  void I64GtU() {
    Body.Emit8(Wasm::I64GtU);
  }
  void I64LeS() {
    Body.Emit8(Wasm::I64LeS);
  }
  void I64LeU() {
    Body.Emit8(Wasm::I64LeU);
  }
  void I64GeS() {
    Body.Emit8(Wasm::I64GeS);
  }
  void I64GeU() {
    Body.Emit8(Wasm::I64GeU);
  }
  void F32Eq() {
    Body.Emit8(Wasm::F32Eq);
  }
  void F32Ne() {
    Body.Emit8(Wasm::F32Ne);
  }
  void F32Lt() {
    Body.Emit8(Wasm::F32Lt);
  }
  void F32Gt() {
    Body.Emit8(Wasm::F32Gt);
  }
  void F32Le() {
    Body.Emit8(Wasm::F32Le);
  }
  void F32Ge() {
    Body.Emit8(Wasm::F32Ge);
  }
  void F64Eq() {
    Body.Emit8(Wasm::F64Eq);
  }
  void F64Ne() {
    Body.Emit8(Wasm::F64Ne);
  }
  void F64Lt() {
    Body.Emit8(Wasm::F64Lt);
  }
  void F64Gt() {
    Body.Emit8(Wasm::F64Gt);
  }
  void F64Le() {
    Body.Emit8(Wasm::F64Le);
  }
  void F64Ge() {
    Body.Emit8(Wasm::F64Ge);
  }
  void V128Not() {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Wasm::SIMD::V128Not);
  }
  void V128And() {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Wasm::SIMD::V128And);
  }
  void V128AndNot() {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Wasm::SIMD::V128AndNot);
  }
  void V128Or() {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Wasm::SIMD::V128Or);
  }
  void V128Xor() {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Wasm::SIMD::V128Xor);
  }
  void V128Bitselect() {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Wasm::SIMD::V128Bitselect);
  }
  bool I8x16Shuffle(const std::array<uint8_t, 16>& Lanes) {
    for (uint8_t Lane : Lanes) {
      if (Lane >= 32) {
        return false;
      }
    }

    EmitSIMDOpcode(Wasm::SIMD::I8x16Shuffle);
    Body.Append(Lanes.data(), Lanes.size());
    return true;
  }
  void I8x16Swizzle() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16Swizzle);
  }

  // Lane integer add/sub wrap modulo the lane width, as defined by Wasm SIMD.
  void I8x16Add() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16Add);
  }
  void I8x16Sub() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16Sub);
  }
  void I16x8Add() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Add);
  }
  void I16x8Sub() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Sub);
  }
  void I32x4Add() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4Add);
  }
  void I32x4Sub() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4Sub);
  }
  void I64x2Add() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2Add);
  }
  void I64x2Sub() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2Sub);
  }

  void I8x16AddSatS() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16AddSatS);
  }
  void I8x16AddSatU() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16AddSatU);
  }
  void I8x16SubSatS() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16SubSatS);
  }
  void I8x16SubSatU() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16SubSatU);
  }
  void I16x8AddSatS() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8AddSatS);
  }
  void I16x8AddSatU() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8AddSatU);
  }
  void I16x8SubSatS() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8SubSatS);
  }
  void I16x8SubSatU() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8SubSatU);
  }

  void I8x16NarrowI16x8S() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16NarrowI16x8S);
  }
  void I8x16NarrowI16x8U() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16NarrowI16x8U);
  }
  void I16x8NarrowI32x4S() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8NarrowI32x4S);
  }
  void I16x8NarrowI32x4U() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8NarrowI32x4U);
  }

  void I16x8ExtendLowI8x16S() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtendLowI8x16S);
  }
  void I16x8ExtendHighI8x16S() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtendHighI8x16S);
  }
  void I16x8ExtendLowI8x16U() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtendLowI8x16U);
  }
  void I16x8ExtendHighI8x16U() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtendHighI8x16U);
  }
  void I32x4ExtendLowI16x8S() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtendLowI16x8S);
  }
  void I32x4ExtendHighI16x8S() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtendHighI16x8S);
  }
  void I32x4ExtendLowI16x8U() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtendLowI16x8U);
  }
  void I32x4ExtendHighI16x8U() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtendHighI16x8U);
  }
  void I64x2ExtendLowI32x4S() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ExtendLowI32x4S);
  }
  void I64x2ExtendHighI32x4S() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ExtendHighI32x4S);
  }
  void I64x2ExtendLowI32x4U() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ExtendLowI32x4U);
  }
  void I64x2ExtendHighI32x4U() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ExtendHighI32x4U);
  }

  void I8x16Bitmask() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16Bitmask);
  }
  void I16x8Bitmask() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Bitmask);
  }
  void I32x4Bitmask() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4Bitmask);
  }
  void I64x2Bitmask() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2Bitmask);
  }

  void I8x16AvgrU() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16AvgrU);
  }
  void I16x8AvgrU() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8AvgrU);
  }
  void F32x4Add() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Add);
  }
  void F32x4Ceil() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Ceil);
  }
  void F32x4Floor() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Floor);
  }
  void F32x4Trunc() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Trunc);
  }
  void F32x4Nearest() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Nearest);
  }
  void F64x2Ceil() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Ceil);
  }
  void F64x2Floor() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Floor);
  }
  void F64x2Trunc() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Trunc);
  }
  void F64x2Nearest() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Nearest);
  }
  void F32x4Sub() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Sub);
  }
  void F32x4Mul() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Mul);
  }
  void F32x4Div() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Div);
  }
  void F32x4PMin() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4PMin);
  }
  void F32x4PMax() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4PMax);
  }
  void I16x8Abs() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Abs);
  }
  void I32x4Abs() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4Abs);
  }
  void I64x2Abs() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2Abs);
  }
  void F32x4Sqrt() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Sqrt);
  }
  void F32x4ConvertI32x4S() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4ConvertI32x4S);
  }
  void I32x4TruncSatF32x4S() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4TruncSatF32x4S);
  }
  void I32x4TruncSatF64x2SZero() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4TruncSatF64x2SZero);
  }
  void F64x2Add() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Add);
  }
  void F64x2Sub() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Sub);
  }
  void F64x2Mul() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Mul);
  }
  void F32x4RelaxedMadd() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4RelaxedMadd);
  }
  void F32x4RelaxedNmadd() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4RelaxedNmadd);
  }
  void F64x2RelaxedMadd() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2RelaxedMadd);
  }
  void F64x2RelaxedNmadd() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2RelaxedNmadd);
  }
  void F64x2Div() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Div);
  }
  void F64x2PMin() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2PMin);
  }
  void F64x2PMax() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2PMax);
  }
  void F64x2Sqrt() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Sqrt);
  }

  // Lane integer multiplication wraps modulo the lane width.
  void I16x8Mul() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Mul);
  }
  void I16x8Q15MulRSatS() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Q15MulRSatS);
  }
  void I32x4Mul() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4Mul);
  }
  void I64x2Mul() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2Mul);
  }
  void I16x8ExtaddPairwiseI8x16S() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtaddPairwiseI8x16S);
  }
  void I16x8ExtaddPairwiseI8x16U() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtaddPairwiseI8x16U);
  }
  void I32x4ExtaddPairwiseI16x8S() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtaddPairwiseI16x8S);
  }
  void I32x4ExtaddPairwiseI16x8U() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtaddPairwiseI16x8U);
  }
  void I16x8ExtmulLowI8x16S() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtmulLowI8x16S);
  }
  void I16x8ExtmulHighI8x16S() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtmulHighI8x16S);
  }
  void I16x8ExtmulLowI8x16U() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtmulLowI8x16U);
  }
  void I16x8ExtmulHighI8x16U() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ExtmulHighI8x16U);
  }
  void I32x4ExtmulLowI16x8S() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtmulLowI16x8S);
  }
  void I32x4ExtmulHighI16x8S() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtmulHighI16x8S);
  }
  void I32x4ExtmulLowI16x8U() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtmulLowI16x8U);
  }
  void I32x4ExtmulHighI16x8U() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ExtmulHighI16x8U);
  }
  void I64x2ExtmulLowI32x4S() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ExtmulLowI32x4S);
  }
  void I64x2ExtmulHighI32x4S() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ExtmulHighI32x4S);
  }
  void I64x2ExtmulLowI32x4U() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ExtmulLowI32x4U);
  }
  void I64x2ExtmulHighI32x4U() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ExtmulHighI32x4U);
  }

  // Count the set bits independently in each byte lane.
  void I8x16Popcnt() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16Popcnt);
  }

  // Integer SIMD shifts consume a v128 and an i32 shift count, then produce a v128.
  void I8x16Shl() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16Shl);
  }
  void I8x16ShrS() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16ShrS);
  }
  void I8x16ShrU() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16ShrU);
  }
  void I16x8Shl() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Shl);
  }
  void I16x8ShrS() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ShrS);
  }
  void I16x8ShrU() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8ShrU);
  }
  void I32x4Shl() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4Shl);
  }
  void I32x4ShrS() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ShrS);
  }
  void I32x4ShrU() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4ShrU);
  }
  void I64x2Shl() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2Shl);
  }
  void I64x2ShrS() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ShrS);
  }
  void I64x2ShrU() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2ShrU);
  }

  // Signed and unsigned lane min/max select and return one of their input lanes.
  void I8x16MinS() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16MinS);
  }
  void I8x16MinU() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16MinU);
  }
  void I8x16MaxS() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16MaxS);
  }
  void I8x16MaxU() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16MaxU);
  }
  void I16x8MinS() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8MinS);
  }
  void I16x8MinU() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8MinU);
  }
  void I16x8MaxS() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8MaxS);
  }
  void I16x8MaxU() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8MaxU);
  }
  void I32x4MinS() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4MinS);
  }
  void I32x4MinU() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4MinU);
  }
  void I32x4MaxS() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4MaxS);
  }
  void I32x4MaxU() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4MaxU);
  }

  // Integer lane comparisons consume two v128 values and produce a v128 mask;
  // every true lane is all ones and every false lane is zero.
  void I8x16Eq() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16Eq);
  }
  void I16x8Eq() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Eq);
  }
  void I32x4Eq() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4Eq);
  }
  void I64x2Eq() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2Eq);
  }
  void I8x16GtS() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16GtS);
  }
  void I8x16GtU() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16GtU);
  }
  void I16x8GtS() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8GtS);
  }
  void I16x8GtU() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8GtU);
  }
  void I32x4GtS() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4GtS);
  }
  void I32x4GtU() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4GtU);
  }
  void I64x2GtS() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2GtS);
  }
  // Floating-point lane comparisons consume two v128 values and produce a
  // v128 mask with all bits set in true lanes and zero in false lanes.
  void F32x4Eq() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Eq);
  }
  void F32x4Ne() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Ne);
  }
  void F32x4Lt() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Lt);
  }
  void F32x4Gt() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Gt);
  }
  void F32x4Le() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Le);
  }
  void F32x4Ge() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4Ge);
  }
  void F64x2Eq() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Eq);
  }
  void F64x2Ne() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Ne);
  }
  void F64x2Lt() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Lt);
  }
  void F64x2Gt() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Gt);
  }
  void F64x2Le() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Le);
  }
  void F64x2Ge() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2Ge);
  }

  // Splat consumes one scalar (i32 for 8/16/32-bit lanes, i64 for 64-bit lanes)
  // and produces one v128.
  void I8x16Splat() {
    EmitSIMDOpcode(Wasm::SIMD::I8x16Splat);
  }
  void I16x8Splat() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8Splat);
  }
  void I32x4Splat() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4Splat);
  }
  void I64x2Splat() {
    EmitSIMDOpcode(Wasm::SIMD::I64x2Splat);
  }

  // Integer lanes narrower than 32 bits use i32. Floating-point lanes
  // keep their scalar type. Invalid lane immediates emit nothing.
  bool I8x16ExtractLaneU(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::I8x16ExtractLaneU, Lane, 16);
  }
  bool I16x8ExtractLaneU(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::I16x8ExtractLaneU, Lane, 8);
  }
  bool I32x4ExtractLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::I32x4ExtractLane, Lane, 4);
  }
  bool I64x2ExtractLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::I64x2ExtractLane, Lane, 2);
  }
  bool F32x4ExtractLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::F32x4ExtractLane, Lane, 4);
  }
  bool F64x2ExtractLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::F64x2ExtractLane, Lane, 2);
  }

  // Replace consumes v128 followed by the corresponding scalar.
  bool I8x16ReplaceLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::I8x16ReplaceLane, Lane, 16);
  }
  bool I16x8ReplaceLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::I16x8ReplaceLane, Lane, 8);
  }
  bool I32x4ReplaceLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::I32x4ReplaceLane, Lane, 4);
  }
  bool I64x2ReplaceLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::I64x2ReplaceLane, Lane, 2);
  }
  bool F32x4ReplaceLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::F32x4ReplaceLane, Lane, 4);
  }
  bool F64x2ReplaceLane(uint8_t Lane) {
    return EmitSIMDLaneOpcode(Wasm::SIMD::F64x2ReplaceLane, Lane, 2);
  }
  void I32Add() {
    if (TryFoldZeroConst(ZeroConstKind::I32)) {
      return;
    }
    Body.Emit8(Wasm::I32Add);
  }
  void I32Sub() {
    EmitBinaryOrElideZero(ZeroConstKind::I32, Wasm::I32Sub);
  }
  void I32Mul() {
    Body.Emit8(Wasm::I32Mul);
  }
  void I32And() {
    TryRecordFoldableZExtBitwise(Wasm::I64And);
    Body.Emit8(Wasm::I32And);
  }
  void I32Or() {
    if (LastZeroConstKind == ZeroConstKind::I32 && LastZeroConstOffset != SIZE_MAX &&
        Body.Size() == LastZeroConstEnd) {
      Body.Truncate(LastZeroConstOffset);
      ResetPeepholeTrackers();
      return;
    }
    TryRecordFoldableZExtBitwise(Wasm::I64Or);
    LastLocalSetOffset = SIZE_MAX;
    ConsumeDeadLocal = UINT32_MAX;
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    Body.Emit8(Wasm::I32Or);
  }
  void I32Xor() {
    if (LastZeroConstKind == ZeroConstKind::I32 && LastZeroConstOffset != SIZE_MAX &&
        Body.Size() == LastZeroConstEnd) {
      Body.Truncate(LastZeroConstOffset);
      ResetPeepholeTrackers();
      return;
    }
    TryRecordFoldableZExtBitwise(Wasm::I64Xor);
    LastLocalSetOffset = SIZE_MAX;
    ConsumeDeadLocal = UINT32_MAX;
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    Body.Emit8(Wasm::I32Xor);
  }
  void I32Shl() {
    EmitBinaryOrElideZero(ZeroConstKind::I32, Wasm::I32Shl);
  }
  void I32ShrU() {
    const bool HasZExtWrapConst = (LastI32ConstEnd != SIZE_MAX && Body.Size() == LastI32ConstEnd &&
                                   LastI32ConstWrapOff != SIZE_MAX);
    const size_t SavedWrapOff = LastI32ConstWrapOff;
    const uint32_t Shift = LastI32ConstVal & 31u;
    if (LastZeroConstKind == ZeroConstKind::I32 && LastZeroConstOffset != SIZE_MAX &&
        Body.Size() == LastZeroConstEnd) {
      Body.Truncate(LastZeroConstOffset);
      ResetPeepholeTrackers();
      return;
    }
    LastLocalSetOffset = SIZE_MAX;
    ConsumeDeadLocal = UINT32_MAX;
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    ResetZExt32Peephole();
    Body.Emit8(Wasm::I32ShrU);
    if (HasZExtWrapConst) {
      FoldShrUWrapOff = SavedWrapOff;
      FoldShrUShift = Shift;
      FoldShrUEnd = Body.Size();
    }
  }
  void I32ShrS() {
    EmitBinaryOrElideZero(ZeroConstKind::I32, Wasm::I32ShrS);
  }
  void I32Clz() {
    Body.Emit8(0x67);
  }
  void I32Ctz() {
    Body.Emit8(0x68);
  }
  void I32Popcnt() {
    Body.Emit8(0x69);
  }
  void I32Rotl() {
    Body.Emit8(0x77);
  }
  void I32Rotr() {
    Body.Emit8(Wasm::I32Rotr);
  }
  void I64Clz() {
    ResetZExt32Peephole();
    Body.Emit8(Wasm::I64Clz);
    LastZExt32ProducerEnd = Body.Size();
  }
  void I64Ctz() {
    ResetZExt32Peephole();
    Body.Emit8(Wasm::I64Ctz);
    LastZExt32ProducerEnd = Body.Size();
  }
  void I64Popcnt() {
    ResetZExt32Peephole();
    Body.Emit8(Wasm::I64Popcnt);
    LastZExt32ProducerEnd = Body.Size();
  }
  void I64Add() {
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64Add);
  }
  void I64Sub() {
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64Sub);
  }
  void I64Mul() {
    Body.Emit8(Wasm::I64Mul);
  }
  void I64DivS() {
    Body.Emit8(Wasm::I64DivS);
  }
  void I64DivU() {
    Body.Emit8(Wasm::I64DivU);
  }
  void I64RemS() {
    Body.Emit8(Wasm::I64RemS);
  }
  void I64RemU() {
    Body.Emit8(Wasm::I64RemU);
  }
  void F32Add() {
    Body.Emit8(Wasm::F32Add);
  }
  void F32Sub() {
    Body.Emit8(Wasm::F32Sub);
  }
  void F32Mul() {
    Body.Emit8(Wasm::F32Mul);
  }
  void F32Div() {
    Body.Emit8(Wasm::F32Div);
  }
  void F32Sqrt() {
    Body.Emit8(Wasm::F32Sqrt);
  }
  void F32Ceil() {
    Body.Emit8(Wasm::F32Ceil);
  }
  void F32Floor() {
    Body.Emit8(Wasm::F32Floor);
  }
  void F32Trunc() {
    Body.Emit8(Wasm::F32Trunc);
  }
  void F32Nearest() {
    Body.Emit8(Wasm::F32Nearest);
  }
  void F64Add() {
    Body.Emit8(Wasm::F64Add);
  }
  void F64Sub() {
    Body.Emit8(Wasm::F64Sub);
  }
  void F64Mul() {
    Body.Emit8(Wasm::F64Mul);
  }
  void F64Div() {
    Body.Emit8(Wasm::F64Div);
  }
  void F64Sqrt() {
    Body.Emit8(Wasm::F64Sqrt);
  }
  void F64Ceil() {
    Body.Emit8(Wasm::F64Ceil);
  }
  void F64Floor() {
    Body.Emit8(Wasm::F64Floor);
  }
  void F64Trunc() {
    Body.Emit8(Wasm::F64Trunc);
  }
  void F64Nearest() {
    Body.Emit8(Wasm::F64Nearest);
  }
  void I32TruncF32S() {
    Body.Emit8(Wasm::I32TruncF32S);
  }
  void I32TruncF64S() {
    Body.Emit8(Wasm::I32TruncF64S);
  }
  void I64TruncF32S() {
    Body.Emit8(Wasm::I64TruncF32S);
  }
  void I64TruncF64S() {
    Body.Emit8(Wasm::I64TruncF64S);
  }
  void I64TruncF64U() {
    Body.Emit8(Wasm::I64TruncF64U);
  }
  void F32ConvertI32S() {
    Body.Emit8(Wasm::F32ConvertI32S);
  }
  void F32ConvertI64S() {
    Body.Emit8(Wasm::F32ConvertI64S);
  }
  void F64ConvertI32S() {
    Body.Emit8(Wasm::F64ConvertI32S);
  }
  void F64ConvertI64S() {
    Body.Emit8(Wasm::F64ConvertI64S);
  }
  void F32DemoteF64() {
    Body.Emit8(Wasm::F32DemoteF64);
  }
  void F64PromoteF32() {
    Body.Emit8(Wasm::F64PromoteF32);
  }
  void F32x4DemoteF64x2Zero() {
    EmitSIMDOpcode(Wasm::SIMD::F32x4DemoteF64x2Zero);
  }
  void F64x2PromoteLowF32x4() {
    EmitSIMDOpcode(Wasm::SIMD::F64x2PromoteLowF32x4);
  }
  void I32ReinterpretF32() {
    Body.Emit8(Wasm::I32ReinterpretF32);
  }
  void I64ReinterpretF64() {
    Body.Emit8(Wasm::I64ReinterpretF64);
  }
  void F32ReinterpretI32() {
    Body.Emit8(Wasm::F32ReinterpretI32);
  }
  void F64ReinterpretI64() {
    Body.Emit8(Wasm::F64ReinterpretI64);
  }
  void I64And() {
    const bool MaskU32 = (LastI64ConstEnd != SIZE_MAX && Body.Size() == LastI64ConstEnd && LastI64ConstVal <= 0xFFFFFFFFULL);
    const bool RhsZExt = (LastZExt32ProducerEnd != SIZE_MAX && Body.Size() == LastZExt32ProducerEnd);
    const bool LhsZExt = (PrevOperandWasZExt32Local && PrevOperandZExt32End != SIZE_MAX && Body.Size() == PrevOperandZExt32End);
    ResetZExt32Peephole();
    Body.Emit8(Wasm::I64And);
    if (MaskU32 || RhsZExt || LhsZExt) {
      LastZExt32ProducerEnd = Body.Size();
    }
  }
  void I64Or() {
    const bool BothZExt = (LastZExt32ProducerEnd != SIZE_MAX && Body.Size() == LastZExt32ProducerEnd &&
                           PrevOperandWasZExt32Local && PrevOperandZExt32End != SIZE_MAX && Body.Size() == PrevOperandZExt32End);
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64Or);
    if (BothZExt) {
      LastZExt32ProducerEnd = Body.Size();
    }
  }
  void I64Xor() {
    const bool BothZExt = (LastZExt32ProducerEnd != SIZE_MAX && Body.Size() == LastZExt32ProducerEnd &&
                           PrevOperandWasZExt32Local && PrevOperandZExt32End != SIZE_MAX && Body.Size() == PrevOperandZExt32End);
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64Xor);
    if (BothZExt) {
      LastZExt32ProducerEnd = Body.Size();
    }
  }
  void I64Shl() {
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64Shl);
  }
  void I64ShrU() {
    const bool ShiftGe32 = (LastI64ConstEnd != SIZE_MAX && Body.Size() == LastI64ConstEnd && (LastI64ConstVal & 63ULL) >= 32ULL);
    if (TryFoldZeroConst(ZeroConstKind::I64)) {
      return;
    }
    Body.Emit8(Wasm::I64ShrU);
    if (ShiftGe32) {
      LastZExt32ProducerEnd = Body.Size();
    }
  }
  void I64ShrS() {
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64ShrS);
  }
  void I64Rotl() {
    Body.Emit8(0x89);
  }
  void I64Rotr() {
    Body.Emit8(Wasm::I64Rotr);
  }
  void I32WrapI64() {
    if (CachedI32Local != UINT32_MAX && CachedI32Param != UINT32_MAX &&
        LastPureLocalGetEnd == Body.Size() && LastSimpleValOff != SIZE_MAX &&
        LastSimpleValEnd == Body.Size() &&
        TryRewriteLocalGetToCachedI32(LastSimpleValOff)) {
      return;
    }
    if (LastExtendU32Offset != SIZE_MAX && Body.Size() == LastExtendU32End &&
        (BranchHints.empty() || BranchHints.back().Offset < LastExtendU32Offset)) {
      Body.Truncate(LastExtendU32Offset);
      ResetZExt32Peephole();
      return;
    }
    const bool FromZExt = (LastZExt32ProducerEnd != SIZE_MAX && Body.Size() == LastZExt32ProducerEnd);
    // C3-w223: Disable eager Wrap32Alias local.tee (+2 B/miss vs -1 B/hit).
    // Live v1.9.51 WAT audit proved net bloat: py_re_6448ab +41 B (22 tees / 3 hits),
    // py_json_5848b0 +57 B (32 tees / 7 hits), plus 4 wasted i32 locals per function.
    // Only re-enable with proven >=4-use def-use analysis. w64 output is unchanged.
    uint32_t WrapCandPhys = UINT32_MAX;
    constexpr bool EnableEagerWrap32Alias = false;
    if (EnableEagerWrap32Alias && WrapMem32Addresses && !FromZExt && LastPureLocalGetEnd == Body.Size() &&
        LastSimpleValOff != SIZE_MAX && LastSimpleValEnd == Body.Size() &&
        (BranchHints.empty() || BranchHints.back().Offset < LastSimpleValOff)) {
      if (TryDecodeTrailingLocalGet(LastSimpleValOff, WrapCandPhys) && !IsWrap32DstPhys(WrapCandPhys)) {
        for (const auto& E : Wrap32Aliases) {
          if (E.Valid && E.Depth <= ControlDepth && E.SrcPhys == WrapCandPhys && E.DstLogical != UINT32_MAX) {
            Body.Truncate(LastSimpleValOff);
            ResetPeepholeTrackers();
            Body.EmitOpcodeAndULEB128(Wasm::LocalGet, LocalIndex(E.DstLogical));
            return;
          }
        }
      } else {
        WrapCandPhys = UINT32_MAX;
      }
    }
    const size_t SavedGetOff = (FromZExt && LastZExtLocalGetOffset != SIZE_MAX) ? LastZExtLocalGetOffset : SIZE_MAX;
    const size_t PrevWrapOff = LastWrapFromZExt32Offset;
    const size_t PrevWrapEnd = LastWrapFromZExt32End;
    ResetZExt32Peephole();
    const size_t Off = Body.Size();
    Body.Emit8(Wasm::I32WrapI64);
    if (WrapCandPhys != UINT32_MAX && (IsFirstUseLayout || !LocalMap.empty())) {
      auto& E = Wrap32Aliases[Wrap32AliasNext++ % MaxWrap32AliasSlots];
      const uint32_t DstLogical = GetOrAddScratchLocal(ValType::I32, E.DstLogical);
      const uint32_t DstPhys = LocalIndex(DstLogical);
      E.SrcPhys = WrapCandPhys;
      E.Depth = ControlDepth;
      E.Valid = true;
      Body.EmitOpcodeAndULEB128(Wasm::LocalTee, DstPhys);
      ResetPeepholeTrackers();
    }
    if (FromZExt) {
      LastWrapFromZExt32Offset = Off;
      LastWrapFromZExt32End = Body.Size();
      if (SavedGetOff != SIZE_MAX && PrevWrapEnd == SavedGetOff) {
        PrevZExtWrapOffset = PrevWrapOff;
        PrevZExtWrapEnd = PrevWrapEnd;
        CurZExtLocalGetStart = SavedGetOff;
      }
    }
  }
  void I64ExtendI32S() {
    ResetZExt32Peephole();
    Body.Emit8(Wasm::I64ExtendI32S);
  }
  void I64ExtendI32U() {
    if (FoldShrUEnd != SIZE_MAX && Body.Size() == FoldShrUEnd &&
        (BranchHints.empty() || BranchHints.back().Offset < FoldShrUWrapOff)) {
      const uint32_t Shift = FoldShrUShift;
      Body.Truncate(FoldShrUWrapOff);
      ResetZExt32Peephole();
      if (Shift != 0u) {
        Body.Emit8(Wasm::I64Const);
        Body.EmitSLEB128(static_cast<int64_t>(Shift));
        Body.Emit8(Wasm::I64ShrU);
      }
      LastZExt32ProducerEnd = Body.Size();
      return;
    }
    if (FoldBitwiseEnd != SIZE_MAX && Body.Size() == FoldBitwiseEnd &&
        (BranchHints.empty() || BranchHints.back().Offset < FoldBitwiseWrapA)) {
      const size_t BLen = FoldBitwiseWrapB - (FoldBitwiseWrapA + 1);
      uint8_t SavedB[12];
      if (BLen <= sizeof(SavedB)) {
        std::memcpy(SavedB, Body.Ptr() + FoldBitwiseWrapA + 1, BLen);
        const uint8_t Op64 = FoldBitwiseOp64;
        Body.Truncate(FoldBitwiseWrapA);
        Body.Append(SavedB, BLen);
        Body.Emit8(Op64);
        ResetZExt32Peephole();
        LastZExt32ProducerEnd = Body.Size();
        return;
      }
    }
    if (LastWrapFromZExt32Offset != SIZE_MAX && Body.Size() == LastWrapFromZExt32End &&
        (BranchHints.empty() || BranchHints.back().Offset < LastWrapFromZExt32Offset)) {
      Body.Truncate(LastWrapFromZExt32Offset);
      ResetZExt32Peephole();
      LastZExt32ProducerEnd = Body.Size();
      return;
    }
    ResetZExt32Peephole();
    const size_t Off = Body.Size();
    Body.Emit8(Wasm::I64ExtendI32U);
    LastExtendU32Offset = Off;
    LastExtendU32End = Body.Size();
    LastZExt32ProducerEnd = Body.Size();
  }
  void Drop() {
    Body.Emit8(Wasm::Drop);
  }
  // Selects between two values of the same type using an i32 condition.
  // The stack order is value-if-true, value-if-false, condition.
  void Select() {
    Body.Emit8(Wasm::Select);
  }
  void MemoryCopy(uint32_t DstMemory = 0, uint32_t SrcMemory = 0) {
    if (WrapMem32Addresses) {
      // Stack: [dst:i64, src:i64, len:i64] -> [dst:i32, src:i32, len:i32]
      const uint32_t LenLocal = GetOrAddScratchLocal(ValType::I64, ScratchI64A);
      const uint32_t SrcLocal = GetOrAddScratchLocal(ValType::I64, ScratchI64B);
      LocalSet(LenLocal);
      LocalSet(SrcLocal);
      I32WrapI64();
      LocalGet(SrcLocal);
      I32WrapI64();
      LocalGet(LenLocal);
      I32WrapI64();
    }
    Body.Emit8(0xFC);
    Body.EmitULEB128(0x0A);
    Body.EmitULEB128(DstMemory);
    Body.EmitULEB128(SrcMemory);
  }
  void MemoryFill(uint32_t DstMemory = 0) {
    if (WrapMem32Addresses) {
      // Stack: [dst:i64, val:i32, len:i64] -> [dst:i32, val:i32, len:i32]
      const uint32_t LenLocal = GetOrAddScratchLocal(ValType::I64, ScratchI64A);
      const uint32_t ValLocal = GetOrAddScratchLocal(ValType::I32, ScratchI32A);
      LocalSet(LenLocal);
      LocalSet(ValLocal);
      I32WrapI64();
      LocalGet(ValLocal);
      LocalGet(LenLocal);
      I32WrapI64();
    }
    Body.Emit8(0xFC);
    Body.EmitULEB128(0x0B);
    Body.EmitULEB128(DstMemory);
  }

  /**
   * @brief Opt-in adaptive address/table index wrapping for memory32/table32
   * modules. Defaults to false (zero overhead, bit-identical mem64/table64).
   * Requires LocalLayout::FirstUse when wrapping stores/atomics/bulk ops.
   */
  void SetAddressMode(const ModuleConfig& Cfg) {
    WrapMem32Addresses = (Cfg.MemoryWidth == MemoryAddressWidth::I32);
    WrapTable32Indices = (Cfg.TableWidth == TableIndexWidth::I32);
  }
  /**
   * Cache `i32.wrap_i64(local.get Param)` once in the w32 prologue so repeated
   * mem32 context loads/stores emit `local.get ctx32` instead of
   * `local.get 0; i32.wrap_i64`. Zero impact when WrapMem32Addresses is false.
   */
  void EnableCachedI32Param(uint32_t ParamLogicalIndex) {
    if (!WrapMem32Addresses || CachedI32Local != UINT32_MAX || ControlDepth != 0) {
      return;
    }
    const uint32_t Slot = GetOrAddScratchLocal(ValType::I32, CachedI32Local);
    // Keep CachedI32Param unset while emitting the initializer itself!
    LocalGet(ParamLogicalIndex);
    I32WrapI64();
    LocalSet(Slot);
    // H3-w309: Track prologue `local.set ctx32` so an immediate `local.get param; i32.wrap_i64`
    // folds into `local.tee ctx32` (-2 B / -1 op on every w32 block and helper).
    CachedI32InitSetOff = LastLocalSetOffset;
    CachedI32InitSetEnd = LastLocalSetEnd;
    CachedI32Param = ParamLogicalIndex;
  }

  // H2-w330: allocate a lazy ValType::I32 scratch local without ABI/struct changes.
  uint32_t AllocI32Scratch(uint32_t& Slot) {
    return GetOrAddScratchLocal(ValType::I32, Slot);
  }

  uint32_t AllocI64Scratch(uint32_t& Slot) {
    return GetOrAddScratchLocal(ValType::I64, Slot);
  }

  // -- Linear memory access --------------------------------------------------
  // For memory64, the address operand consumed by these instructions is i64.
  // The memarg offset itself is a u64 LEB128 value. Alignment is the Wasm
  // natural-alignment exponent (log2(bytes)) and may be reduced, but never
  // increased beyond the operation's natural alignment.
  bool I32Load(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I32Load, Offset, AlignLog2, 2, MemoryIndex);
  }
  bool I64Load(uint64_t Offset, uint32_t AlignLog2 = 3, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Load, Offset, AlignLog2, 3, MemoryIndex);
  }
  bool I32Store(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I32Store, Offset, AlignLog2, 2, MemoryIndex);
  }
  bool I64Store(uint64_t Offset, uint32_t AlignLog2 = 3, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Store, Offset, AlignLog2, 3, MemoryIndex);
  }
  bool I32Load8S(uint64_t Offset, uint32_t AlignLog2 = 0, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I32Load8S, Offset, AlignLog2, 0, MemoryIndex);
  }
  bool I32Load8U(uint64_t Offset, uint32_t AlignLog2 = 0, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I32Load8U, Offset, AlignLog2, 0, MemoryIndex);
  }
  bool I32Load16S(uint64_t Offset, uint32_t AlignLog2 = 1, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I32Load16S, Offset, AlignLog2, 1, MemoryIndex);
  }
  bool I32Load16U(uint64_t Offset, uint32_t AlignLog2 = 1, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I32Load16U, Offset, AlignLog2, 1, MemoryIndex);
  }
  bool I64Load8S(uint64_t Offset, uint32_t AlignLog2 = 0, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Load8S, Offset, AlignLog2, 0, MemoryIndex);
  }
  bool I64Load8U(uint64_t Offset, uint32_t AlignLog2 = 0, uint32_t MemoryIndex = 0) {
    const bool Ok = EmitMemoryAccess(Wasm::I64Load8U, Offset, AlignLog2, 0, MemoryIndex);
    if (Ok) {
      LastZExt32ProducerEnd = Body.Size();
    }
    return Ok;
  }
  bool I64Load16S(uint64_t Offset, uint32_t AlignLog2 = 1, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Load16S, Offset, AlignLog2, 1, MemoryIndex);
  }
  bool I64Load16U(uint64_t Offset, uint32_t AlignLog2 = 1, uint32_t MemoryIndex = 0) {
    const bool Ok = EmitMemoryAccess(Wasm::I64Load16U, Offset, AlignLog2, 1, MemoryIndex);
    if (Ok) {
      LastZExt32ProducerEnd = Body.Size();
    }
    return Ok;
  }
  bool I64Load32S(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Load32S, Offset, AlignLog2, 2, MemoryIndex);
  }
  bool I64Load32U(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    const bool Ok = EmitMemoryAccess(Wasm::I64Load32U, Offset, AlignLog2, 2, MemoryIndex);
    if (Ok) {
      LastZExt32ProducerEnd = Body.Size();
    }
    return Ok;
  }
  bool F32Load(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(0x2A, Offset, AlignLog2, 2, MemoryIndex);
  }
  bool F64Load(uint64_t Offset, uint32_t AlignLog2 = 3, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(0x2B, Offset, AlignLog2, 3, MemoryIndex);
  }
  bool F32Store(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(0x38, Offset, AlignLog2, 2, MemoryIndex);
  }
  bool F64Store(uint64_t Offset, uint32_t AlignLog2 = 3, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(0x39, Offset, AlignLog2, 3, MemoryIndex);
  }
  bool I32Store8(uint64_t Offset, uint32_t AlignLog2 = 0, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I32Store8, Offset, AlignLog2, 0, MemoryIndex);
  }
  bool I32Store16(uint64_t Offset, uint32_t AlignLog2 = 1, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I32Store16, Offset, AlignLog2, 1, MemoryIndex);
  }
  bool I64Store8(uint64_t Offset, uint32_t AlignLog2 = 0, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Store8, Offset, AlignLog2, 0, MemoryIndex);
  }
  bool I64Store16(uint64_t Offset, uint32_t AlignLog2 = 1, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Store16, Offset, AlignLog2, 1, MemoryIndex);
  }
  bool I64Store32(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Store32, Offset, AlignLog2, 2, MemoryIndex);
  }

  // -- 128-bit SIMD memory access -------------------------------------------
  // These core SIMD operations use memory64's u64 memarg offsets. Alignment
  // may be reduced from the natural 16-byte alignment, but may not be raised.
  bool V128Load(uint64_t Offset, uint32_t AlignLog2 = 4, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryAccess(Wasm::SIMD::V128Load, Offset, AlignLog2, 4, MemoryIndex);
  }
  bool V128Load32Splat(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryAccess(Wasm::SIMD::V128Load32Splat, Offset, AlignLog2, 2, MemoryIndex);
  }
  bool V128Load64Splat(uint64_t Offset, uint32_t AlignLog2 = 3, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryAccess(Wasm::SIMD::V128Load64Splat, Offset, AlignLog2, 3, MemoryIndex);
  }
  bool V128Load32Zero(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryAccess(Wasm::SIMD::V128Load32Zero, Offset, AlignLog2, 2, MemoryIndex);
  }
  bool V128Load64Zero(uint64_t Offset, uint32_t AlignLog2 = 3, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryAccess(Wasm::SIMD::V128Load64Zero, Offset, AlignLog2, 3, MemoryIndex);
  }
  bool V128Store(uint64_t Offset, uint32_t AlignLog2 = 4, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryAccess(Wasm::SIMD::V128Store, Offset, AlignLog2, 4, MemoryIndex);
  }
  bool V128Store8Lane(uint64_t Offset, uint32_t AlignLog2, uint8_t Lane, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryLaneAccess(Wasm::SIMD::V128Store8Lane, Offset, AlignLog2, 0, Lane, 16, MemoryIndex);
  }
  bool V128Store16Lane(uint64_t Offset, uint32_t AlignLog2, uint8_t Lane, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryLaneAccess(Wasm::SIMD::V128Store16Lane, Offset, AlignLog2, 1, Lane, 8, MemoryIndex);
  }
  bool V128Store32Lane(uint64_t Offset, uint32_t AlignLog2, uint8_t Lane, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryLaneAccess(Wasm::SIMD::V128Store32Lane, Offset, AlignLog2, 2, Lane, 4, MemoryIndex);
  }
  bool V128Store64Lane(uint64_t Offset, uint32_t AlignLog2, uint8_t Lane, uint32_t MemoryIndex = 0) {
    return EmitSIMDMemoryLaneAccess(Wasm::SIMD::V128Store64Lane, Offset, AlignLog2, 3, Lane, 2, MemoryIndex);
  }

  // -- Sequentially consistent atomic synchronization ----------------------
  // atomic.fence has no address or memarg. Its trailing zero byte is a
  // reserved immediate required by the binary encoding.
  void AtomicFence() {
    Body.Emit8(Wasm::Atomic::Prefix);
    Body.EmitULEB128(Wasm::Atomic::AtomicFence);
    Body.Emit8(0);
  }

  // -- Sequentially consistent atomic memory access -------------------------
  // These instructions validate only for shared memory. Their memarg
  // alignment is fixed to the operation's natural alignment; the effective
  // runtime address must also be naturally aligned or the instruction traps.
  // Memory64 addresses and memarg offsets are both i64/u64 respectively.
  bool MemoryAtomicNotify(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(0x00, Offset, 2, MemoryIndex);
  }
  bool I32AtomicLoad(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(0x10, Offset, 2, MemoryIndex);
  }
  bool I32AtomicStore(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(0x17, Offset, 2, MemoryIndex);
  }
  bool I32AtomicRmwAdd(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(0x1E, Offset, 2, MemoryIndex);
  }
  bool I32AtomicRmwCmpxchg(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(0x48, Offset, 2, MemoryIndex);
  }
  bool I64AtomicLoad8U(uint64_t Offset, uint32_t MemoryIndex = 0) {
    const bool Ok = EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicLoad8U, Offset, 0, MemoryIndex);
    if (Ok) LastZExt32ProducerEnd = Body.Size();
    return Ok;
  }
  bool I64AtomicLoad16U(uint64_t Offset, uint32_t MemoryIndex = 0) {
    const bool Ok = EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicLoad16U, Offset, 1, MemoryIndex);
    if (Ok) LastZExt32ProducerEnd = Body.Size();
    return Ok;
  }
  bool I64AtomicLoad32U(uint64_t Offset, uint32_t MemoryIndex = 0) {
    const bool Ok = EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicLoad32U, Offset, 2, MemoryIndex);
    if (Ok) LastZExt32ProducerEnd = Body.Size();
    return Ok;
  }
  bool I64AtomicLoad(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicLoad, Offset, 3, MemoryIndex);
  }
  bool I64AtomicStore8(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicStore8, Offset, 0, MemoryIndex);
  }
  bool I64AtomicStore16(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicStore16, Offset, 1, MemoryIndex);
  }
  bool I64AtomicStore32(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicStore32, Offset, 2, MemoryIndex);
  }
  bool I64AtomicStore(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicStore, Offset, 3, MemoryIndex);
  }

  // RMW operations consume an i64 address followed by an i64 operand and
  // leave the old memory value as an i64 (narrow operations zero-extend it).
  // The encoded alignment is the natural alignment; a misaligned effective
  // address traps at runtime.
  bool I64AtomicRmw8AddU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw8AddU, Offset, 0, MemoryIndex);
  }
  bool I64AtomicRmw16AddU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw16AddU, Offset, 1, MemoryIndex);
  }
  bool I64AtomicRmw32AddU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw32AddU, Offset, 2, MemoryIndex);
  }
  bool I64AtomicRmwAdd(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmwAdd, Offset, 3, MemoryIndex);
  }
  bool I64AtomicRmw8SubU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw8SubU, Offset, 0, MemoryIndex);
  }
  bool I64AtomicRmw16SubU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw16SubU, Offset, 1, MemoryIndex);
  }
  bool I64AtomicRmw32SubU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw32SubU, Offset, 2, MemoryIndex);
  }
  bool I64AtomicRmwSub(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmwSub, Offset, 3, MemoryIndex);
  }
  bool I64AtomicRmw8AndU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw8AndU, Offset, 0, MemoryIndex);
  }
  bool I64AtomicRmw16AndU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw16AndU, Offset, 1, MemoryIndex);
  }
  bool I64AtomicRmw32AndU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw32AndU, Offset, 2, MemoryIndex);
  }
  bool I64AtomicRmwAnd(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmwAnd, Offset, 3, MemoryIndex);
  }
  bool I64AtomicRmw8OrU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw8OrU, Offset, 0, MemoryIndex);
  }
  bool I64AtomicRmw16OrU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw16OrU, Offset, 1, MemoryIndex);
  }
  bool I64AtomicRmw32OrU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw32OrU, Offset, 2, MemoryIndex);
  }
  bool I64AtomicRmwOr(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmwOr, Offset, 3, MemoryIndex);
  }
  bool I64AtomicRmw8XorU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw8XorU, Offset, 0, MemoryIndex);
  }
  bool I64AtomicRmw16XorU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw16XorU, Offset, 1, MemoryIndex);
  }
  bool I64AtomicRmw32XorU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw32XorU, Offset, 2, MemoryIndex);
  }
  bool I64AtomicRmwXor(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmwXor, Offset, 3, MemoryIndex);
  }
  bool I64AtomicRmw8SwapU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw8SwapU, Offset, 0, MemoryIndex);
  }
  bool I64AtomicRmw16SwapU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw16SwapU, Offset, 1, MemoryIndex);
  }
  bool I64AtomicRmw32SwapU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw32SwapU, Offset, 2, MemoryIndex);
  }
  bool I64AtomicRmwSwap(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmwSwap, Offset, 3, MemoryIndex);
  }
  // Compare-exchange stack order is address, expected, replacement.
  bool I64AtomicRmw8CmpxchgU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw8CmpxchgU, Offset, 0, MemoryIndex);
  }
  bool I64AtomicRmw16CmpxchgU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw16CmpxchgU, Offset, 1, MemoryIndex);
  }
  bool I64AtomicRmw32CmpxchgU(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmw32CmpxchgU, Offset, 2, MemoryIndex);
  }
  bool I64AtomicRmwCmpxchg(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicRmwCmpxchg, Offset, 3, MemoryIndex);
  }

  // -- Control flow ----------------------------------------------------------
  void Unreachable() {
    ResetConstI64Local();
    ResetPeepholeTrackers();
    ZExt32Locals = 0;
    ZExt32Reachable = false;
    Body.Emit8(Wasm::Unreachable);
  }
  bool Block() {
    if (ControlDepth == std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    ResetPeepholeTrackers();
    PushZExtFrame(false, false);
    ++ControlDepth;
    Body.EmitU8x2(Wasm::Block, Wasm::Empty);
    return true;
  }
  bool Block(ValType Result) {
    if (ControlDepth == std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    ResetPeepholeTrackers();
    PushZExtFrame(false, false);
    ++ControlDepth;
    Body.EmitU8x2(Wasm::Block, static_cast<uint8_t>(Result));
    return true;
  }
  uint32_t CurrentControlDepth() const {
    return ControlDepth;
  }
  bool If() {
    if (ControlDepth == std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    ResetPeepholeTrackers();
    PushZExtFrame(false, true);
    ++ControlDepth;
    Body.EmitU8x2(Wasm::If, Wasm::Empty);
    return true;
  }
  bool If(BranchHintKind Hint) {
    if (ControlDepth == std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    ResetPeepholeTrackers();
    PushZExtFrame(false, true);
    BranchHints.push_back(BranchHint{static_cast<uint32_t>(Body.Size()), static_cast<uint8_t>(Hint)});
    ++ControlDepth;
    Body.EmitU8x2(Wasm::If, Wasm::Empty);
    return true;
  }
  bool IfLikely() {
    return If(BranchHintKind::Likely);
  }
  bool IfUnlikely() {
    return If(BranchHintKind::Unlikely);
  }
  bool Loop() {
    if (ControlDepth == std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    ResetConstI64Local();
    ResetPeepholeTrackers();
    PushZExtFrame(true, false);
    ZExt32Locals = 0;
    ++ControlDepth;
    Body.EmitU8x2(Wasm::Loop, Wasm::Empty);
    return true;
  }
  // Branch depths 0..ControlDepth address an open block or the implicit
  // function label. Invalid depths are rejected without emitting bytes.
  bool Br(uint32_t Depth) {
    if (Depth > ControlDepth) {
      return false;
    }
    ResetConstI64Local();
    ResetPeepholeTrackers();
    RecordZExtBranchExit(Depth);
    ZExt32Locals = 0;
    ZExt32Reachable = false;
    Body.EmitOpcodeAndULEB128(Wasm::Br, Depth);
    return true;
  }
  bool BrIf(uint32_t Depth) {
    if (Depth > ControlDepth) {
      return false;
    }
    ResetConstI64Local();
    ResetPeepholeTrackers();
    RecordZExtBranchExit(Depth);
    Body.EmitOpcodeAndULEB128(Wasm::BrIf, Depth);
    return true;
  }
  bool BrIf(uint32_t Depth, BranchHintKind Hint) {
    if (Depth > ControlDepth) {
      return false;
    }
    ResetConstI64Local();
    ResetPeepholeTrackers();
    RecordZExtBranchExit(Depth);
    BranchHints.push_back(BranchHint{static_cast<uint32_t>(Body.Size()), static_cast<uint8_t>(Hint)});
    Body.EmitOpcodeAndULEB128(Wasm::BrIf, Depth);
    return true;
  }
  bool BrIfLikely(uint32_t Depth) {
    return BrIf(Depth, BranchHintKind::Likely);
  }
  bool BrIfUnlikely(uint32_t Depth) {
    return BrIf(Depth, BranchHintKind::Unlikely);
  }
  std::span<const BranchHint> GetBranchHints() const {
    return BranchHints;
  }
  fextl::vector<BranchHint> TakeBranchHints() {
    return std::move(BranchHints);
  }
  bool BrTable(std::span<const uint32_t> Depths, uint32_t DefaultDepth) {
    if (Depths.size() > std::numeric_limits<uint32_t>::max() || DefaultDepth > ControlDepth) {
      return false;
    }
    for (uint32_t Depth : Depths) {
      if (Depth > ControlDepth) {
        return false;
      }
    }
    for (uint32_t Depth : Depths) {
      RecordZExtBranchExit(Depth);
    }
    RecordZExtBranchExit(DefaultDepth);
    ResetConstI64Local();
    ResetPeepholeTrackers();
    ZExt32Locals = 0;
    ZExt32Reachable = false;
    constexpr uint8_t BrTableOpcode = 0x0E;
    Body.Emit8(BrTableOpcode);
    Body.EmitULEB128(Depths.size());
    for (uint32_t Depth : Depths) {
      Body.EmitULEB128(Depth);
    }
    Body.EmitULEB128(DefaultDepth);
    return true;
  }
  bool Else() {
    if (ControlDepth == 0) {
      return false;
    }
    ResetConstI64Local();
    ResetPeepholeTrackers();
    if (!ZExtFrames.empty()) {
      auto& F = ZExtFrames.back();
      if (ZExt32Reachable) {
        F.ExitMask &= ZExt32Locals;
        F.HasExit = true;
      }
      F.HasElse = true;
      ZExt32Locals = F.EntryMask;
      ZExt32Reachable = F.EntryReachable;
    } else {
      ZExt32Locals = 0;
      ZExt32Reachable = true;
    }
    Body.Emit8(Wasm::Else);
    return true;
  }
  bool End() {
    if (ControlDepth == 0) {
      return false;
    }
    PruneWrap32AliasesAboveDepth(ControlDepth - 1);
    ResetPeepholeTrackers();
    if (!ZExtFrames.empty()) {
      const auto F = ZExtFrames.back();
      ZExtFrames.pop_back();
      if (F.IsLoop) {
        ZExt32Locals = 0;
      } else {
        uint64_t Out = ~uint64_t {0};
        bool Any = false;
        if (ZExt32Reachable) {
          Out &= ZExt32Locals;
          Any = true;
        }
        if (F.HasExit) {
          Out &= F.ExitMask;
          Any = true;
        }
        if (F.IsIf && !F.HasElse && F.EntryReachable) {
          Out &= F.EntryMask;
          Any = true;
        }
        ZExt32Reachable = Any;
        ZExt32Locals = Any ? Out : 0;
      }
    } else {
      ZExt32Locals = 0;
    }
    --ControlDepth;
    if (LastConstI64Local != UINT32_MAX && ControlDepth < LastConstI64LocalDepth) {
      ResetConstI64Local();
    }
    PruneConstI64CacheDepth(ControlDepth);
    Body.Emit8(Wasm::End);
    return true;
  }
  void Return() {
    ResetConstI64Local();
    ResetPeepholeTrackers();
    ZExt32Locals = 0;
    ZExt32Reachable = false;
    Body.Emit8(Wasm::Return);
  }

  // -- Calls: the CPS exit surface -------------------------------------------
  /**
   * Tail call to a known function. Intra-generation block links must use this
   * (zero dispatch cost, stack-flat). Emitter-level invariant: every block
   * exit is one of ReturnCall / ReturnCallIndirect / Return.
   */
  void ReturnCall(uint32_t FuncIndex) {
    ResetConstI64Local();
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::ReturnCall);
    Body.EmitULEB128(FuncIndex);
  }
  /**
   * Tail call through a LinkTable slot (cross-generation / dynamic).
   * TableIndex defaults to the single LinkTable; TypeIndex must reference
   * BlockABIType() for block dispatch.
   */
  void CallIndirect(uint32_t TypeIndex, uint32_t TableIndex = 0) {
    ResetConstI64Local();
    ResetPeepholeTrackers();
    if (WrapTable32Indices) {
      I32WrapI64();
    }
    Body.Emit8(0x11); // call_indirect
    Body.EmitULEB128(TypeIndex);
    Body.EmitULEB128(TableIndex);
  }
  void ReturnCallIndirect(uint32_t TypeIndex, uint32_t TableIndex = 0) {
    ResetConstI64Local();
    ResetPeepholeTrackers();
    if (WrapTable32Indices) {
      I32WrapI64();
    }
    Body.Emit8(Wasm::ReturnCallIndirect);
    Body.EmitULEB128(TypeIndex);
    Body.EmitULEB128(TableIndex);
  }
  // `FuncIndex` is an absolute function index, including imported functions.
  void Call(uint32_t FuncIndex) {
    ResetConstI64Local();
    ResetPeepholeTrackers();
    Body.EmitOpcodeAndULEB128(Wasm::Call, FuncIndex);
  }
  // Reserve a fixed-width u32 LEB so patching preserves all later call and
  // branch-hint offsets. Wasm permits zero padding up to five bytes.
  size_t CallPlaceholder(bool Tail = false) {
    ResetConstI64Local();
    ResetPeepholeTrackers();
    Body.Emit8(Tail ? Wasm::ReturnCall : Wasm::Call);
    const size_t Offset = Body.Size();
    for (unsigned I = 1; I < CallIndexBytes; ++I) {
      Body.Emit8(0x80);
    }
    Body.Emit8(0);
    return Offset;
  }
  bool PatchCall(size_t Offset, uint32_t FuncIndex) {
    if (Offset > Body.Size() || Body.Size() - Offset < CallIndexBytes ||
        (CallIndexBytes < 5 && FuncIndex >= (1u << (7 * CallIndexBytes)))) {
      return false;
    }
    for (unsigned I = 1; I < CallIndexBytes; ++I) {
      Body.PatchByte(Offset++, static_cast<uint8_t>((FuncIndex & 0x7f) | 0x80));
      FuncIndex >>= 7;
    }
    Body.PatchByte(Offset, static_cast<uint8_t>(FuncIndex));
    return true;
  }

  /**
   * @brief Terminates the body and hands out the bare WasmFunctionBody.
   * The FunctionEmitter must not be used after Finish; keep it alive while the
   * returned body is consumed (ModuleBuilder copies on insert).
   */
  WasmFunctionBody Finish() {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::End);
    if (IsFirstUseLayout || !LocalMap.empty()) {
      // All call placeholders are patched before prepending the local runs.
      // Reuse a thread_local prefix buffer and prepend in-place inside Body
      // to avoid allocating and copying a second full-function CodeBuffer.
      thread_local CodeBuffer LocalPrefix;
      LocalPrefix.Clear();
      LocalPrefix.Reserve(5 + 2 * UsedTypes.size());
      EmitLocalDeclarations(LocalPrefix, UsedTypes);
      const uint32_t PrefixSize = static_cast<uint32_t>(LocalPrefix.Size());
      for (auto& Hint : BranchHints) {
        Hint.Offset += PrefixSize;
      }
      Body.Prepend(LocalPrefix.Ptr(), PrefixSize);
    }
    return WasmFunctionBody {Body.Ptr(), Body.Size()};
  }

  fextl::vector<uint8_t> FinishAndTake() {
    Finish();
    return Body.TakeData();
  }

private:
  void EmitSIMDOpcode(uint32_t Subopcode) {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Subopcode);
  }

  bool EmitSIMDLaneOpcode(uint32_t Subopcode, uint8_t Lane, uint8_t LaneCount) {
    if (Lane >= LaneCount) {
      return false;
    }
    EmitSIMDOpcode(Subopcode);
    Body.Emit8(Lane);
    return true;
  }

  uint32_t GetOrAddScratchLocal(ValType Type, uint32_t& Slot) {
    if (Slot == UINT32_MAX) {
      if (IsFirstUseLayout || !LocalMap.empty()) {
        // LocalLayout::FirstUse mode: allocate in the logical LocalMap space so
        // LocalIndex(Slot) assigns a fresh, non-colliding physical index.
        const uint32_t Logical = NumParams + static_cast<uint32_t>(LocalMap.size());
        LocalMap.push_back(LocalMapping {Type, UINT32_MAX});
        Slot = Logical;
      } else {
        Slot = NumParams + static_cast<uint32_t>(UsedTypes.size());
        UsedTypes.push_back(Type);
      }
    }
    return Slot;
  }

  bool TryRewriteLocalGetToCachedI32(size_t GetOff) {
    if (CachedI32Local == UINT32_MAX || CachedI32Param == UINT32_MAX ||
        GetOff == SIZE_MAX || GetOff >= Body.Size() ||
        (!BranchHints.empty() && BranchHints.back().Offset >= GetOff)) {
      return false;
    }
    const uint8_t* Data = Body.Ptr();
    if (Data[GetOff] != Wasm::LocalGet) {
      return false;
    }
    uint64_t GotIdx = 0;
    unsigned Shift = 0;
    size_t Pos = GetOff + 1;
    bool Ok = false;
    while (Pos < Body.Size() && Shift < 64) {
      const uint8_t B = Data[Pos++];
      GotIdx |= static_cast<uint64_t>(B & 0x7Fu) << Shift;
      Shift += 7;
      if ((B & 0x80u) == 0) {
        Ok = (Pos == Body.Size());
        break;
      }
    }
    if (!Ok || GotIdx != static_cast<uint64_t>(LocalIndex(CachedI32Param))) {
      return false;
    }
    if (CachedI32InitSetOff != SIZE_MAX && CachedI32InitSetEnd == GetOff &&
        Data[CachedI32InitSetOff] == Wasm::LocalSet &&
        (BranchHints.empty() || BranchHints.back().Offset < CachedI32InitSetOff)) {
      Body.PatchByte(CachedI32InitSetOff, Wasm::LocalTee);
      Body.Truncate(GetOff);
      ResetPeepholeTrackers();
      return true;
    }
    Body.Truncate(GetOff);
    ResetPeepholeTrackers();
    Body.EmitOpcodeAndULEB128(Wasm::LocalGet, LocalIndex(CachedI32Local));
    return true;
  }

  void WrapOneValueStoreAddr(ValType ValT, uint32_t& Slot) {
    if (LastSimpleValPrevWasLocalGet && LastSimpleValOff != SIZE_MAX &&
        LastSimpleValEnd == Body.Size() &&
        (BranchHints.empty() || BranchHints.back().Offset < LastSimpleValOff)) {
      const size_t ValLen = Body.Size() - LastSimpleValOff;
      if (ValLen > 0 && ValLen <= 16) {
        const size_t SavedPrevGetOff = PrevSimpleValLocalGetOff;
        uint8_t Saved[16];
        std::memcpy(Saved, Body.Ptr() + LastSimpleValOff, ValLen);
        Body.Truncate(LastSimpleValOff);
        const bool UsedCached = TryRewriteLocalGetToCachedI32(SavedPrevGetOff);
        if (!UsedCached) {
          ResetPeepholeTrackers();
          I32WrapI64();
        }
        Body.Append(Saved, ValLen);
        return;
      }
    }
    const uint32_t ValLocal = GetOrAddScratchLocal(ValT, Slot);
    LocalSet(ValLocal);
    I32WrapI64();
    LocalGet(ValLocal);
  }

  void WrapTwoValueStoreAddr(ValType ValT, uint32_t& SlotA, uint32_t& SlotB) {
    const uint32_t RepLocal = GetOrAddScratchLocal(ValT, SlotB);
    const uint32_t ExpLocal = GetOrAddScratchLocal(ValT, SlotA);
    LocalSet(RepLocal);
    LocalSet(ExpLocal);
    I32WrapI64();
    LocalGet(ExpLocal);
    LocalGet(RepLocal);
  }

  bool EmitMemoryAccess(uint8_t Opcode, uint64_t Offset, uint32_t AlignLog2, uint32_t NaturalAlignLog2, uint32_t MemoryIndex) {
    if (AlignLog2 > NaturalAlignLog2 || (WrapMem32Addresses && Offset > std::numeric_limits<uint32_t>::max())) {
      return false;
    }
    if (WrapMem32Addresses) {
      switch (Opcode) {
      case Wasm::I32Store:
      case Wasm::I32Store8:
      case Wasm::I32Store16:
        WrapOneValueStoreAddr(ValType::I32, ScratchI32A);
        break;
      case Wasm::I64Store:
      case Wasm::I64Store8:
      case Wasm::I64Store16:
      case Wasm::I64Store32:
        WrapOneValueStoreAddr(ValType::I64, ScratchI64A);
        break;
      case 0x38: // f32.store
        WrapOneValueStoreAddr(ValType::F32, ScratchF32);
        break;
      case 0x39: // f64.store
        WrapOneValueStoreAddr(ValType::F64, ScratchF64);
        break;
      default:
        I32WrapI64();
        break;
      }
    }
    if (__builtin_expect(MemoryIndex == 0, 1)) {
      Body.EmitOpcodeAndMemArg(Opcode, AlignLog2, Offset);
    } else {
      Body.Emit8(Opcode);
      EmitMemoryArgument(Offset, AlignLog2, MemoryIndex);
    }
    return true;
  }

  bool EmitAtomicMemoryAccess(uint8_t Subopcode, uint64_t Offset, uint32_t NaturalAlignLog2, uint32_t MemoryIndex) {
    if (WrapMem32Addresses && Offset > std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    if (WrapMem32Addresses) {
      if (Subopcode == Wasm::Atomic::I64AtomicLoad || Subopcode == Wasm::Atomic::I64AtomicLoad8U ||
          Subopcode == Wasm::Atomic::I64AtomicLoad16U || Subopcode == Wasm::Atomic::I64AtomicLoad32U ||
          Subopcode == 0x10 /* i32.atomic.load */) {
        I32WrapI64();
      } else if (Subopcode == 0x00 /* memory.atomic.notify */ || Subopcode == 0x17 /* i32.atomic.store */ ||
                 Subopcode == 0x1E /* i32.atomic.rmw.add */) {
        WrapOneValueStoreAddr(ValType::I32, ScratchI32A);
      } else if (Subopcode == 0x48 /* i32.atomic.rmw.cmpxchg */) {
        WrapTwoValueStoreAddr(ValType::I32, ScratchI32A, ScratchI32B);
      } else if (Subopcode >= 0x49 && Subopcode <= 0x4E) {
        WrapTwoValueStoreAddr(ValType::I64, ScratchI64A, ScratchI64B);
      } else {
        WrapOneValueStoreAddr(ValType::I64, ScratchI64A);
      }
    }
    Body.EmitOpcodeAndULEB128(Wasm::Atomic::Prefix, Subopcode);
    EmitMemoryArgument(Offset, NaturalAlignLog2, MemoryIndex);
    return true;
  }

  bool EmitSIMDMemoryAccess(uint8_t Subopcode, uint64_t Offset, uint32_t AlignLog2, uint32_t NaturalAlignLog2,
                            uint32_t MemoryIndex) {
    if (AlignLog2 > NaturalAlignLog2 || (WrapMem32Addresses && Offset > std::numeric_limits<uint32_t>::max())) {
      return false;
    }
    if (WrapMem32Addresses) {
      if (Subopcode == Wasm::SIMD::V128Store) {
        WrapOneValueStoreAddr(ValType::V128, ScratchV128);
      } else {
        I32WrapI64();
      }
    }
    Body.EmitOpcodeAndULEB128(Wasm::SIMD::Prefix, Subopcode);
    EmitMemoryArgument(Offset, AlignLog2, MemoryIndex);
    return true;
  }

  bool EmitSIMDMemoryLaneAccess(uint8_t Subopcode, uint64_t Offset, uint32_t AlignLog2, uint32_t NaturalAlignLog2,
                                uint8_t Lane, uint8_t LaneCount, uint32_t MemoryIndex) {
    if (AlignLog2 > NaturalAlignLog2 || Lane >= LaneCount ||
        (WrapMem32Addresses && Offset > std::numeric_limits<uint32_t>::max())) {
      return false;
    }
    if (WrapMem32Addresses) {
      WrapOneValueStoreAddr(ValType::V128, ScratchV128);
    }
    Body.EmitOpcodeAndULEB128(Wasm::SIMD::Prefix, Subopcode);
    EmitMemoryArgument(Offset, AlignLog2, MemoryIndex);
    Body.Emit8(Lane);
    return true;
  }

  void EmitMemoryArgument(uint64_t Offset, uint32_t AlignLog2, uint32_t MemoryIndex) {
    // Multi-memory sets bit 6 and inserts the memory index before the offset.
    // Keep index 0 in the legacy form so existing memory0 bodies are unchanged.
    if (__builtin_expect(MemoryIndex == 0, 1)) {
      Body.EmitMemArg(AlignLog2, Offset);
      return;
    }
    constexpr uint32_t MemoryIndexPresentFlag = 0x40;
    Body.EmitULEB128(AlignLog2 | MemoryIndexPresentFlag);
    Body.EmitULEB128(MemoryIndex);
    Body.EmitULEB128(Offset);
  }

  enum class ZeroConstKind : uint8_t {
    None,
    I32,
    I64,
  };

  struct ZExtFrame {
    uint64_t EntryMask = 0;
    uint64_t ExitMask = ~uint64_t {0};
    bool EntryReachable = true;
    bool IsLoop = false;
    bool IsIf = false;
    bool HasElse = false;
    bool HasExit = false;
  };
  void PushZExtFrame(bool IsLoop, bool IsIf) {
    ZExtFrames.push_back(ZExtFrame{ZExt32Locals, ~uint64_t {0}, ZExt32Reachable, IsLoop, IsIf, false, false});
  }
  void RecordZExtBranchExit(uint32_t Depth) {
    if (!ZExt32Reachable || Depth >= ZExtFrames.size()) {
      return;
    }
    auto& F = ZExtFrames[ZExtFrames.size() - 1 - Depth];
    if (F.IsLoop) {
      return;
    }
    F.ExitMask &= ZExt32Locals;
    F.HasExit = true;
  }
  void TryRecordFoldableZExtBitwise(uint8_t Op64) {
    if (PrevZExtWrapOffset != SIZE_MAX && LastWrapFromZExt32Offset != SIZE_MAX &&
        LastWrapFromZExt32End == Body.Size() && PrevZExtWrapEnd == CurZExtLocalGetStart) {
      FoldBitwiseWrapA = PrevZExtWrapOffset;
      FoldBitwiseWrapB = LastWrapFromZExt32Offset;
      FoldBitwiseOp64 = Op64;
      FoldBitwiseEnd = Body.Size() + 1;
      LastWrapFromZExt32Offset = SIZE_MAX;
      LastWrapFromZExt32End = SIZE_MAX;
      PrevZExtWrapOffset = SIZE_MAX;
      PrevZExtWrapEnd = SIZE_MAX;
      CurZExtLocalGetStart = SIZE_MAX;
      LastZExt32ProducerEnd = SIZE_MAX;
      LastZExtLocalGetOffset = SIZE_MAX;
      return;
    }
    ResetZExt32Peephole();
  }
  void ResetZExt32Peephole() {
    LastZExt32ProducerEnd = SIZE_MAX;
    LastZExtLocalGetOffset = SIZE_MAX;
    PrevOperandWasZExt32Local = false;
    PrevOperandZExt32End = SIZE_MAX;
    LastExtendU32Offset = SIZE_MAX;
    LastExtendU32End = SIZE_MAX;
    LastWrapFromZExt32Offset = SIZE_MAX;
    LastWrapFromZExt32End = SIZE_MAX;
    PrevZExtWrapOffset = SIZE_MAX;
    PrevZExtWrapEnd = SIZE_MAX;
    CurZExtLocalGetStart = SIZE_MAX;
    FoldBitwiseWrapA = SIZE_MAX;
    FoldBitwiseWrapB = SIZE_MAX;
    FoldBitwiseEnd = SIZE_MAX;
    LastI64ConstOff = SIZE_MAX;
    LastI64ConstEnd = SIZE_MAX;
    LastI32ConstEnd = SIZE_MAX;
    LastI32ConstWrapOff = SIZE_MAX;
    FoldShrUEnd = SIZE_MAX;
    FoldShrUWrapOff = SIZE_MAX;
  }
  void ResetDeadTeeTracker() {
    LastDeadTeeOffset = SIZE_MAX;
    LastDeadTeeEnd = 0;
    LastDeadTeeLocal = UINT32_MAX;
    LastTeeFromLocal = UINT32_MAX;
    LastTeePrevGetOff = SIZE_MAX;
  }
  static constexpr size_t SignedLeb64Len(int64_t V) noexcept {
    size_t N = 0;
    while (true) {
      const uint8_t B = static_cast<uint8_t>(V & 0x7f);
      V >>= 7;
      ++N;
      if ((V == 0 && (B & 0x40) == 0) || (V == -1 && (B & 0x40) != 0)) {
        return N;
      }
    }
  }
  static constexpr size_t UnsignedLeb32Len(uint32_t V) noexcept {
    size_t N = 1;
    while (V >= 0x80u) {
      V >>= 7;
      ++N;
    }
    return N;
  }
  void RecordConstI64CacheLocal(uint32_t Local, uint64_t Val, uint32_t Depth) noexcept {
    // Only cache multi-byte constants where `local.get` can actually save bytes.
    if (SignedLeb64Len(static_cast<int64_t>(Val)) <= UnsignedLeb32Len(Local)) {
      InvalidateConstI64CacheLocal(Local);
      return;
    }
    for (size_t I = 0; I < ConstI64CacheCount; ++I) {
      if (ConstI64Cache[I].Local == Local) {
        ConstI64Cache[I].Val = Val;
        ConstI64Cache[I].Depth = Depth;
        return;
      }
    }
    if (ConstI64CacheCount < kConstI64CacheSize) {
      ConstI64Cache[ConstI64CacheCount++] = ConstI64CacheEntry {Local, Val, Depth};
    } else {
      for (size_t I = 1; I < kConstI64CacheSize; ++I) {
        ConstI64Cache[I - 1] = ConstI64Cache[I];
      }
      ConstI64Cache[kConstI64CacheSize - 1] = ConstI64CacheEntry {Local, Val, Depth};
    }
  }
  void InvalidateConstI64CacheLocal(uint32_t Local) noexcept {
    size_t Out = 0;
    for (size_t I = 0; I < ConstI64CacheCount; ++I) {
      if (ConstI64Cache[I].Local != Local) {
        ConstI64Cache[Out++] = ConstI64Cache[I];
      }
    }
    ConstI64CacheCount = Out;
  }
  void PruneConstI64CacheDepth(uint32_t MaxDepth) noexcept {
    size_t Out = 0;
    for (size_t I = 0; I < ConstI64CacheCount; ++I) {
      if (ConstI64Cache[I].Depth <= MaxDepth) {
        ConstI64Cache[Out++] = ConstI64Cache[I];
      }
    }
    ConstI64CacheCount = Out;
  }
  uint32_t FindShorterConstI64CacheLocal(int64_t V) const noexcept {
    const uint64_t UV = static_cast<uint64_t>(V);
    const size_t ConstLen = SignedLeb64Len(V);
    for (size_t I = ConstI64CacheCount; I > 0; --I) {
      const auto& E = ConstI64Cache[I - 1];
      if (E.Depth <= ControlDepth && E.Val == UV && ConstLen > UnsignedLeb32Len(E.Local)) {
        return E.Local;
      }
    }
    return UINT32_MAX;
  }
  void InvalidateCachedI32Touching(uint32_t Local) noexcept {
    if (CachedI32Param != UINT32_MAX && (Local == CachedI32Param || Local == CachedI32Local)) {
      CachedI32Param = UINT32_MAX;
      CachedI32Local = UINT32_MAX;
      CachedI32InitSetOff = SIZE_MAX;
      CachedI32InitSetEnd = SIZE_MAX;
    }
  }
  void InvalidateLocalStateOnRetract(uint32_t Local) noexcept {
    if (Local < MaxTrackedAliasLocal) {
      ZExt32Locals &= ~(uint64_t {1} << Local);
    }
    if (LastConstI64Local == Local) {
      LastConstI64Local = UINT32_MAX;
      LastConstI64LocalVal = 0;
      LastConstI64LocalDepth = UINT32_MAX;
    }
    InvalidateConstI64CacheLocal(Local);
    InvalidateWrap32AliasesTouching(Local);
    InvalidateCachedI32Touching(Local);
  }
  void ResetConstI64Local() noexcept {
    LastConstI64Local = UINT32_MAX;
    LastConstI64LocalVal = 0;
    LastConstI64LocalDepth = UINT32_MAX;
    ConstI64CacheCount = 0;
    ClearAllWrap32Aliases();
  }
  void TryElideDeadLocalTeeBeforeSet(uint32_t TargetIndex) {
    if (LastDeadTeeOffset == SIZE_MAX || LastDeadTeeLocal != TargetIndex ||
        LastDeadTeeEnd > Body.Size() || (Body.Size() - LastDeadTeeEnd) > 24 ||
        (!BranchHints.empty() && BranchHints.back().Offset >= LastDeadTeeOffset)) {
      ResetDeadTeeTracker();
      return;
    }
    const uint8_t* Data = Body.Ptr();
    const size_t End = Body.Size();
    if (Data[LastDeadTeeOffset] != Wasm::LocalTee) {
      ResetDeadTeeTracker();
      return;
    }
    // Verify pure slice [LastDeadTeeEnd..End) never reads/writes TargetIndex or causes side effects/control flow.
    const uint32_t MappedTarget = LocalIndex(TargetIndex);
    size_t Pos = LastDeadTeeEnd;
    while (Pos < End) {
      const uint8_t Op = Data[Pos++];
      if (Op == Wasm::LocalGet) {
        uint64_t Idx = 0;
        unsigned Shift = 0;
        bool Ok = false;
        while (Pos < End && Shift < 64) {
          const uint8_t B = Data[Pos++];
          Idx |= static_cast<uint64_t>(B & 0x7Fu) << Shift;
          Shift += 7;
          if ((B & 0x80u) == 0u) {
            Ok = true;
            break;
          }
        }
        if (!Ok || Idx == MappedTarget) {
          ResetDeadTeeTracker();
          return;
        }
      } else if (Op == Wasm::I32Const || Op == Wasm::I64Const) {
        bool Ok = false;
        unsigned N = 0;
        while (Pos < End && N < 10) {
          const uint8_t B = Data[Pos++];
          ++N;
          if ((B & 0x80u) == 0u) {
            Ok = true;
            break;
          }
        }
        if (!Ok) {
          ResetDeadTeeTracker();
          return;
        }
      } else if ((Op >= 0x6Au && Op <= 0x8Au) || Op == Wasm::I32WrapI64 ||
                 Op == Wasm::I64ExtendI32S || Op == Wasm::I64ExtendI32U) {
        // Pure i32/i64 arithmetic, bitwise, shift, rotate, wrap, extend.
      } else {
        ResetDeadTeeTracker();
        return;
      }
    }
    const size_t TailLen = End - LastDeadTeeEnd;
    uint8_t Saved[24];
    if (TailLen > 0) {
      std::memcpy(Saved, Data + LastDeadTeeEnd, TailLen);
    }
    const size_t CutOff = LastDeadTeeOffset;
    Body.Truncate(CutOff);
    if (TailLen > 0) {
      Body.Append(Saved, TailLen);
    }
    ResetZExt32Peephole();
    ResetDeadTeeTracker();
  }
  void ResetPeepholeTrackers() {
    LastPureLocalGetEnd = SIZE_MAX;
    LastSimpleValOff = SIZE_MAX;
    LastSimpleValEnd = SIZE_MAX;
    PrevSimpleValLocalGetOff = SIZE_MAX;
    LastSimpleValPrevWasLocalGet = false;
    LastLocalSetOffset = SIZE_MAX;
    CachedI32InitSetOff = SIZE_MAX;
    CachedI32InitSetEnd = SIZE_MAX;
    ConsumeDeadLocal = UINT32_MAX;
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    ResetDeadTeeTracker();
    ResetZExt32Peephole();
  }

  void InvalidateAliasesTouching(uint32_t WrittenLocal) {
    InvalidateWrap32AliasesTouching(WrittenLocal);
    if (ActiveReadAliasMask == 0) {
      return;
    }
    if (WrittenLocal < MaxTrackedAliasLocal) {
      ClearLocalReadAlias(WrittenLocal);
    }
    uint64_t Mask = ActiveReadAliasMask;
    while (Mask != 0) {
      const uint32_t Bit = static_cast<uint32_t>(std::countr_zero(Mask));
      Mask &= Mask - 1;
      if (LocalReadAlias[Bit] == WrittenLocal) {
        ClearLocalReadAlias(Bit);
      }
    }
  }

  bool TryFoldZeroConst(ZeroConstKind ExpectedKind) {
    if (LastZeroConstKind == ExpectedKind && LastZeroConstOffset != SIZE_MAX &&
        Body.Size() == LastZeroConstEnd) {
      Body.Truncate(LastZeroConstOffset);
      ResetPeepholeTrackers();
      return true;
    }
    ResetPeepholeTrackers();
    return false;
  }

  void EmitBinaryOrElideZero(ZeroConstKind ExpectedKind, uint8_t Opcode) {
    if (TryFoldZeroConst(ExpectedKind)) {
      return;
    }
    Body.Emit8(Opcode);
  }

  struct LocalMapping {
    ValType Type;
    uint32_t Index;
  };
  fextl::vector<LocalMapping> LocalMap;
  fextl::vector<ValType> CachedLocals;
  fextl::vector<uint32_t> UsedLocalSlots;
  bool LocalMapMatchesCache = false;
  fextl::vector<ValType> UsedTypes;
  fextl::vector<BranchHint> BranchHints;
  CodeBuffer Body;
  uint32_t NumParams = 0;
  bool IsFirstUseLayout = false;
  uint32_t ControlDepth = 0;
  size_t LastLocalSetOffset = SIZE_MAX;
  size_t LastLocalSetEnd = 0;
  uint32_t LastLocalSetIndex = 0;
  ZeroConstKind LastZeroConstKind = ZeroConstKind::None;
  size_t LastZeroConstOffset = SIZE_MAX;
  size_t LastZeroConstEnd = 0;
  uint32_t PeekLocalPhys(uint32_t Logical) const noexcept {
    if (Logical < NumParams || Logical - NumParams >= LocalMap.size()) {
      return Logical;
    }
    return LocalMap[Logical - NumParams].Index;
  }
  bool TryDecodeTrailingLocalGet(size_t GetOff, uint32_t& OutPhys) const noexcept {
    if (GetOff == SIZE_MAX || GetOff >= Body.Size()) return false;
    const uint8_t* Data = Body.Ptr();
    if (Data[GetOff] != Wasm::LocalGet) return false;
    uint64_t Val = 0;
    uint32_t Shift = 0;
    size_t Pos = GetOff + 1;
    while (Pos < Body.Size() && Shift < 35) {
      const uint8_t B = Data[Pos++];
      Val |= static_cast<uint64_t>(B & 0x7fu) << Shift;
      if ((B & 0x80u) == 0) {
        if (Pos != Body.Size()) return false;
        OutPhys = static_cast<uint32_t>(Val);
        return true;
      }
      Shift += 7;
    }
    return false;
  }
  bool IsWrap32DstPhys(uint32_t Phys) const noexcept {
    if (CachedI32Local != UINT32_MAX && PeekLocalPhys(CachedI32Local) == Phys) return true;
    for (const auto& E : Wrap32Aliases) {
      if (E.DstLogical != UINT32_MAX && PeekLocalPhys(E.DstLogical) == Phys) return true;
    }
    return false;
  }
  void ClearAllWrap32Aliases() noexcept {
    for (auto& E : Wrap32Aliases) E.Valid = false;
  }
  void PruneWrap32AliasesAboveDepth(uint32_t MaxDepth) noexcept {
    for (auto& E : Wrap32Aliases) {
      if (E.Valid && E.Depth > MaxDepth) {
        E.Valid = false;
      }
    }
  }
  void InvalidateWrap32AliasesTouching(uint32_t WrittenLocal) noexcept {
    const uint32_t WPhys = PeekLocalPhys(WrittenLocal);
    for (auto& E : Wrap32Aliases) {
      if (!E.Valid) continue;
      if (E.SrcPhys == WPhys || (E.DstLogical != UINT32_MAX && E.DstLogical == WrittenLocal)) {
        E.Valid = false;
      }
    }
  }
  static constexpr size_t MaxWrap32AliasSlots = 4;
  struct Wrap32AliasEntry {
    uint32_t SrcPhys = UINT32_MAX;
    uint32_t DstLogical = UINT32_MAX;
    uint32_t Depth = 0;
    bool Valid = false;
  };
  std::array<Wrap32AliasEntry, MaxWrap32AliasSlots> Wrap32Aliases {};
  uint32_t Wrap32AliasNext = 0;
  static constexpr uint32_t MaxTrackedAliasLocal = 64;
  std::array<uint32_t, MaxTrackedAliasLocal> LocalReadAlias {};
  uint64_t ActiveReadAliasMask = 0;
  uint32_t ConsumeDeadLocal = UINT32_MAX;
  uint64_t ZExt32Locals = 0;
  bool ZExt32Reachable = true;
  fextl::vector<ZExtFrame> ZExtFrames;
  size_t LastZExt32ProducerEnd = SIZE_MAX;
  size_t LastZExtLocalGetOffset = SIZE_MAX;
  bool PrevOperandWasZExt32Local = false;
  size_t PrevOperandZExt32End = SIZE_MAX;
  size_t LastExtendU32Offset = SIZE_MAX;
  size_t LastExtendU32End = SIZE_MAX;
  size_t LastWrapFromZExt32Offset = SIZE_MAX;
  size_t LastWrapFromZExt32End = SIZE_MAX;
  size_t PrevZExtWrapOffset = SIZE_MAX;
  size_t PrevZExtWrapEnd = SIZE_MAX;
  size_t CurZExtLocalGetStart = SIZE_MAX;
  size_t FoldBitwiseWrapA = SIZE_MAX;
  size_t FoldBitwiseWrapB = SIZE_MAX;
  size_t FoldBitwiseEnd = SIZE_MAX;
  uint8_t FoldBitwiseOp64 = 0;
  uint64_t LastI64ConstVal = 0;
  size_t LastI64ConstEnd = SIZE_MAX;
  size_t LastPureLocalGetEnd = SIZE_MAX;
  size_t LastSimpleValOff = SIZE_MAX;
  size_t LastSimpleValEnd = SIZE_MAX;
  bool LastSimpleValPrevWasLocalGet = false;
  uint32_t LastI32ConstVal = 0;
  size_t LastI32ConstOff = SIZE_MAX;
  size_t LastI32ConstEnd = SIZE_MAX;
  size_t LastI32ConstWrapOff = SIZE_MAX;
  size_t FoldShrUWrapOff = SIZE_MAX;
  size_t FoldShrUEnd = SIZE_MAX;
  uint32_t FoldShrUShift = 0;
  size_t LastDeadTeeOffset = SIZE_MAX;
  size_t LastDeadTeeEnd = 0;
  uint32_t LastDeadTeeLocal = UINT32_MAX;
  bool WrapMem32Addresses = false;
  uint8_t CallIndexBytes = 1;
  bool WrapTable32Indices = false;
  uint32_t ScratchI32A = UINT32_MAX;
  uint32_t ScratchI32B = UINT32_MAX;
  uint32_t ScratchI64A = UINT32_MAX;
  uint32_t ScratchI64B = UINT32_MAX;
  uint32_t ScratchF32 = UINT32_MAX;
  uint32_t ScratchF64 = UINT32_MAX;
  uint32_t ScratchV128 = UINT32_MAX;
  size_t PrevSimpleValLocalGetOff = SIZE_MAX;
  uint32_t CachedI32Param = UINT32_MAX;
  uint32_t CachedI32Local = UINT32_MAX;
  size_t CachedI32InitSetOff = SIZE_MAX;
  size_t CachedI32InitSetEnd = SIZE_MAX;
  size_t LastI64ConstOff = SIZE_MAX;
  uint32_t LastTeeFromLocal = UINT32_MAX;
  size_t LastTeePrevGetOff = SIZE_MAX;
  uint32_t LastConstI64Local = UINT32_MAX;
  uint64_t LastConstI64LocalVal = 0;
  uint32_t LastConstI64LocalDepth = UINT32_MAX;
  struct ConstI64CacheEntry {
    uint32_t Local;
    uint64_t Val;
    uint32_t Depth;
  };
  static constexpr size_t kConstI64CacheSize = 4u;
  ConstI64CacheEntry ConstI64Cache[kConstI64CacheSize] {};
  size_t ConstI64CacheCount = 0;
};

/**
 * @brief Standard `dylink.0` memory/table reservation metadata.
 *
 * The current loader's `dylink.0` ABI stores sizes and alignment exponents as
 * varuint32. Sizes are bytes for memory and elements for tables; each alignment
 * exponent is interpreted as `1 << exponent`. Zero means byte/entry alignment
 * 1, including for a zero-sized reservation.
 */
struct DylinkInfo {
  uint64_t MemorySize = 0;
  uint64_t MemoryAlignmentLog2 = 0;
  uint64_t TableSize = 0;
  uint64_t TableAlignmentLog2 = 0;
};

/**
 * @brief Builds a full module around bare function bodies.
 * Section order follows the spec: type, import, func, table, memory, global,
 * export, code. Function indices: imports first, then defined functions in
 * insertion order.
 */
class ModuleBuilder {
public:
  explicit ModuleBuilder(ModuleConfig NewConfig = ModuleConfig {})
    : Config {NewConfig} {
    // Pre-reserve typical single-block snapshot capacities to avoid per-block realloc churn.
    // CodeBodies is grown lazily only by the copying SetCodeBody() path.
    Types.reserve(8);
    FunctionTypeIndices.reserve(8);
    FunctionImports.reserve(8);
    Exports.reserve(2);
    CodeBodyViews.reserve(8);
    HasCodeBody.reserve(8);
    BranchHintsByDefined.reserve(8);
  }

  uint32_t NumFunctions() const {
    return NumImportedFunctions + static_cast<uint32_t>(FunctionTypeIndices.size());
  }

  uint32_t FunctionImportCount() const {
    return NumImportedFunctions;
  }

  uint32_t GetOrAddType(const FunctionType& Type) {
    for (size_t i = 0; i < Types.size(); ++i) {
      if (Types[i] == Type) {
        return static_cast<uint32_t>(i);
      }
    }
    Types.push_back(Type);
    return static_cast<uint32_t>(Types.size() - 1);
  }

  uint32_t AddFunction(uint32_t TypeIndex) {
    FunctionTypeIndices.push_back(TypeIndex);
    CodeBodyViews.emplace_back();
    HasCodeBody.push_back(0);
    BranchHintsByDefined.emplace_back();
    return NumImportedFunctions + static_cast<uint32_t>(FunctionTypeIndices.size()) - 1;
  }

  /**
   * @brief Imports a typed function before any function has been defined.
   * The returned value is the function's absolute index in the module.
   * Failure leaves all builder state unchanged.
   */
  std::optional<uint32_t> TryImportFunction(const char* EnvModule, const char* Field, uint32_t TypeIndex) {
    if (!FunctionTypeIndices.empty() || TypeIndex >= Types.size() || NumImportedFunctions == std::numeric_limits<uint32_t>::max()) {
      return std::nullopt;
    }

    WasmName ModuleName {EnvModule};
    WasmName FieldName {Field};
    if (!ModuleName.IsValid() || !FieldName.IsValid()) {
      return std::nullopt;
    }

    uint32_t FunctionIndex = NumImportedFunctions;
    FunctionImports.push_back(FunctionImport {ModuleName, FieldName, TypeIndex});
    ++NumImportedFunctions;
    return FunctionIndex;
  }

  void DefineMemory(uint64_t MinPages, uint64_t MaxPages = 0) {
    (void)TryDefineMemory(MinPages, MaxPages);
  }

  bool TryDefineMemory(uint64_t MinPages, uint64_t MaxPages = 0) {
    const uint64_t MaxAllowedPages =
      Config.MemoryWidth == MemoryAddressWidth::I64 ? (uint64_t {1} << 48) : 65536u;
    if (MemoryImported || (MaxPages != 0 && MinPages > MaxPages) || MinPages > MaxAllowedPages ||
        MaxPages > MaxAllowedPages) {
      return false;
    }
    MemoryDefined = true;
    MemoryMin = MinPages;
    MemoryMax = MaxPages;
    return true;
  }

  uint32_t DefineTable(uint64_t MinSize) {
    (void)TryDefineTable(MinSize);
    return 0; // The legacy builder has a single table at index 0.
  }

  bool TryDefineTable(uint64_t MinSize) {
    if (TableImported || TableDefined || !TableSizeFits(MinSize)) {
      return false;
    }
    TableDefined = true;
    TableMin = MinSize;
    TableHasMax = false;
    return true;
  }

  bool DefineTable(uint64_t MinSize, uint64_t MaxSize) {
    if (TableImported || TableDefined || MinSize > MaxSize || !TableSizeFits(MinSize) || !TableSizeFits(MaxSize)) {
      return false;
    }
    TableDefined = true;
    TableMin = MinSize;
    TableMax = MaxSize;
    TableHasMax = true;
    return true;
  }

  /**
   * @brief Imports the LinkTable (index 0) instead of defining one.
   * Generated block modules import the runtime's LinkTable so their
   * ReturnCallIndirect exits reach blocks of other generations. Imported
   * tables occupy table index space before any defined table.
   */
  bool ImportTable(const char* EnvModule, const char* Field, uint64_t MinSize) {
    return TryImportTable(EnvModule, Field, MinSize);
  }

  bool TryImportTable(const char* EnvModule, const char* Field, uint64_t MinSize) {
    if (TableImported || TableDefined || !TableSizeFits(MinSize)) {
      return false;
    }
    WasmName ModuleName {EnvModule};
    WasmName FieldName {Field};
    if (!ModuleName.IsValid() || !FieldName.IsValid()) {
      return false;
    }
    TableImported = true;
    TableImportModule = ModuleName;
    TableImportField = FieldName;
    TableMin = MinSize;
    TableHasMax = false;
    return true;
  }

  bool ImportTable(const char* EnvModule, const char* Field, uint64_t MinSize, uint64_t MaxSize) {
    if (TableImported || TableDefined || MinSize > MaxSize || !TableSizeFits(MinSize) || !TableSizeFits(MaxSize)) {
      return false;
    }
    WasmName ModuleName {EnvModule};
    WasmName FieldName {Field};
    if (!ModuleName.IsValid() || !FieldName.IsValid()) {
      return false;
    }
    TableImported = true;
    TableImportModule = ModuleName;
    TableImportField = FieldName;
    TableMin = MinSize;
    TableMax = MaxSize;
    TableHasMax = true;
    return true;
  }

  /**
   * @brief Imports the host-owned shared memory64 used by the module.
   * Shared memories require a maximum; this method always emits one. It is
   * mutually exclusive with DefineMemory so the module cannot accidentally
   * contain both an imported and a private memory.
   */
  bool ImportSharedMemory64(const char* EnvModule, const char* Field, uint64_t MinPages, uint64_t MaxPages) {
    constexpr uint64_t MaxMemory64Pages = uint64_t {1} << 48;
    if (MemoryDefined || MemoryImported || MinPages > MaxPages || MinPages > MaxMemory64Pages || MaxPages > MaxMemory64Pages) {
      return false;
    }
    WasmName ModuleName {EnvModule};
    WasmName FieldName {Field};
    if (!ModuleName.IsValid() || !FieldName.IsValid()) {
      return false;
    }
    MemoryImported = true;
    MemoryIs32Bit = false;
    MemoryImportModule = ModuleName;
    MemoryImportField = FieldName;
    MemoryMin = MinPages;
    MemoryMax = MaxPages;
    return true;
  }

  /**
   * @brief Imports a host-owned shared memory32 (limits flag 0x03: shared + maximum).
   * Required for adaptive targeting of memory32/table32 kernels (e.g. vmlinux32.wasm).
   */
  bool ImportSharedMemory32(const char* EnvModule, const char* Field, uint32_t MinPages, uint32_t MaxPages) {
    constexpr uint32_t MaxMemory32Pages = 65536u;
    if (MemoryDefined || MemoryImported || MinPages > MaxPages || MinPages > MaxMemory32Pages || MaxPages > MaxMemory32Pages) {
      return false;
    }
    WasmName ModuleName {EnvModule};
    WasmName FieldName {Field};
    if (!ModuleName.IsValid() || !FieldName.IsValid()) {
      return false;
    }
    MemoryImported = true;
    MemoryIs32Bit = true;
    MemoryImportModule = ModuleName;
    MemoryImportField = FieldName;
    MemoryMin = MinPages;
    MemoryMax = MaxPages;
    return true;
  }

  /**
   * @brief Imports a second host-owned shared memory64 at memory index 1.
   * This is only valid after ImportSharedMemory64 has imported memory index 0;
   * defined memories and duplicate second-memory imports are rejected.
   */
  bool ImportSecondSharedMemory64(const char* EnvModule, const char* Field, uint64_t MinPages, uint64_t MaxPages) {
    constexpr uint64_t MaxMemory64Pages = uint64_t {1} << 48;
    if (MemoryDefined || !MemoryImported || MemoryIs32Bit || SecondMemoryImported || MinPages > MaxPages ||
        MinPages > MaxMemory64Pages || MaxPages > MaxMemory64Pages) {
      return false;
    }
    WasmName ModuleName {EnvModule};
    WasmName FieldName {Field};
    if (!ModuleName.IsValid() || !FieldName.IsValid()) {
      return false;
    }
    SecondMemoryImported = true;
    SecondMemoryImportModule = ModuleName;
    SecondMemoryImportField = FieldName;
    SecondMemoryMin = MinPages;
    SecondMemoryMax = MaxPages;
    return true;
  }

  /**
   * @brief Adds the standard `dylink.0` memory/table info subsection.
   * Values outside the ABI's varuint32 fields or target address widths are
   * rejected instead of truncating. Alignment fields are log2 exponents as
   * consumed by the loader (`1 << exponent`).
   */
  bool SetDylinkInfo(const DylinkInfo& Info) {
    constexpr uint64_t U32Max = std::numeric_limits<uint32_t>::max();
    uint64_t MemoryAddressBits = Config.MemoryWidth == MemoryAddressWidth::I64 ? 64 : 32;
    uint64_t TableAddressBits = Config.TableWidth == TableIndexWidth::I64 ? 64 : 32;
    if (Info.MemorySize > U32Max || Info.MemoryAlignmentLog2 >= MemoryAddressBits || Info.TableSize > U32Max ||
        Info.TableAlignmentLog2 >= TableAddressBits) {
      return false;
    }
    Dylink = Info;
    HasDylinkInfo = true;
    return true;
  }

  /**
   * @brief Marks a module as using the versioned tail-dispatch ABI.
   * Disabled by default; the marker is a custom section whose payload is the
   * single version byte 1.
   */
  void SetTailDispatchV1(bool Enable = true) {
    HasTailDispatchV1 = Enable;
  }

  bool ExportFunction(uint32_t FuncIndex, const WasmName& Name) {
    if (!Name.IsValid() || FuncIndex >= NumFunctions()) {
      return false;
    }
    Exports.emplace_back(Name, FuncIndex);
    return true;
  }

  /**
   * @brief Inserts a bare body for a previously AddFunction'ed index.
   * The bytes are COPIED at insertion: producers typically hand out bodies
   * referencing their own FunctionEmitter storage, which may not outlive the
   * call. Bodies are size-prefixed at Finalize; the index is absolute.
   */
  bool SetCodeBody(uint32_t FuncIndex, WasmFunctionBody BodyBytes) {
    if (FuncIndex < NumImportedFunctions || FuncIndex >= NumFunctions()) {
      return false;
    }
    if (BodyBytes.Size != 0 && BodyBytes.Data == nullptr) {
      return false;
    }
    const uint32_t DefinedIdx = FuncIndex - NumImportedFunctions;
    if (CodeBodies.size() <= DefinedIdx) {
      CodeBodies.resize(DefinedIdx + 1);
    }
    CodeBuffer& Slot = CodeBodies[DefinedIdx];
    Slot.Clear();
    Slot.Append(BodyBytes.Data, BodyBytes.Size);
    HasCodeBody[DefinedIdx] = 1;
    return true;
  }

  /**
   * @brief Inserts a non-owning bare body view for a previously AddFunction'ed index.
   * Caller guarantees BodyBytes.Data outlives Finalize()/FinalizeWithGlobals().
   * Eliminates per-function CodeBuffer heap allocation and memcpy in ModuleBuilder.
   */
  bool SetCodeBodyRef(uint32_t FuncIndex, WasmFunctionBody BodyBytes) {
    if (FuncIndex < NumImportedFunctions || FuncIndex >= NumFunctions()) {
      return false;
    }
    if (BodyBytes.Size != 0 && BodyBytes.Data == nullptr) {
      return false;
    }
    const uint32_t DefinedIdx = FuncIndex - NumImportedFunctions;
    CodeBodyViews[DefinedIdx] = BodyBytes;
    HasCodeBody[DefinedIdx] = 2;
    return true;
  }

  bool SetBranchHints(uint32_t FuncIndex, std::span<const BranchHint> Hints) {
    if (FuncIndex < NumImportedFunctions || FuncIndex >= NumFunctions()) {
      return false;
    }
    const uint32_t DefinedIdx = FuncIndex - NumImportedFunctions;
    if (Hints.empty()) {
      if (!BranchHintsByDefined[DefinedIdx].empty()) {
        BranchHintsByDefined[DefinedIdx].clear();
        --NonEmptyBranchHintCount;
      }
      return true;
    }
    for (size_t I = 0; I < Hints.size(); ++I) {
      if (Hints[I].Value > 1 || (I > 0 && Hints[I].Offset <= Hints[I - 1].Offset)) {
        return false;
      }
    }
    if (BranchHintsByDefined[DefinedIdx].empty()) {
      ++NonEmptyBranchHintCount;
    }
    BranchHintsByDefined[DefinedIdx].assign(Hints.begin(), Hints.end());
    return true;
  }

  struct GlobalDef {
    ValType Type;
    uint64_t InitValue;
  };

  fextl::vector<uint8_t> Finalize() {
    return FinalizeWithGlobals({});
  }

  std::span<const uint8_t> FinalizeWithGlobalsView(std::span<const GlobalDef> ExtraGlobals) {
    thread_local CodeBuffer FinalizeOut;
    if (FinalizeOut.Capacity() > 262144u) {
      CodeBuffer Fresh;
      FinalizeOut = std::move(Fresh);
    }
    FinalizeOut.Clear();
    FinalizeWithGlobalsInto(ExtraGlobals, FinalizeOut);
    return {FinalizeOut.Ptr(), FinalizeOut.Size()};
  }

  fextl::vector<uint8_t> FinalizeWithGlobals(std::span<const GlobalDef> ExtraGlobals) {
    CodeBuffer Out;
    FinalizeWithGlobalsInto(ExtraGlobals, Out);
    return Out.TakeData();
  }

private:
  void FinalizeWithGlobalsInto(std::span<const GlobalDef> ExtraGlobals, CodeBuffer& Out) {
    size_t CodeSecSize = 0;
    size_t FunctionSecSize = 0;
    if (!FunctionTypeIndices.empty()) {
      CodeSecSize = CodeBuffer::ULEB128Size(FunctionTypeIndices.size());
      FunctionSecSize = CodeBuffer::ULEB128Size(FunctionTypeIndices.size());
      for (uint32_t i = 0; i < FunctionTypeIndices.size(); ++i) {
        FunctionSecSize += CodeBuffer::ULEB128Size(FunctionTypeIndices[i]);
        const size_t EntrySize = HasCodeBody[i] == 2 ? CodeBodyViews[i].Size
                               : HasCodeBody[i] == 1 ? CodeBodies[i].Size() : 3;
        CodeSecSize += CodeBuffer::ULEB128Size(EntrySize) + EntrySize;
      }
    }

    // Include both function and code payloads: many small or empty functions
    // can make the function section large even when CodeSecSize is modest.
    Out.Reserve(512 + CodeSecSize + FunctionSecSize +
                static_cast<size_t>(NonEmptyBranchHintCount) * 64);
    // Magic + version.
    Out.Emit32(0x6D736100);
    Out.Emit32(1);

    thread_local CodeBuffer Sec;
    if (Sec.Capacity() > 65536u) {
      CodeBuffer Fresh;
      Sec = std::move(Fresh);
    }
    Sec.Clear();
    if (Sec.Capacity() < 256u) {
      Sec.Reserve(256);
    }

    // The standardized dynamic-linking marker is required to be the first
    // section, so emit it before the ordinary type/import/... sections.
    if (HasDylinkInfo) {
      auto EmitULEB = [](uint8_t* Dst, size_t& Pos, uint64_t V) noexcept {
        do {
          uint8_t B = static_cast<uint8_t>(V & 0x7Fu);
          V >>= 7;
          if (V != 0) B |= 0x80u;
          Dst[Pos++] = B;
        } while (V != 0);
      };
      uint8_t PayloadBuf[40];
      size_t PayloadLen = 0;
      EmitULEB(PayloadBuf, PayloadLen, Dylink.MemorySize);
      EmitULEB(PayloadBuf, PayloadLen, Dylink.MemoryAlignmentLog2);
      EmitULEB(PayloadBuf, PayloadLen, Dylink.TableSize);
      EmitULEB(PayloadBuf, PayloadLen, Dylink.TableAlignmentLog2);

      Sec.Clear();
      static constexpr char DylinkSectionName[] = "dylink.0";
      Sec.EmitULEB128(sizeof(DylinkSectionName) - 1);
      Sec.Append(DylinkSectionName, sizeof(DylinkSectionName) - 1);
      Sec.Emit8(1); // WASM_DYLINK_MEM_INFO
      Sec.EmitULEB128(PayloadLen);
      Sec.Append(PayloadBuf, PayloadLen);
      Out.Emit8(0); // custom section
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    if (HasTailDispatchV1) {
      Sec.Clear();
      static constexpr char TailDispatchSectionName[] = "linux.dylink.tail.v1";
      Sec.EmitULEB128(sizeof(TailDispatchSectionName) - 1);
      Sec.Append(TailDispatchSectionName, sizeof(TailDispatchSectionName) - 1);
      Sec.Emit8(1); // Tail-dispatch ABI version.
      Out.Emit8(0); // custom section
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    // Type section (1). Cache encoded bytes across compiles with identical Type pool.
    if (!Types.empty()) {
      struct CachedTypeSecEntry {
        fextl::vector<FunctionType> Key;
        fextl::vector<uint8_t> Encoded;
      };
      thread_local fextl::vector<CachedTypeSecEntry> TypeSecCache;
      const fextl::vector<uint8_t>* Hit = nullptr;
      for (const auto& E : TypeSecCache) {
        if (E.Key == Types) {
          Hit = &E.Encoded;
          break;
        }
      }
      if (Hit != nullptr) {
        Out.Append(Hit->data(), Hit->size());
      } else {
        Sec.Clear();
        Sec.EmitULEB128(Types.size());
        for (const auto& Type : Types) {
          Sec.Emit8(0x60);
          Sec.EmitULEB128(Type.Params.size());
          for (auto P : Type.Params) {
            Sec.Emit8(static_cast<uint8_t>(P));
          }
          Sec.EmitULEB128(Type.Results.size());
          for (auto R : Type.Results) {
            Sec.Emit8(static_cast<uint8_t>(R));
          }
        }
        const size_t Before = Out.Size();
        Out.Emit8(1);
        Out.EmitULEB128(Sec.Size());
        Out.Append(Sec);
        if (Types.size() <= 16u && (Out.Size() - Before) <= 1024u) {
          if (TypeSecCache.size() >= 8u) {
            TypeSecCache.clear();
          }
          fextl::vector<uint8_t> Enc(Out.Ptr() + Before, Out.Ptr() + Out.Size());
          TypeSecCache.push_back({Types, std::move(Enc)});
        }
      }
    }

    // Import section (2). Cache encoded bytes across compiles with identical import tables.
    if (!FunctionImports.empty() || TableImported || MemoryImported || SecondMemoryImported) {
      auto SameName = [](const WasmName& A, const WasmName& B) noexcept {
        return A.Len == B.Len && (A.Len == 0 || memcmp(A.Buf, B.Buf, A.Len) == 0);
      };
      struct CachedImportSecEntry {
        fextl::vector<FunctionImport> Funcs;
        TableIndexWidth TableWidth {};
        bool TableImported {false};
        bool TableHasMax {false};
        uint64_t TableMin {0};
        uint64_t TableMax {0};
        WasmName TableMod {};
        WasmName TableField {};
        bool MemoryImported {false};
        bool MemoryIs32Bit {false};
        uint64_t MemoryMin {0};
        uint64_t MemoryMax {0};
        WasmName MemMod {};
        WasmName MemField {};
        bool SecondMemoryImported {false};
        uint64_t SecondMemoryMin {0};
        uint64_t SecondMemoryMax {0};
        WasmName SecMemMod {};
        WasmName SecMemField {};
        fextl::vector<uint8_t> Encoded {};
      };
      thread_local fextl::vector<CachedImportSecEntry> ImportSecCache;
      const fextl::vector<uint8_t>* Hit = nullptr;
      for (const auto& E : ImportSecCache) {
        if (E.Funcs.size() != FunctionImports.size() ||
            E.TableWidth != Config.TableWidth ||
            E.TableImported != TableImported ||
            E.TableHasMax != TableHasMax ||
            E.TableMin != TableMin ||
            E.TableMax != TableMax ||
            E.MemoryImported != MemoryImported ||
            E.MemoryIs32Bit != MemoryIs32Bit ||
            E.MemoryMin != MemoryMin ||
            E.MemoryMax != MemoryMax ||
            E.SecondMemoryImported != SecondMemoryImported ||
            E.SecondMemoryMin != SecondMemoryMin ||
            E.SecondMemoryMax != SecondMemoryMax) {
          continue;
        }
        if (TableImported && (!SameName(E.TableMod, TableImportModule) || !SameName(E.TableField, TableImportField))) {
          continue;
        }
        if (MemoryImported && (!SameName(E.MemMod, MemoryImportModule) || !SameName(E.MemField, MemoryImportField))) {
          continue;
        }
        if (SecondMemoryImported && (!SameName(E.SecMemMod, SecondMemoryImportModule) || !SameName(E.SecMemField, SecondMemoryImportField))) {
          continue;
        }
        bool FuncsMatch = true;
        for (size_t I = 0; I < FunctionImports.size(); ++I) {
          const auto& A = E.Funcs[I];
          const auto& B = FunctionImports[I];
          if (A.TypeIndex != B.TypeIndex || !SameName(A.Module, B.Module) || !SameName(A.Field, B.Field)) {
            FuncsMatch = false;
            break;
          }
        }
        if (FuncsMatch) {
          Hit = &E.Encoded;
          break;
        }
      }
      if (Hit != nullptr) {
        Out.Append(Hit->data(), Hit->size());
      } else {
        Sec.Clear();
        Sec.EmitULEB128(FunctionImports.size() + static_cast<uint32_t>(TableImported) + static_cast<uint32_t>(MemoryImported) +
                        static_cast<uint32_t>(SecondMemoryImported));
        for (const auto& Import : FunctionImports) {
          EmitName(Sec, Import.Module);
          EmitName(Sec, Import.Field);
          Sec.Emit8(0x00); // kind: function
          Sec.EmitULEB128(Import.TypeIndex);
        }
        if (TableImported) {
          EmitName(Sec, TableImportModule);
          EmitName(Sec, TableImportField);
          Sec.Emit8(0x01); // kind: table
          Sec.Emit8(static_cast<uint8_t>(ValType::FuncRef));
          EmitTableLimits(Sec);
        }
        if (MemoryImported) {
          EmitSharedMemoryImport(Sec, MemoryImportModule, MemoryImportField, MemoryMin, MemoryMax, MemoryIs32Bit);
        }
        if (SecondMemoryImported) {
          EmitSharedMemoryImport(Sec, SecondMemoryImportModule, SecondMemoryImportField, SecondMemoryMin, SecondMemoryMax, false);
        }
        const size_t Before = Out.Size();
        Out.Emit8(2);
        Out.EmitULEB128(Sec.Size());
        Out.Append(Sec);
        if (FunctionImports.size() <= 32u && (Out.Size() - Before) <= 2048u) {
          if (ImportSecCache.size() >= 8u) {
            ImportSecCache.clear();
          }
          CachedImportSecEntry Entry;
          Entry.Funcs = FunctionImports;
          Entry.TableWidth = Config.TableWidth;
          Entry.TableImported = TableImported;
          Entry.TableHasMax = TableHasMax;
          Entry.TableMin = TableMin;
          Entry.TableMax = TableMax;
          Entry.TableMod = TableImportModule;
          Entry.TableField = TableImportField;
          Entry.MemoryImported = MemoryImported;
          Entry.MemoryIs32Bit = MemoryIs32Bit;
          Entry.MemoryMin = MemoryMin;
          Entry.MemoryMax = MemoryMax;
          Entry.MemMod = MemoryImportModule;
          Entry.MemField = MemoryImportField;
          Entry.SecondMemoryImported = SecondMemoryImported;
          Entry.SecondMemoryMin = SecondMemoryMin;
          Entry.SecondMemoryMax = SecondMemoryMax;
          Entry.SecMemMod = SecondMemoryImportModule;
          Entry.SecMemField = SecondMemoryImportField;
          Entry.Encoded.assign(Out.Ptr() + Before, Out.Ptr() + Out.Size());
          ImportSecCache.push_back(std::move(Entry));
        }
      }
    }

    // Function section (3).
    if (!FunctionTypeIndices.empty()) {
      Sec.Clear();
      Sec.EmitULEB128(FunctionTypeIndices.size());
      for (auto T : FunctionTypeIndices) {
        Sec.EmitULEB128(T);
      }
      Out.Emit8(3);
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    // Table section (4).
    if (TableDefined) {
      Sec.Clear();
      Sec.EmitULEB128(1);
      Sec.Emit8(static_cast<uint8_t>(ValType::FuncRef));
      EmitTableLimits(Sec);
      Out.Emit8(4);
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    // Memory section (5). memory64: limits flag 0x04/0x05 (shared/plain with
    // i64 min), max flag bit 0x1. Prototype: plain, i64 min, optional max.
    if (MemoryDefined) {
      Sec.Clear();
      Sec.EmitULEB128(1);
      const uint8_t Flags =
        (Config.MemoryWidth == MemoryAddressWidth::I64 ? 0x04 : 0x00) | (MemoryMax ? 0x01 : 0x00);
      Sec.Emit8(Flags);
      Sec.EmitULEB128(MemoryMin);
      if (MemoryMax) {
        Sec.EmitULEB128(MemoryMax);
      }
      Out.Emit8(5);
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    // Global section (6).
    if (!ExtraGlobals.empty()) {
      Sec.Clear();
      Sec.EmitULEB128(ExtraGlobals.size());
      for (const auto& G : ExtraGlobals) {
        Sec.Emit8(static_cast<uint8_t>(G.Type));
        Sec.Emit8(0x01); // mut: var
        if (G.Type == ValType::I32) {
          Sec.Emit8(Wasm::I32Const);
          Sec.EmitSLEB128(static_cast<int32_t>(G.InitValue));
        } else {
          Sec.Emit8(Wasm::I64Const);
          Sec.EmitSLEB128(static_cast<int64_t>(G.InitValue));
        }
        Sec.Emit8(Wasm::End);
      }
      Out.Emit8(6);
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    // Export section (7).
    if (!Exports.empty()) {
      Sec.Clear();
      Sec.EmitULEB128(Exports.size());
      for (const auto& [Name, FuncIndex] : Exports) {
        Sec.EmitULEB128(Name.Size());
        Sec.Append(Name.Buf, Name.Size());
        Sec.Emit8(0x00); // kind: func
        Sec.EmitULEB128(FuncIndex);
      }
      Out.Emit8(7);
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    // Branch-hint custom section must precede Code section (10).
    if (NonEmptyBranchHintCount != 0 && !FunctionTypeIndices.empty()) {
      Sec.Clear();
      static constexpr char BranchHintSectionName[] = "metadata.code.branch_hint";
      Sec.EmitULEB128(sizeof(BranchHintSectionName) - 1);
      Sec.Append(BranchHintSectionName, sizeof(BranchHintSectionName) - 1);
      Sec.EmitULEB128(NonEmptyBranchHintCount);
      for (uint32_t i = 0; i < FunctionTypeIndices.size(); ++i) {
        const auto& Hints = BranchHintsByDefined[i];
        if (Hints.empty()) {
          continue;
        }
        Sec.EmitULEB128(NumImportedFunctions + i);
        Sec.EmitULEB128(Hints.size());
        for (const auto& Hint : Hints) {
          Sec.EmitULEB128(Hint.Offset);
          Sec.EmitULEB128(1);
          Sec.Emit8(Hint.Value);
        }
      }
      Out.Emit8(0);
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    // Code section (10).
    if (!FunctionTypeIndices.empty()) {
      Out.Emit8(10);
      Out.EmitULEB128(CodeSecSize);
      Out.EmitULEB128(FunctionTypeIndices.size());
      static constexpr uint8_t EmptyBody[3] = {0x00, Wasm::Unreachable, Wasm::End};
      for (uint32_t i = 0; i < FunctionTypeIndices.size(); ++i) {
        if (HasCodeBody[i] == 2) {
          Out.EmitULEB128(CodeBodyViews[i].Size);
          Out.Append(CodeBodyViews[i].Data, CodeBodyViews[i].Size);
        } else if (HasCodeBody[i] == 1) {
          Out.EmitULEB128(CodeBodies[i].Size());
          Out.Append(CodeBodies[i]);
        } else {
          Out.EmitULEB128(sizeof(EmptyBody));
          Out.Append(EmptyBody, sizeof(EmptyBody));
        }
      }
    }
  }

private:
  struct FunctionImport {
    WasmName Module;
    WasmName Field;
    uint32_t TypeIndex;
  };
  bool TableSizeFits(uint64_t Size) const {
    return Config.TableWidth == TableIndexWidth::I64 || Size <= std::numeric_limits<uint32_t>::max();
  }

  void EmitName(CodeBuffer& Sec, const WasmName& Name) const {
    Sec.EmitULEB128(Name.Size());
    Sec.Append(Name.Buf, Name.Size());
  }

  void EmitSharedMemoryImport(CodeBuffer& Sec, const WasmName& Module, const WasmName& Field, uint64_t MinPages,
                              uint64_t MaxPages, bool Is32Bit) const {
    EmitName(Sec, Module);
    EmitName(Sec, Field);
    Sec.Emit8(0x02); // kind: memory
    // limits: shared (0x02) + maximum (0x01) + optional memory64 (0x04)
    Sec.Emit8(Is32Bit ? 0x03 : 0x07);
    Sec.EmitULEB128(MinPages);
    Sec.EmitULEB128(MaxPages);
  }

  void EmitTableLimits(CodeBuffer& Sec) const {
    uint8_t Flags = Config.TableWidth == TableIndexWidth::I64 ? 0x04 : 0x00;
    if (TableHasMax) {
      Flags |= 0x01;
    }
    Sec.Emit8(Flags);
    Sec.EmitULEB128(TableMin);
    if (TableHasMax) {
      Sec.EmitULEB128(TableMax);
    }
  }

  fextl::vector<FunctionType> Types;
  fextl::vector<uint32_t> FunctionTypeIndices;
  fextl::vector<FunctionImport> FunctionImports;
  fextl::vector<std::pair<WasmName, uint32_t>> Exports;
  fextl::vector<CodeBuffer> CodeBodies;
  fextl::vector<WasmFunctionBody> CodeBodyViews;
  fextl::vector<uint8_t> HasCodeBody;
  fextl::vector<fextl::vector<BranchHint>> BranchHintsByDefined;
  uint32_t NonEmptyBranchHintCount = 0;
  ModuleConfig Config;
  uint32_t NumImportedFunctions = 0;
  bool TableDefined = false;
  bool TableImported = false;
  WasmName TableImportModule;
  WasmName TableImportField;
  uint64_t TableMin = 0;
  uint64_t TableMax = 0;
  bool TableHasMax = false;
  bool MemoryDefined = false;
  bool MemoryImported = false;
  bool MemoryIs32Bit = false;
  bool SecondMemoryImported = false;
  uint64_t MemoryMin = 0;
  uint64_t MemoryMax = 0;
  WasmName MemoryImportModule;
  WasmName MemoryImportField;
  uint64_t SecondMemoryMin = 0;
  uint64_t SecondMemoryMax = 0;
  WasmName SecondMemoryImportModule;
  WasmName SecondMemoryImportField;
  DylinkInfo Dylink {};
  bool HasDylinkInfo = false;
  bool HasTailDispatchV1 = false;
};

} // namespace CodeEmitter
