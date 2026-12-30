// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Growable byte buffer with inline LEB128 emission. Hot path is append-only
raw-pointer writes into a reserved heap buffer, matching the low-branch /
low-overhead philosophy of FEX's CodeEmitter Buffer. Supports optional front
headroom so FunctionEmitter::Finish can prepend local declarations in O(prefix)
with zero body copy.
$end_info$
*/

#pragma once

#include <FEXCore/fextl/vector.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

namespace CodeEmitter {

class CodeBuffer {
public:
  CodeBuffer() noexcept = default;

  ~CodeBuffer() {
    if (Buf_ != nullptr) {
      std::free(Buf_);
    }
  }

  CodeBuffer(const CodeBuffer& Other) {
    const size_t N = Other.Size();
    if (N != 0) {
      Buf_ = static_cast<uint8_t*>(std::malloc(N));
      if (Buf_ == nullptr) {
        std::abort();
      }
      std::memcpy(Buf_, Other.Ptr(), N);
      Size_ = N;
      Cap_ = N;
    }
  }

  CodeBuffer& operator=(const CodeBuffer& Other) {
    if (this == &Other) {
      return *this;
    }
    const size_t N = Other.Size();
    Head_ = 0;
    Size_ = 0;
    if (N > Cap_) {
      GrowTo(N);
    }
    if (N != 0) {
      std::memcpy(Buf_, Other.Ptr(), N);
      Size_ = N;
    }
    return *this;
  }

  CodeBuffer(CodeBuffer&& Other) noexcept
    : Buf_(Other.Buf_), Size_(Other.Size_), Cap_(Other.Cap_), Head_(Other.Head_) {
    Other.Buf_ = nullptr;
    Other.Size_ = 0;
    Other.Cap_ = 0;
    Other.Head_ = 0;
  }

  CodeBuffer& operator=(CodeBuffer&& Other) noexcept {
    if (this != &Other) {
      if (Buf_ != nullptr) {
        std::free(Buf_);
      }
      Buf_ = Other.Buf_;
      Size_ = Other.Size_;
      Cap_ = Other.Cap_;
      Head_ = Other.Head_;
      Other.Buf_ = nullptr;
      Other.Size_ = 0;
      Other.Cap_ = 0;
      Other.Head_ = 0;
    }
    return *this;
  }

  void Reserve(size_t Size) {
    const size_t MaxSize = std::numeric_limits<size_t>::max();
    const size_t Target = Size > MaxSize - Size_ ? MaxSize : Size_ + Size;
    if (Target > Cap_) {
      GrowTo(Target);
    }
  }

  // Reserve front headroom (only valid on an empty buffer) so Prepend() can
  // write a small prefix immediately before the payload with zero copy.
  void ReserveHead(size_t HeadSize, size_t BodyReserve) {
    const size_t MaxSize = std::numeric_limits<size_t>::max();
    const size_t Total = HeadSize > MaxSize - BodyReserve ? MaxSize : HeadSize + BodyReserve;
    if (Total > Cap_) {
      GrowTo(Total);
    }
    if (Size_ == Head_) {
      Head_ = HeadSize;
      Size_ = HeadSize;
    }
  }

  // Attempt zero-copy prepend into reserved front headroom. Returns false if
  // insufficient headroom remains (caller falls back to building a new buffer).
  bool Prepend(void const* Ptr, size_t Size) noexcept {
    if (Size == 0) {
      return true;
    }
    if (Ptr == nullptr || Size > Head_) {
      return false;
    }
    Head_ -= Size;
    std::memcpy(Buf_ + Head_, Ptr, Size);
    return true;
  }

  void Emit8(uint8_t V) {
    if (__builtin_expect(Size_ == Cap_, 0)) {
      Grow(1);
    }
    Buf_[Size_++] = V;
  }

  void Emit16(uint16_t V) {
    if (__builtin_expect(Cap_ - Size_ < 2, 0)) {
      Grow(2);
    }
    std::memcpy(Buf_ + Size_, &V, 2);
    Size_ += 2;
  }

  void Emit32(uint32_t V) {
    if (__builtin_expect(Cap_ - Size_ < 4, 0)) {
      Grow(4);
    }
    std::memcpy(Buf_ + Size_, &V, 4);
    Size_ += 4;
  }

