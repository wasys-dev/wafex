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

  FunctionEmitter(fextl::vector<ValType> Params, fextl::vector<ValType> Locals = {},
                  LocalLayout Layout = LocalLayout::Declared) {
    LocalReadAlias.fill(UINT32_MAX);
    NumParams = Params.size();
    Body.Reserve(Locals.size() * 2 + 2048);
    if (Layout == LocalLayout::FirstUse && !Locals.empty()) {
      // The IR allocator names the whole register file. Keep its numbering
      // outside the emitter, but allocate only referenced Wasm locals.
      LocalMap.reserve(Locals.size());
      for (const auto Type : Locals) {
        LocalMap.push_back({Type, UINT32_MAX});
      }
      Locals.clear();
      UsedTypes = std::move(Locals);
      return;
    }
    EmitLocalDeclarations(Body, Locals);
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
  }
  void SetConsumeDeadLocal(uint32_t Local) {
    ConsumeDeadLocal = Local;
  }
  void ClearConsumeDeadLocal() {
    ConsumeDeadLocal = UINT32_MAX;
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
      LastLocalSetOffset = SIZE_MAX;
      ConsumeDeadLocal = UINT32_MAX;
      return;
    }
    ConsumeDeadLocal = UINT32_MAX;
    if (LastLocalSetOffset != SIZE_MAX && Body.Size() == LastLocalSetEnd &&
        LastLocalSetIndex == Index) {
      Body.PatchByte(LastLocalSetOffset, Wasm::LocalTee);
      LastLocalSetOffset = SIZE_MAX;
      return;
    }
    LastLocalSetOffset = SIZE_MAX;
    Body.EmitOpcodeAndULEB128(Wasm::LocalGet, LocalIndex(Index));
  }
  void LocalSet(uint32_t Index) {
    InvalidateAliasesTouching(Index);
    ConsumeDeadLocal = UINT32_MAX;
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    LastLocalSetOffset = Body.Size();
    LastLocalSetIndex = Index;
    Body.EmitOpcodeAndULEB128(Wasm::LocalSet, LocalIndex(Index));
    LastLocalSetEnd = Body.Size();
  }
  void LocalTee(uint32_t Index) {
    InvalidateAliasesTouching(Index);
    ResetPeepholeTrackers();
    Body.EmitOpcodeAndULEB128(Wasm::LocalTee, LocalIndex(Index));
  }
  void I32Const(int32_t V) {
    LastLocalSetOffset = SIZE_MAX;
    if (V == 0) {
      LastZeroConstKind = ZeroConstKind::I32;
      LastZeroConstOffset = Body.Size();
      Body.Emit8(Wasm::I32Const);
      Body.EmitSLEB128(0);
      LastZeroConstEnd = Body.Size();
      return;
    }
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    Body.Emit8(Wasm::I32Const);
    Body.EmitSLEB128(V);
  }
  void F32Const(float V) {
    static_assert(sizeof(float) == sizeof(uint32_t) && std::numeric_limits<float>::is_iec559);
    Body.Emit8(Wasm::F32Const);
    const uint32_t Bits = std::bit_cast<uint32_t>(V);
    for (unsigned Shift = 0; Shift < 32; Shift += 8) {
      Body.Emit8(static_cast<uint8_t>(Bits >> Shift));
    }
  }
  void V128Const(const std::array<uint8_t, 16>& Bytes) {
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Wasm::SIMD::V128Const);
    Body.Append(Bytes.data(), Bytes.size());
  }
  void I64Const(int64_t V) {
    LastLocalSetOffset = SIZE_MAX;
    if (V == 0) {
      LastZeroConstKind = ZeroConstKind::I64;
      LastZeroConstOffset = Body.Size();
      Body.Emit8(Wasm::I64Const);
      Body.EmitSLEB128(0);
      LastZeroConstEnd = Body.Size();
      return;
    }
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
    Body.Emit8(Wasm::I64Const);
    Body.EmitSLEB128(V);
  }
  void F64Const(double V) {
    static_assert(sizeof(double) == sizeof(uint64_t) && std::numeric_limits<double>::is_iec559);
    Body.Emit8(Wasm::F64Const);
    const uint64_t Bits = std::bit_cast<uint64_t>(V);
    for (unsigned Shift = 0; Shift < 64; Shift += 8) {
      Body.Emit8(static_cast<uint8_t>(Bits >> Shift));
    }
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
  void I16x8GtS() {
    EmitSIMDOpcode(Wasm::SIMD::I16x8GtS);
  }
  void I32x4GtS() {
    EmitSIMDOpcode(Wasm::SIMD::I32x4GtS);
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
    Body.Emit8(Wasm::I32And);
  }
  void I32Or() {
    EmitBinaryOrElideZero(ZeroConstKind::I32, Wasm::I32Or);
  }
  void I32Xor() {
    EmitBinaryOrElideZero(ZeroConstKind::I32, Wasm::I32Xor);
  }
  void I32Shl() {
    EmitBinaryOrElideZero(ZeroConstKind::I32, Wasm::I32Shl);
  }
  void I32ShrU() {
    EmitBinaryOrElideZero(ZeroConstKind::I32, Wasm::I32ShrU);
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
    Body.Emit8(Wasm::I64Clz);
  }
  void I64Ctz() {
    Body.Emit8(Wasm::I64Ctz);
  }
  void I64Popcnt() {
    Body.Emit8(Wasm::I64Popcnt);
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
    Body.Emit8(Wasm::I64And);
  }
  void I64Or() {
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64Or);
  }
  void I64Xor() {
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64Xor);
  }
  void I64Shl() {
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64Shl);
  }
  void I64ShrU() {
    EmitBinaryOrElideZero(ZeroConstKind::I64, Wasm::I64ShrU);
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
    Body.Emit8(Wasm::I32WrapI64);
  }
  void I64ExtendI32S() {
    Body.Emit8(Wasm::I64ExtendI32S);
  }
  void I64ExtendI32U() {
    Body.Emit8(Wasm::I64ExtendI32U);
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
    Body.Emit8(0xFC);
    Body.EmitULEB128(0x0A);
    Body.EmitULEB128(DstMemory);
    Body.EmitULEB128(SrcMemory);
  }
  void MemoryFill(uint32_t DstMemory = 0) {
    Body.Emit8(0xFC);
    Body.EmitULEB128(0x0B);
    Body.EmitULEB128(DstMemory);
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
    return EmitMemoryAccess(Wasm::I64Load8U, Offset, AlignLog2, 0, MemoryIndex);
  }
  bool I64Load16S(uint64_t Offset, uint32_t AlignLog2 = 1, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Load16S, Offset, AlignLog2, 1, MemoryIndex);
  }
  bool I64Load16U(uint64_t Offset, uint32_t AlignLog2 = 1, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Load16U, Offset, AlignLog2, 1, MemoryIndex);
  }
  bool I64Load32S(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Load32S, Offset, AlignLog2, 2, MemoryIndex);
  }
  bool I64Load32U(uint64_t Offset, uint32_t AlignLog2 = 2, uint32_t MemoryIndex = 0) {
    return EmitMemoryAccess(Wasm::I64Load32U, Offset, AlignLog2, 2, MemoryIndex);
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
  bool I64AtomicLoad8U(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicLoad8U, Offset, 0, MemoryIndex);
  }
  bool I64AtomicLoad16U(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicLoad16U, Offset, 1, MemoryIndex);
  }
  bool I64AtomicLoad32U(uint64_t Offset, uint32_t MemoryIndex = 0) {
    return EmitAtomicMemoryAccess(Wasm::Atomic::I64AtomicLoad32U, Offset, 2, MemoryIndex);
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
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::Unreachable);
  }
  bool Block() {
    if (ControlDepth == std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    ResetPeepholeTrackers();
    ++ControlDepth;
    Body.Emit8(Wasm::Block);
    Body.Emit8(Wasm::Empty);
    return true;
  }
  bool Block(ValType Result) {
    if (ControlDepth == std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    ResetPeepholeTrackers();
    ++ControlDepth;
    Body.Emit8(Wasm::Block);
    Body.Emit8(static_cast<uint8_t>(Result));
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
    ++ControlDepth;
    Body.Emit8(Wasm::If);
    Body.Emit8(Wasm::Empty);
    return true;
  }
  bool If(BranchHintKind Hint) {
    if (ControlDepth == std::numeric_limits<uint32_t>::max()) {
      return false;
    }
    ResetPeepholeTrackers();
    BranchHints.push_back(BranchHint{static_cast<uint32_t>(Body.Size()), static_cast<uint8_t>(Hint)});
    ++ControlDepth;
    Body.Emit8(Wasm::If);
    Body.Emit8(Wasm::Empty);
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
    ResetPeepholeTrackers();
    ++ControlDepth;
    Body.Emit8(Wasm::Loop);
    Body.Emit8(Wasm::Empty);
    return true;
  }
  // Branch depths 0..ControlDepth address an open block or the implicit
  // function label. Invalid depths are rejected without emitting bytes.
  bool Br(uint32_t Depth) {
    if (Depth > ControlDepth) {
      return false;
    }
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::Br);
    Body.EmitULEB128(Depth);
    return true;
  }
  bool BrIf(uint32_t Depth) {
    if (Depth > ControlDepth) {
      return false;
    }
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::BrIf);
    Body.EmitULEB128(Depth);
    return true;
  }
  bool BrIf(uint32_t Depth, BranchHintKind Hint) {
    if (Depth > ControlDepth) {
      return false;
    }
    ResetPeepholeTrackers();
    BranchHints.push_back(BranchHint{static_cast<uint32_t>(Body.Size()), static_cast<uint8_t>(Hint)});
    Body.Emit8(Wasm::BrIf);
    Body.EmitULEB128(Depth);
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
    ResetPeepholeTrackers();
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
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::Else);
    return true;
  }
  bool End() {
    if (ControlDepth == 0) {
      return false;
    }
    ResetPeepholeTrackers();
    --ControlDepth;
    Body.Emit8(Wasm::End);
    return true;
  }
  void Return() {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::Return);
  }

  // -- Calls: the CPS exit surface -------------------------------------------
  /**
   * Tail call to a known function. Intra-generation block links must use this
   * (zero dispatch cost, stack-flat). Emitter-level invariant: every block
   * exit is one of ReturnCall / ReturnCallIndirect / Return.
   */
  void ReturnCall(uint32_t FuncIndex) {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::ReturnCall);
    Body.EmitULEB128(FuncIndex);
  }
  /**
   * Tail call through a LinkTable slot (cross-generation / dynamic).
   * TableIndex defaults to the single LinkTable; TypeIndex must reference
   * BlockABIType() for block dispatch.
   */
  void ReturnCallIndirect(uint32_t TypeIndex, uint32_t TableIndex = 0) {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::ReturnCallIndirect);
    Body.EmitULEB128(TypeIndex);
    Body.EmitULEB128(TableIndex);
  }
  // `FuncIndex` is an absolute function index, including imported functions.
  void Call(uint32_t FuncIndex) {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::Call);
    Body.EmitULEB128(FuncIndex);
  }
  size_t CallPlaceholder1Byte() {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::Call);
    const size_t Offset = Body.Size();
    Body.Emit8(0);
    return Offset;
  }
  size_t ReturnCallPlaceholder1Byte() {
    ResetPeepholeTrackers();
    Body.Emit8(Wasm::ReturnCall);
    const size_t Offset = Body.Size();
    Body.Emit8(0);
    return Offset;
  }
  bool PatchCall1Byte(size_t Offset, uint8_t FuncIndex) {
    if (FuncIndex >= 128 || Offset >= Body.Size()) {
      return false;
    }
    Body.PatchByte(Offset, FuncIndex);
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
    if (!LocalMap.empty()) {
      // All call placeholders are patched before prepending the local runs.
      CodeBuffer Complete;
      Complete.Reserve(Body.Size() + 5 + 2 * UsedTypes.size());
      EmitLocalDeclarations(Complete, UsedTypes);
      const uint32_t PrefixSize = static_cast<uint32_t>(Complete.Size());
      for (auto& Hint : BranchHints) {
        Hint.Offset += PrefixSize;
      }
      Complete.Append(Body);
      Body = std::move(Complete);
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

  bool EmitMemoryAccess(uint8_t Opcode, uint64_t Offset, uint32_t AlignLog2, uint32_t NaturalAlignLog2, uint32_t MemoryIndex) {
    if (AlignLog2 > NaturalAlignLog2) {
      return false;
    }
    Body.Emit8(Opcode);
    EmitMemoryArgument(Offset, AlignLog2, MemoryIndex);
    return true;
  }

  bool EmitAtomicMemoryAccess(uint8_t Subopcode, uint64_t Offset, uint32_t NaturalAlignLog2, uint32_t MemoryIndex) {
    Body.Emit8(Wasm::Atomic::Prefix);
    Body.EmitULEB128(Subopcode);
    EmitMemoryArgument(Offset, NaturalAlignLog2, MemoryIndex);
    return true;
  }

  bool EmitSIMDMemoryAccess(uint8_t Subopcode, uint64_t Offset, uint32_t AlignLog2, uint32_t NaturalAlignLog2,
                            uint32_t MemoryIndex) {
    if (AlignLog2 > NaturalAlignLog2) {
      return false;
    }
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Subopcode);
    EmitMemoryArgument(Offset, AlignLog2, MemoryIndex);
    return true;
  }

  bool EmitSIMDMemoryLaneAccess(uint8_t Subopcode, uint64_t Offset, uint32_t AlignLog2, uint32_t NaturalAlignLog2,
                                uint8_t Lane, uint8_t LaneCount, uint32_t MemoryIndex) {
    if (AlignLog2 > NaturalAlignLog2 || Lane >= LaneCount) {
      return false;
    }
    Body.Emit8(Wasm::SIMD::Prefix);
    Body.EmitULEB128(Subopcode);
    EmitMemoryArgument(Offset, AlignLog2, MemoryIndex);
    Body.Emit8(Lane);
    return true;
  }

  void EmitMemoryArgument(uint64_t Offset, uint32_t AlignLog2, uint32_t MemoryIndex) {
    // Multi-memory sets bit 6 and inserts the memory index before the offset.
    // Keep index 0 in the legacy form so existing memory0 bodies are unchanged.
    constexpr uint32_t MemoryIndexPresentFlag = 0x40;
    Body.EmitULEB128(AlignLog2 | (MemoryIndex == 0 ? 0 : MemoryIndexPresentFlag));
    if (MemoryIndex != 0) {
      Body.EmitULEB128(MemoryIndex);
    }
    Body.EmitULEB128(Offset);
  }

  enum class ZeroConstKind : uint8_t {
    None,
    I32,
    I64,
  };

  void ResetPeepholeTrackers() {
    LastLocalSetOffset = SIZE_MAX;
    ConsumeDeadLocal = UINT32_MAX;
    LastZeroConstKind = ZeroConstKind::None;
    LastZeroConstOffset = SIZE_MAX;
  }

  void InvalidateAliasesTouching(uint32_t WrittenLocal) {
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
  fextl::vector<ValType> UsedTypes;
  fextl::vector<BranchHint> BranchHints;
  CodeBuffer Body;
  uint32_t NumParams = 0;
  uint32_t ControlDepth = 0;
  size_t LastLocalSetOffset = SIZE_MAX;
  size_t LastLocalSetEnd = 0;
  uint32_t LastLocalSetIndex = 0;
  ZeroConstKind LastZeroConstKind = ZeroConstKind::None;
  size_t LastZeroConstOffset = SIZE_MAX;
  size_t LastZeroConstEnd = 0;
  static constexpr uint32_t MaxTrackedAliasLocal = 64;
  std::array<uint32_t, MaxTrackedAliasLocal> LocalReadAlias {};
  uint64_t ActiveReadAliasMask = 0;
  uint32_t ConsumeDeadLocal = UINT32_MAX;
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
    : Config {NewConfig} {}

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
    CodeBodies.emplace_back();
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
    if (MemoryImported || (MaxPages != 0 && MinPages > MaxPages)) {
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
    if (MemoryDefined || !MemoryImported || SecondMemoryImported || MinPages > MaxPages || MinPages > MaxMemory64Pages ||
        MaxPages > MaxMemory64Pages) {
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
    constexpr uint64_t MemoryAddressBits = 64;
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
    CodeBuffer& Slot = CodeBodies[DefinedIdx];
    Slot.Clear();
    Slot.Append(BodyBytes.Data, BodyBytes.Size);
    HasCodeBody[DefinedIdx] = 1;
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

  fextl::vector<uint8_t> Finalize() {
    size_t CodeSecSize = 0;
    if (!FunctionTypeIndices.empty()) {
      CodeSecSize = CodeBuffer::ULEB128Size(FunctionTypeIndices.size());
      for (uint32_t i = 0; i < FunctionTypeIndices.size(); ++i) {
        const size_t EntrySize = HasCodeBody[i] ? CodeBodies[i].Size() : 3;
        CodeSecSize += CodeBuffer::ULEB128Size(EntrySize) + EntrySize;
      }
    }

    CodeBuffer Out;
    Out.Reserve(512 + CodeSecSize + static_cast<size_t>(NonEmptyBranchHintCount) * 64);
    // Magic + version.
    Out.Emit32(0x6D736100);
    Out.Emit32(1);

    CodeBuffer Sec;
    Sec.Reserve(256);

    // The standardized dynamic-linking marker is required to be the first
    // section, so emit it before the ordinary type/import/... sections.
    if (HasDylinkInfo) {
      CodeBuffer Payload;
      Payload.Reserve(20);
      Payload.EmitULEB128(Dylink.MemorySize);
      Payload.EmitULEB128(Dylink.MemoryAlignmentLog2);
      Payload.EmitULEB128(Dylink.TableSize);
      Payload.EmitULEB128(Dylink.TableAlignmentLog2);

      Sec.Clear();
      static constexpr char DylinkSectionName[] = "dylink.0";
      Sec.EmitULEB128(sizeof(DylinkSectionName) - 1);
      Sec.Append(DylinkSectionName, sizeof(DylinkSectionName) - 1);
      Sec.Emit8(1); // WASM_DYLINK_MEM_INFO
      Sec.EmitULEB128(Payload.Size());
      Sec.Append(Payload);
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

    // Type section (1).
    if (!Types.empty()) {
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
      Out.Emit8(1);
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
    }

    // Import section (2).
    if (!FunctionImports.empty() || TableImported || MemoryImported || SecondMemoryImported) {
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
        EmitSharedMemory64Import(Sec, MemoryImportModule, MemoryImportField, MemoryMin, MemoryMax);
      }
      if (SecondMemoryImported) {
        EmitSharedMemory64Import(Sec, SecondMemoryImportModule, SecondMemoryImportField, SecondMemoryMin, SecondMemoryMax);
      }
      Out.Emit8(2);
      Out.EmitULEB128(Sec.Size());
      Out.Append(Sec);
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
      Sec.Emit8(MemoryMax ? 0x05 : 0x04);
      Sec.EmitULEB128(MemoryMin);
      if (MemoryMax) {
        Sec.EmitULEB128(MemoryMax);
      }
      Out.Emit8(5);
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
        if (HasCodeBody[i]) {
          Out.EmitULEB128(CodeBodies[i].Size());
          Out.Append(CodeBodies[i]);
        } else {
          Out.EmitULEB128(sizeof(EmptyBody));
          Out.Append(EmptyBody, sizeof(EmptyBody));
        }
      }
    }

    return Out.TakeData();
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

  void EmitSharedMemory64Import(CodeBuffer& Sec, const WasmName& Module, const WasmName& Field, uint64_t MinPages,
                                uint64_t MaxPages) const {
    EmitName(Sec, Module);
    EmitName(Sec, Field);
    Sec.Emit8(0x02); // kind: memory
    Sec.Emit8(0x07); // limits: shared + memory64 + maximum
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
