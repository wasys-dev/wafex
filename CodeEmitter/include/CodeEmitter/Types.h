// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Core value types and opcode encodings for the WebAssembly emitter.
Philosophy matches the FEX A64 emitter: zero-cost enums that encode directly
into the instruction stream, inline emission helpers, no convenience layers on
the hot path.
$end_info$
*/

#pragma once

#include <cstdint>

namespace CodeEmitter {

/**
 * @brief Width of the element index consumed by table operations.
 *
 * This is independent of the function table's reference type. In particular,
 * `table64 funcref` still uses `funcref` as its element type but its limits
 * carry the table64 flag and indirect-call operands are i64.
 */
enum class TableIndexWidth : uint8_t {
  I32,
  I64,
};

/**
 * @brief Address width of the module's linear memory (memory32 vs memory64).
 *
 * Defaults to I64 for backward compatibility with existing memory64 callers.
 */
enum class MemoryAddressWidth : uint8_t {
  I32,
  I64,
};

/**
 * @brief Explicit module feature selection; the default preserves legacy
 * table32 / memory64 module output unless MemoryWidth is explicitly set.
 */
struct ModuleConfig {
  constexpr explicit ModuleConfig(TableIndexWidth Width = TableIndexWidth::I32,
                                  MemoryAddressWidth MemWidth = MemoryAddressWidth::I64)
    : TableWidth {Width}
    , MemoryWidth {MemWidth} {}

  TableIndexWidth TableWidth;
  MemoryAddressWidth MemoryWidth;
};

/**
 * @brief WebAssembly value types. The enum value IS the binary encoding.
 */
enum class ValType : uint8_t {
  I32 = 0x7F,
  I64 = 0x7E,
  F32 = 0x7D,
  F64 = 0x7C,
  V128 = 0x7B,
  FuncRef = 0x70,
  ExternRef = 0x6F,
};

/**
 * @brief Opcodes emitted by the prototype. The enum value IS the binary
 * encoding; multi-byte opcodes are intentionally not included here yet.
 */
namespace Wasm {
  enum Opcode : uint8_t {
    Unreachable = 0x00,
    Block = 0x02,
    Loop = 0x03,
    If = 0x04,
    Else = 0x05,
    End = 0x0B,
    Br = 0x0C,
    BrIf = 0x0D,
    Return = 0x0F,
    Call = 0x10,
    CallIndirect = 0x11,
    ReturnCall = 0x12,
    ReturnCallIndirect = 0x13,
    Drop = 0x1A,
    Select = 0x1B,
    LocalGet = 0x20,
    LocalSet = 0x21,
    LocalTee = 0x22,
    GlobalGet = 0x23,
    GlobalSet = 0x24,
    I32Load = 0x28,
    I64Load = 0x29,
    I32Load8S = 0x2C,
    I32Load8U = 0x2D,
    I32Load16S = 0x2E,
    I32Load16U = 0x2F,
    I64Load8S = 0x30,
    I64Load8U = 0x31,
    I64Load16S = 0x32,
    I64Load16U = 0x33,
    I64Load32S = 0x34,
    I64Load32U = 0x35,
    I32Store = 0x36,
    I64Store = 0x37,
    I32Store8 = 0x3A,
    I32Store16 = 0x3B,
    I64Store8 = 0x3C,
    I64Store16 = 0x3D,
    I64Store32 = 0x3E,
    MemoryGrow = 0x40,
    I32Const = 0x41,
    I64Const = 0x42,
    F32Const = 0x43,
    F64Const = 0x44,
    I32Eqz = 0x45,
    I32Eq = 0x46,
    I32Ne = 0x47,
    I32LtS = 0x48,
    I32LtU = 0x49,
    I32GtS = 0x4A,
    I32GtU = 0x4B,
    I32LeS = 0x4C,
    I32LeU = 0x4D,
    I32GeS = 0x4E,
    I32GeU = 0x4F,
    I64Eqz = 0x50,
    I64Eq = 0x51,
    I64Ne = 0x52,
    I64LtS = 0x53,
    I64LtU = 0x54,
    I64GtS = 0x55,
    I64GtU = 0x56,
    I64LeS = 0x57,
    I64LeU = 0x58,
    I64GeS = 0x59,
    I64GeU = 0x5A,
    F32Eq = 0x5B,
    F32Ne = 0x5C,
    F32Lt = 0x5D,
    F32Gt = 0x5E,
    F32Le = 0x5F,
    F32Ge = 0x60,
    F64Eq = 0x61,
    F64Ne = 0x62,
    F64Lt = 0x63,
    F64Gt = 0x64,
    F64Le = 0x65,
    F64Ge = 0x66,
    I64Clz = 0x79,
    I64Ctz = 0x7A,
    I64Popcnt = 0x7B,
    I64Add = 0x7C,
    I64Sub = 0x7D,
    I64Mul = 0x7E,
    I64DivS = 0x7F,
    I64DivU = 0x80,
    I64RemS = 0x81,
    I64RemU = 0x82,
    I32Add = 0x6A,
    I32Sub = 0x6B,
    I32Mul = 0x6C,
    I32And = 0x71,
    I32Or = 0x72,
    I32Xor = 0x73,
    I32Shl = 0x74,
    I32ShrS = 0x75,
    I32ShrU = 0x76,
    I32Rotr = 0x78,
    I64And = 0x83,
    I64Or = 0x84,
    I64Xor = 0x85,
    I64Shl = 0x86,
    I64ShrS = 0x87,
    I64ShrU = 0x88,
    I64Rotr = 0x8A,
    F32Ceil = 0x8D,
    F32Floor = 0x8E,
    F32Trunc = 0x8F,
    F32Nearest = 0x90,
    F32Add = 0x92,
    F32Sub = 0x93,
    F32Mul = 0x94,
    F32Sqrt = 0x91,
    F32Div = 0x95,
    F64Ceil = 0x9B,
    F64Floor = 0x9C,
    F64Nearest = 0x9E,
    F64Add = 0xA0,
    F64Sub = 0xA1,
    F64Mul = 0xA2,
    F64Trunc = 0x9D,
    F64Sqrt = 0x9F,
    F64Div = 0xA3,
    I32TruncF32S = 0xA8,
    I32TruncF64S = 0xAA,
    I64TruncF32S = 0xAE,
    I64TruncF64S = 0xB0,
    I64TruncF64U = 0xB1,
    F32ConvertI32S = 0xB2,
    F32ConvertI64S = 0xB4,
    F32DemoteF64 = 0xB6,
    F64ConvertI32S = 0xB7,
    F64ConvertI64S = 0xB9,
    F64PromoteF32 = 0xBB,
    I32WrapI64 = 0xA7,
    I64ExtendI32S = 0xAC,
    I64ExtendI32U = 0xAD,
    I32ReinterpretF32 = 0xBC,
    I64ReinterpretF64 = 0xBD,
    F32ReinterpretI32 = 0xBE,
    F64ReinterpretI64 = 0xBF,
  };