  void Emit64(uint64_t V) {
    if (__builtin_expect(Cap_ - Size_ < 8, 0)) {
      Grow(8);
    }
    std::memcpy(Buf_ + Size_, &V, 8);
    Size_ += 8;
  }

  void EmitPair(uint8_t A, uint8_t B) {
    if (__builtin_expect(Cap_ - Size_ < 2, 0)) {
      Grow(2);
    }
    uint8_t* P = Buf_ + Size_;
    P[0] = A;
    P[1] = B;
    Size_ += 2;
  }

  void EmitOpcodeAndU32(uint8_t Op, uint32_t V) {
    if (__builtin_expect(Cap_ - Size_ < 5, 0)) {
      Grow(5);
    }
    uint8_t* P = Buf_ + Size_;
    *P = Op;
    std::memcpy(P + 1, &V, 4);
    Size_ += 5;
  }

  void EmitOpcodeAndU64(uint8_t Op, uint64_t V) {
    if (__builtin_expect(Cap_ - Size_ < 9, 0)) {
      Grow(9);
    }
    uint8_t* P = Buf_ + Size_;
    *P = Op;
    std::memcpy(P + 1, &V, 8);
    Size_ += 9;
  }

  void EmitCallPlaceholder(uint8_t Opcode, unsigned IndexBytes) {
    const size_t Total = 1u + IndexBytes;
    if (__builtin_expect(Cap_ - Size_ < Total, 0)) {
      Grow(Total);
    }
    uint8_t* P = Buf_ + Size_;
    *P++ = Opcode;
    for (unsigned I = 1; I < IndexBytes; ++I) {
      *P++ = 0x80;
    }
    *P = 0;
    Size_ += Total;
  }

  static size_t ULEB128Size(uint64_t V) noexcept {
    return (70u - static_cast<unsigned>(std::countl_zero(V | uint64_t {1}))) / 7u;
  }

  void EmitULEB128(uint64_t V) {
    if (__builtin_expect(V < 0x80, 1)) {
      Emit8(static_cast<uint8_t>(V));
      return;
    }
    if (__builtin_expect(Cap_ - Size_ < 10, 0)) {
      Grow(10);
    }
    Size_ = static_cast<size_t>(WriteULEB128(Buf_ + Size_, V) - Buf_);
  }

  void EmitOpcodeAndULEB128U32(uint8_t Op, uint32_t V) {
    if (__builtin_expect(V < 0x80u, 1)) {
      if (__builtin_expect(Cap_ - Size_ < 2, 0)) {
        Grow(2);
      }
      uint8_t* P = Buf_ + Size_;
      P[0] = Op;
      P[1] = static_cast<uint8_t>(V);
      Size_ += 2;
      return;
    }
    if (__builtin_expect(Cap_ - Size_ < 6, 0)) {
      Grow(6);
    }
    uint8_t* P = Buf_ + Size_;
    *P++ = Op;
    do {
      uint8_t Byte = static_cast<uint8_t>(V & 0x7Fu);
      V >>= 7;
      if (V != 0u) {
        Byte |= 0x80u;
      }
      *P++ = Byte;
    } while (V != 0u);
    Size_ = static_cast<size_t>(P - Buf_);
  }

  void EmitOpcodeAndULEB128(uint8_t Op, uint64_t V) {
    if (__builtin_expect(V < 0x80, 1)) {
      if (__builtin_expect(Cap_ - Size_ < 2, 0)) {
        Grow(2);
      }
      uint8_t* P = Buf_ + Size_;
      P[0] = Op;
      P[1] = static_cast<uint8_t>(V);
      Size_ += 2;
      return;
    }
    if (__builtin_expect(Cap_ - Size_ < 11, 0)) {
      Grow(11);
    }
    uint8_t* P = Buf_ + Size_;
    *P++ = Op;
    Size_ = static_cast<size_t>(WriteULEB128(P, V) - Buf_);
  }

