// SPDX-License-Identifier: MIT
#include "Interface/Core/X86Tables/X86Tables.h"

#include <FEXCore/Utils/LogManager.h>
#include "Interface/Core/OpcodeDispatcher.h"

#include <cstddef>
#include <cstdint>

namespace FEXCore::IR {
class OrderedNode;
}

#define OpcodeArgs [[maybe_unused]] FEXCore::X86Tables::DecodedOp Op

namespace FEXCore::IR {
OpDispatchBuilder::RefPair OpDispatchBuilder::WasmVPGather(OpcodeArgs, OpSize Size, OpSize ElementLoadSize, OpSize AddrElementSize,
                                                            RefPair Dest, RefPair Mask, RefVSIB VSIB) {
  const bool Is128Bit = Size == OpSize::i128Bit;
  LOGMAN_THROW_A_FMT(Op->Dest.IsGPR() && Op->Src[1].IsGPR(), "Wasm gather requires register destination and mask");
  const auto GetXMMIndex = [](const X86Tables::DecodedOperand& Operand) -> uint8_t {
    const auto Register = Operand.Data.GPR.GPR;
    LOGMAN_THROW_A_FMT(Register >= X86State::REG_XMM_0 && Register <= X86State::REG_XMM_15,
                       "Wasm gather operand must be an XMM/YMM register");
    return static_cast<uint8_t>(Register - X86State::REG_XMM_0);
  };
  const uint8_t DestIndex = GetXMMIndex(Op->Dest);
  const uint8_t MaskIndex = GetXMMIndex(Op->Src[1]);
  const auto RegisterFrameOffset = [](uint8_t Register, bool High) -> uint32_t {
    const uint32_t Base = High ? offsetof(FEXCore::Core::CpuStateFrame, State.avx_high)
                               : offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data);
    return Base + Register * 16;
  };

  Ref BaseAddr = VSIB.BaseAddr;
  if (BaseAddr && VSIB.Displacement) {
    BaseAddr = Add(OpSize::i64Bit, BaseAddr, VSIB.Displacement);
  } else if (VSIB.Displacement) {
    BaseAddr = Constant(VSIB.Displacement);
  } else if (!BaseAddr) {
    BaseAddr = Invalid();
  }
  const auto GPRSize = GetGPROpSize();
  const auto AddrSize = (Op->Flags & X86Tables::DecodeFlags::FLAG_ADDRESS_SIZE) != 0 ? (GPRSize >> 1) : GPRSize;