  /**
   * @brief Prefix and subopcodes for core Wasm memory atomic instructions.
   * Atomic subopcodes are encoded as unsigned LEB128 after the 0xFE prefix.
   */
  namespace Atomic {
    inline constexpr uint8_t Prefix = 0xFE;

    enum Opcode : uint32_t {
      AtomicFence = 0x03,
      I64AtomicLoad = 0x11,
      I64AtomicLoad8U = 0x14,
      I64AtomicLoad16U = 0x15,
      I64AtomicLoad32U = 0x16,
      I64AtomicStore = 0x18,
      I64AtomicStore8 = 0x1B,
      I64AtomicStore16 = 0x1C,
      I64AtomicStore32 = 0x1D,
      I64AtomicRmwAdd = 0x1F,
      I64AtomicRmw8AddU = 0x22,
      I64AtomicRmw16AddU = 0x23,
      I64AtomicRmw32AddU = 0x24,
      I64AtomicRmwSub = 0x26,
      I64AtomicRmw8SubU = 0x29,
      I64AtomicRmw16SubU = 0x2A,
      I64AtomicRmw32SubU = 0x2B,
      I64AtomicRmwAnd = 0x2D,
      I64AtomicRmw8AndU = 0x30,
      I64AtomicRmw16AndU = 0x31,
      I64AtomicRmw32AndU = 0x32,
      I64AtomicRmwOr = 0x34,
      I64AtomicRmw8OrU = 0x37,
      I64AtomicRmw16OrU = 0x38,
      I64AtomicRmw32OrU = 0x39,
      I64AtomicRmwXor = 0x3B,
      I64AtomicRmw8XorU = 0x3E,
      I64AtomicRmw16XorU = 0x3F,
      I64AtomicRmw32XorU = 0x40,
      I64AtomicRmwSwap = 0x42,
      I64AtomicRmw8SwapU = 0x45,
      I64AtomicRmw16SwapU = 0x46,
      I64AtomicRmw32SwapU = 0x47,
      I64AtomicRmwCmpxchg = 0x49,
      I64AtomicRmw8CmpxchgU = 0x4C,
      I64AtomicRmw16CmpxchgU = 0x4D,
      I64AtomicRmw32CmpxchgU = 0x4E,
    };
  } // namespace Atomic