  void EmitMemOp(uint8_t Opcode, uint32_t AlignLog2, uint64_t Offset) {
    if (__builtin_expect(Offset < 0x80 && AlignLog2 < 0x80, 1)) {
      if (__builtin_expect(Cap_ - Size_ < 3, 0)) {
        Grow(3);
      }
      uint8_t* P = Buf_ + Size_;
      P[0] = Opcode;
      P[1] = static_cast<uint8_t>(AlignLog2);
      P[2] = static_cast<uint8_t>(Offset);
      Size_ += 3;
      return;
    }
    // Max: 1 (opcode) + 5 (align u32) + 10 (offset u64) = 16 bytes.
    if (__builtin_expect(Cap_ - Size_ < 16, 0)) {
      Grow(16);
    }
    uint8_t* P = Buf_ + Size_;
    *P++ = Opcode;
    P = WriteULEB128(P, AlignLog2);
    P = WriteULEB128(P, Offset);
    Size_ = static_cast<size_t>(P - Buf_);
  }

  void EmitPrefixedMemOp(uint8_t Prefix, uint32_t Subopcode, uint32_t AlignLog2, uint64_t Offset) {
    if (__builtin_expect(Subopcode < 0x80 && AlignLog2 < 0x80 && Offset < 0x80, 1)) {
      if (__builtin_expect(Cap_ - Size_ < 4, 0)) {
        Grow(4);
      }
      uint8_t* P = Buf_ + Size_;
      P[0] = Prefix;
      P[1] = static_cast<uint8_t>(Subopcode);
      P[2] = static_cast<uint8_t>(AlignLog2);
      P[3] = static_cast<uint8_t>(Offset);
      Size_ += 4;
      return;
    }
    // Max: 1 (prefix) + 5 (subop u32) + 5 (align u32) + 10 (offset u64) = 21 bytes.
    if (__builtin_expect(Cap_ - Size_ < 21, 0)) {
      Grow(21);
    }
    uint8_t* P = Buf_ + Size_;
    *P++ = Prefix;
    P = WriteULEB128(P, Subopcode);
    P = WriteULEB128(P, AlignLog2);
    P = WriteULEB128(P, Offset);
    Size_ = static_cast<size_t>(P - Buf_);
  }

  void EmitPrefixedMemLaneOp(uint8_t Prefix, uint32_t Subopcode, uint32_t AlignLog2, uint64_t Offset, uint8_t Lane) {
    if (__builtin_expect(Subopcode < 0x80 && AlignLog2 < 0x80 && Offset < 0x80, 1)) {
      if (__builtin_expect(Cap_ - Size_ < 5, 0)) {
        Grow(5);
      }
      uint8_t* P = Buf_ + Size_;
      P[0] = Prefix;
      P[1] = static_cast<uint8_t>(Subopcode);
      P[2] = static_cast<uint8_t>(AlignLog2);
      P[3] = static_cast<uint8_t>(Offset);
      P[4] = Lane;
      Size_ += 5;
      return;
    }
    // Max: 1 (prefix) + 5 (subop u32) + 5 (align u32) + 10 (offset u64) + 1 (lane) = 22 bytes.
    if (__builtin_expect(Cap_ - Size_ < 22, 0)) {
      Grow(22);
    }
    uint8_t* P = Buf_ + Size_;
    *P++ = Prefix;
    P = WriteULEB128(P, Subopcode);
    P = WriteULEB128(P, AlignLog2);
    P = WriteULEB128(P, Offset);
    *P++ = Lane;
    Size_ = static_cast<size_t>(P - Buf_);
  }

  void EmitSLEB128(int64_t V) {
    if (__builtin_expect(V >= -64 && V <= 63, 1)) {
      Emit8(static_cast<uint8_t>(V & 0x7F));
      return;
    }
    if (__builtin_expect(Cap_ - Size_ < 10, 0)) {
      Grow(10);
    }
    Size_ = static_cast<size_t>(WriteSLEB128(Buf_ + Size_, V) - Buf_);
  }

  void EmitOpcodeAndSLEB128I32(uint8_t Op, int32_t V) {
    if (__builtin_expect(V >= -64 && V <= 63, 1)) {
      if (__builtin_expect(Cap_ - Size_ < 2, 0)) {
        Grow(2);
      }
      uint8_t* P = Buf_ + Size_;
      P[0] = Op;
      P[1] = static_cast<uint8_t>(V & 0x7F);
      Size_ += 2;
      return;
    }
    if (__builtin_expect(Cap_ - Size_ < 6, 0)) {
      Grow(6);
    }
    uint8_t* P = Buf_ + Size_;
    *P++ = Op;
    for (;;) {
      uint8_t Byte = static_cast<uint8_t>(V & 0x7F);
      V >>= 7;
      const bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        *P++ = Byte;
        Size_ = static_cast<size_t>(P - Buf_);
        return;
      }
      *P++ = static_cast<uint8_t>(Byte | 0x80);
    }
  }