  _WasmGatherBegin(Size, ElementLoadSize, AddrElementSize, DestIndex, MaskIndex);
  RefPair Result {};
  if (Is128Bit && AddrElementSize == OpSize::i64Bit && ElementLoadSize == OpSize::i32Bit) {
    // QPS uses the two 64-bit indices in the low vector for a 128-bit result.
    // A high index vector is accepted for frontend encodings that provide it.
    Result.Low = _WasmVLoadVectorGatherMaskedQPS(
      OpSize::i128Bit, OpSize::i32Bit, Dest.Low, Mask.Low, BaseAddr, VSIB.Low, VSIB.High, VSIB.Scale, AddrSize,
      RegisterFrameOffset(DestIndex, false), RegisterFrameOffset(MaskIndex, false), 0);
    Result.High = LoadZeroVector(OpSize::i128Bit);
    if (VSIB.High == Invalid()) {
      // With only two indices, the upper two destination dwords are zero.
      Result.Low = _VZip(OpSize::i128Bit, OpSize::i64Bit, Result.Low, Result.High);
    }
  } else if (!Is128Bit && AddrElementSize == OpSize::i64Bit && ElementLoadSize == OpSize::i32Bit) {
    // QPS with a 256-bit index vector updates the four dword lanes of an XMM
    // destination in two parts. Keep each Part's index range disjoint so the
    // high-index lanes are loaded only after the low-index Part completes.
    LOGMAN_THROW_A_FMT(VSIB.High != Invalid(), "256-bit QPS gather requires its high index vector");
    Result.Low = _WasmVLoadVectorGatherMasked(
      OpSize::i128Bit, OpSize::i32Bit, Dest.Low, Mask.Low, BaseAddr, VSIB.Low, Invalid(), AddrElementSize, VSIB.Scale, 0, 0,
      AddrSize, RegisterFrameOffset(DestIndex, false), RegisterFrameOffset(MaskIndex, false), 0);
    const Ref CompletedLow = _WasmVLoadVectorGatherMasked(
      OpSize::i128Bit, OpSize::i32Bit, Result.Low, Mask.Low, BaseAddr, VSIB.Low, VSIB.High, AddrElementSize, VSIB.Scale, 2, 2,
      AddrSize, RegisterFrameOffset(DestIndex, false), RegisterFrameOffset(MaskIndex, false), 0);
    Result = AVX128_Zext(CompletedLow);
  } else {
    Result.Low = _WasmVLoadVectorGatherMasked(
      OpSize::i128Bit, ElementLoadSize, Dest.Low, Mask.Low, BaseAddr, VSIB.Low, VSIB.High, AddrElementSize, VSIB.Scale, 0, 0,
      AddrSize, RegisterFrameOffset(DestIndex, false), RegisterFrameOffset(MaskIndex, false), 0);

    if (Is128Bit) {
      Result.High = LoadZeroVector(OpSize::i128Bit);
    } else {
      Ref IndexLow = Invalid();
      Ref IndexHigh = Invalid();
      Ref DestHigh = Dest.High;
      Ref MaskHigh = Mask.High;
      uint8_t IndexElementOffset {};
      uint8_t DataElementOffset {};
      uint8_t GlobalDataLaneBase = static_cast<uint8_t>(IR::NumElements(OpSize::i128Bit, ElementLoadSize));
      uint32_t DestOffset = RegisterFrameOffset(DestIndex, true);
      uint32_t MaskOffset = RegisterFrameOffset(MaskIndex, true);

      if (AddrElementSize == ElementLoadSize) {
        IndexLow = VSIB.High;
      } else if (AddrElementSize == OpSize::i32Bit && ElementLoadSize == OpSize::i64Bit) {
        IndexLow = VSIB.Low;
        IndexHigh = VSIB.High;
        IndexElementOffset = static_cast<uint8_t>(IR::NumElements(OpSize::i128Bit, AddrElementSize) / 2);
        GlobalDataLaneBase = static_cast<uint8_t>(IR::NumElements(OpSize::i128Bit, ElementLoadSize));
      } else if (AddrElementSize == OpSize::i64Bit && ElementLoadSize == OpSize::i32Bit) {
        // The upper index half completes the remaining dword lanes in the low
        // XMM destination; the upper YMM result is zeroed after completion.
        IndexLow = VSIB.High;
        DestHigh = Result.Low;
        MaskHigh = Mask.Low;
        DataElementOffset = static_cast<uint8_t>(IR::NumElements(OpSize::i128Bit, ElementLoadSize) / 2);
        GlobalDataLaneBase = 0;
        DestOffset = RegisterFrameOffset(DestIndex, false);
        MaskOffset = RegisterFrameOffset(MaskIndex, false);
      } else {
        LOGMAN_THROW_A_FMT(false, "Unsupported Wasm gather element/index width combination");
      }

      const Ref ResultHigh = _WasmVLoadVectorGatherMasked(
        OpSize::i128Bit, ElementLoadSize, DestHigh, MaskHigh, BaseAddr, IndexLow, IndexHigh, AddrElementSize, VSIB.Scale,
        DataElementOffset, IndexElementOffset, AddrSize, DestOffset, MaskOffset, GlobalDataLaneBase);
      if (AddrElementSize == OpSize::i64Bit && ElementLoadSize == OpSize::i32Bit) {
        Result = AVX128_Zext(ResultHigh);
      } else {
        Result.High = ResultHigh;
      }
    }
  }
  _WasmGatherEnd();
  return Result;
}
} // namespace FEXCore::IR