  /**
   * @brief Prefix and core SIMD subopcodes used by the emitter.
   * Subopcodes are encoded as unsigned LEB128 after the 0xFD prefix.
   */
  namespace SIMD {
    inline constexpr uint8_t Prefix = 0xFD;

    enum Opcode : uint32_t {
      V128Load = 0x00,
      V128Load32Splat = 0x09,
      V128Load64Splat = 0x0A,
      V128Store = 0x0B,
      V128Const = 0x0C,
      I8x16Shuffle = 0x0D,
      I8x16Swizzle = 0x0E,
      I8x16Splat = 0x0F,
      I16x8Splat = 0x10,
      I32x4Splat = 0x11,
      I64x2Splat = 0x12,
      I8x16ExtractLaneU = 0x16,
      I8x16ReplaceLane = 0x17,
      I16x8ExtractLaneU = 0x19,
      I16x8ReplaceLane = 0x1A,
      I32x4ExtractLane = 0x1B,
      I32x4ReplaceLane = 0x1C,
      I64x2ExtractLane = 0x1D,
      I64x2ReplaceLane = 0x1E,
      F32x4ExtractLane = 0x1F,
      F32x4ReplaceLane = 0x20,
      F64x2ExtractLane = 0x21,
      F64x2ReplaceLane = 0x22,
      I8x16Eq = 0x23,
      I8x16GtS = 0x27,
      I8x16GtU = 0x28,
      I16x8Eq = 0x2D,
      I16x8GtS = 0x31,
      I16x8GtU = 0x32,
      I32x4Eq = 0x37,
      I32x4GtS = 0x3B,
      I32x4GtU = 0x3C,
      F32x4Eq = 0x41,
      F32x4Ne = 0x42,
      F32x4Lt = 0x43,
      F32x4Gt = 0x44,
      F32x4Le = 0x45,
      F32x4Ge = 0x46,
      F64x2Eq = 0x47,
      F64x2Ne = 0x48,
      F64x2Lt = 0x49,
      F64x2Gt = 0x4A,
      F64x2Le = 0x4B,
      F64x2Ge = 0x4C,
      V128Not = 0x4D,
      V128And = 0x4E,
      V128AndNot = 0x4F,
      V128Or = 0x50,
      V128Xor = 0x51,
      V128Bitselect = 0x52,
      V128Store8Lane = 0x58,
      V128Store16Lane = 0x59,
      V128Store32Lane = 0x5A,
      V128Store64Lane = 0x5B,
      V128Load32Zero = 0x5C,
      V128Load64Zero = 0x5D,
      F32x4DemoteF64x2Zero = 0x5E,
      F64x2PromoteLowF32x4 = 0x5F,
      I8x16Popcnt = 0x62,
      I8x16Bitmask = 0x64,
      I8x16NarrowI16x8S = 0x65,
      I8x16NarrowI16x8U = 0x66,
      F32x4Ceil = 0x67,
      F32x4Floor = 0x68,
      F32x4Trunc = 0x69,
      F32x4Nearest = 0x6A,
      I8x16Shl = 0x6B,
      I8x16ShrS = 0x6C,
      I8x16ShrU = 0x6D,
      I8x16Add = 0x6E,
      I8x16AddSatS = 0x6F,
      I8x16AddSatU = 0x70,
      I8x16Sub = 0x71,
      I8x16SubSatS = 0x72,
      I8x16SubSatU = 0x73,
      F64x2Ceil = 0x74,
      F64x2Floor = 0x75,
      I8x16MinS = 0x76,
      I8x16MinU = 0x77,
      I8x16MaxS = 0x78,
      I8x16MaxU = 0x79,
      F64x2Trunc = 0x7A,
      I8x16AvgrU = 0x7B,
      I16x8ExtaddPairwiseI8x16S = 0x7C,
      I16x8ExtaddPairwiseI8x16U = 0x7D,
      I32x4ExtaddPairwiseI16x8S = 0x7E,
      I32x4ExtaddPairwiseI16x8U = 0x7F,
      I16x8Q15MulRSatS = 0x82,
      I16x8Bitmask = 0x84,
      I16x8NarrowI32x4S = 0x85,
      I16x8NarrowI32x4U = 0x86,
      I16x8ExtendLowI8x16S = 0x87,
      I16x8ExtendHighI8x16S = 0x88,
      I16x8ExtendLowI8x16U = 0x89,
      I16x8ExtendHighI8x16U = 0x8A,
      I16x8Shl = 0x8B,
      I16x8ShrS = 0x8C,
      I16x8ShrU = 0x8D,
      I16x8Add = 0x8E,
      I16x8AddSatS = 0x8F,
      I16x8AddSatU = 0x90,
      I16x8Sub = 0x91,
      I16x8SubSatS = 0x92,
      I16x8SubSatU = 0x93,
      F64x2Nearest = 0x94,
      I16x8Mul = 0x95,
      I16x8MinS = 0x96,
      I16x8MinU = 0x97,
      I16x8MaxS = 0x98,
      I16x8MaxU = 0x99,
      I16x8AvgrU = 0x9B,
      I16x8ExtmulLowI8x16S = 0x9C,
      I16x8ExtmulHighI8x16S = 0x9D,
      I16x8ExtmulLowI8x16U = 0x9E,
      I16x8ExtmulHighI8x16U = 0x9F,
      I32x4Bitmask = 0xA4,
      I32x4ExtendLowI16x8S = 0xA7,
      I32x4ExtendHighI16x8S = 0xA8,
      I32x4ExtendLowI16x8U = 0xA9,
      I32x4ExtendHighI16x8U = 0xAA,
      I32x4Shl = 0xAB,
      I32x4ShrS = 0xAC,
      I32x4ShrU = 0xAD,
      I32x4Add = 0xAE,
      I32x4Sub = 0xB1,
      I32x4Mul = 0xB5,
      I32x4MinS = 0xB6,
      I32x4MinU = 0xB7,
      I32x4MaxS = 0xB8,
      I32x4MaxU = 0xB9,
      I32x4ExtmulLowI16x8S = 0xBC,
      I32x4ExtmulHighI16x8S = 0xBD,
      I32x4ExtmulLowI16x8U = 0xBE,
      I32x4ExtmulHighI16x8U = 0xBF,
      I64x2Bitmask = 0xC4,
      I64x2ExtendLowI32x4S = 0xC7,
      I64x2ExtendHighI32x4S = 0xC8,
      I64x2ExtendLowI32x4U = 0xC9,
      I64x2ExtendHighI32x4U = 0xCA,
      I64x2Shl = 0xCB,
      I64x2ShrS = 0xCC,
      I64x2ShrU = 0xCD,
      I64x2Add = 0xCE,
      I64x2Sub = 0xD1,
      I64x2Mul = 0xD5,
      I64x2ExtmulLowI32x4S = 0xDC,
      I64x2ExtmulHighI32x4S = 0xDD,
      I64x2ExtmulLowI32x4U = 0xDE,
      I64x2ExtmulHighI32x4U = 0xDF,
      F32x4Add = 0xE4,
      F32x4Sub = 0xE5,
      F32x4Mul = 0xE6,
      F32x4Sqrt = 0xE3,
      F32x4Div = 0xE7,
      F32x4PMin = 0xEA,
      F32x4PMax = 0xEB,
      I16x8Abs = 0x80,
      I32x4Abs = 0xA0,
      I64x2Abs = 0xC0,
      F64x2Add = 0xF0,
      F64x2Sub = 0xF1,
      F64x2Mul = 0xF2,
      F64x2Sqrt = 0xEF,
      F64x2Div = 0xF3,
      F64x2PMin = 0xF6,
      F64x2PMax = 0xF7,
      I64x2Eq = 0xD6,
      I64x2GtS = 0xD9,
      I32x4TruncSatF32x4S = 0xF8,
      F32x4ConvertI32x4S = 0xFA,
      I32x4TruncSatF64x2SZero = 0xFC,
      // Wasm Relaxed SIMD (0xFD prefix + ULEB128 opcode).
      F32x4RelaxedMadd = 0x105,
      F32x4RelaxedNmadd = 0x106,
      F64x2RelaxedMadd = 0x107,
      F64x2RelaxedNmadd = 0x108,
    };
  } // namespace SIMD

  /**
   * @brief Block types following a structured-control-flow instruction.
   * Empty (0x40) covers the prototype; typed blocks land with multi-value.
   */
  enum BlockType : uint8_t {
    Empty = 0x40,
  };
} // namespace Wasm

} // namespace CodeEmitter