  void EmitOpcodeAndSLEB128(uint8_t Op, int64_t V) {
    if (__builtin_expect(V >= -64 && V <= 63, 1)) {
      if (__builtin_expect(Cap_ - Size_ < 2, 0)) {
        Grow(2);
      }
      uint8_t* P = Buf_ + Size_;
      P[0] = Op;
      P[1] = static_cast<uint8_t>(V & 0x7F);
      Size_ += 2;
      return;
    }
    if (__builtin_expect(Cap_ - Size_ < 11, 0)) {
      Grow(11);
    }
    uint8_t* P = Buf_ + Size_;
    *P++ = Op;
    Size_ = static_cast<size_t>(WriteSLEB128(P, V) - Buf_);
  }

  void Append(void const* Ptr, size_t Size) {
    if (Size == 0 || Ptr == nullptr) {
      return;
    }
    if (__builtin_expect(Cap_ - Size_ < Size, 0)) {
      Grow(Size);
    }
    std::memcpy(Buf_ + Size_, Ptr, Size);
    Size_ += Size;
  }

  void Append(CodeBuffer const& Other) {
    Append(Other.Ptr(), Other.Size());
  }

  size_t Size() const noexcept {
    return Size_ - Head_;
  }

  uint8_t const* Ptr() const noexcept {
    return Buf_ + Head_;
  }

  void PatchByte(size_t Offset, uint8_t V) noexcept {
    const size_t Cur = Size_ - Head_;
    if (Offset < Cur) {
      Buf_[Head_ + Offset] = V;
    }
  }

  void Truncate(size_t NewSize) noexcept {
    const size_t Cur = Size_ - Head_;
    if (NewSize < Cur) {
      Size_ = Head_ + NewSize;
    }
  }

  void Clear() noexcept {
    Head_ = 0;
    Size_ = 0;
  }

  fextl::vector<uint8_t> TakeData() {
    const size_t N = Size_ - Head_;
    fextl::vector<uint8_t> Out;
    if (N != 0) {
      Out.resize(N);
      std::memcpy(Out.data(), Buf_ + Head_, N);
    }
    Head_ = 0;
    Size_ = 0;
    return Out;
  }

private:
  static inline uint8_t* WriteULEB128(uint8_t* P, uint64_t V) noexcept {
    do {
      uint8_t Byte = static_cast<uint8_t>(V & 0x7F);
      V >>= 7;
      if (V != 0) {
        Byte |= 0x80;
      }
      *P++ = Byte;
    } while (V != 0);
    return P;
  }

  static inline uint8_t* WriteSLEB128(uint8_t* P, int64_t V) noexcept {
    // Canonical signed LEB128 (fits in 64 bits, loop terminates on sign bits).
    for (;;) {
      uint8_t Byte = static_cast<uint8_t>(V & 0x7F);
      V >>= 7; // Arithmetic shift; implementation-defined pre-C++20 but fine on our targets.
      const bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        *P++ = Byte;
        return P;
      }
      *P++ = static_cast<uint8_t>(Byte | 0x80);
    }
  }

  __attribute__((noinline)) void Grow(size_t Need) {
    const size_t MaxSize = std::numeric_limits<size_t>::max();
    if (Need > MaxSize - Size_) {
      std::abort();
    }
    const size_t MinCap = Size_ + Need;
    const size_t Doubled = Cap_ > MaxSize / 2 ? MaxSize : (Cap_ == 0 ? 256 : Cap_ * 2);
    GrowTo(Doubled > MinCap ? Doubled : MinCap);
  }

  __attribute__((noinline)) void GrowTo(size_t NewCap) {
    uint8_t* NewBuf = static_cast<uint8_t*>(std::realloc(Buf_, NewCap));
    if (NewBuf == nullptr) {
      std::abort();
    }
    Buf_ = NewBuf;
    Cap_ = NewCap;
  }

  uint8_t* Buf_ = nullptr;
  size_t Size_ = 0;
  size_t Cap_ = 0;
  size_t Head_ = 0;
};

} // namespace CodeEmitter
