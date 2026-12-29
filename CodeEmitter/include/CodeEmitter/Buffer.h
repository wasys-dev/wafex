// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Growable byte buffer with inline LEB128 emission. Hot path is append-only
writes into a reserved vector, matching the low-branch/low-overhead philosophy
of FEX's CodeEmitter Buffer.
$end_info$
*/

#pragma once

#include <FEXCore/fextl/vector.h>

#include <cstdint>
#include <cstring>
#include <limits>

namespace CodeEmitter {

class CodeBuffer {
public:
  CodeBuffer() = default;

  CodeBuffer(const CodeBuffer& Other) {
    if (Other.Len != 0) {
      Data.assign(Other.Buf, Other.Buf + Other.Len);
      Buf = Data.data();
      Len = Other.Len;
      Cap = Data.size();
    }
  }

  CodeBuffer& operator=(const CodeBuffer& Other) {
    if (this != &Other) {
      if (Other.Len == 0) {
        Len = 0;
      } else {
        Data.assign(Other.Buf, Other.Buf + Other.Len);
        Buf = Data.data();
        Len = Other.Len;
        Cap = Data.size();
      }
    }
    return *this;
  }

  CodeBuffer(CodeBuffer&& Other) noexcept
    : Data(std::move(Other.Data)), Buf(Data.data()), Len(Other.Len), Cap(Data.size()) {
    Other.Buf = nullptr;
    Other.Len = 0;
    Other.Cap = 0;
  }

  CodeBuffer& operator=(CodeBuffer&& Other) noexcept {
    if (this != &Other) {
      Data = std::move(Other.Data);
      Buf = Data.data();
      Len = Other.Len;
      Cap = Data.size();
      Other.Buf = nullptr;
      Other.Len = 0;
      Other.Cap = 0;
    }
    return *this;
  }

  void Reserve(size_t Size) {
    if (__builtin_expect(Size > Cap - Len, 0)) {
      GrowSlow(Size);
    }
  }

  void Emit8(uint8_t V) {
    if (__builtin_expect(Cap - Len < 1, 0)) {
      GrowSlow(1);
    }
    Buf[Len++] = V;
  }

  void EmitU8x2(uint8_t A, uint8_t B) {
    if (__builtin_expect(Cap - Len < 2, 0)) {
      GrowSlow(2);
    }
    Buf[Len] = A;
    Buf[Len + 1] = B;
    Len += 2;
  }

  void Emit16(uint16_t V) {
    if (__builtin_expect(Cap - Len < 2, 0)) {
      GrowSlow(2);
    }
    memcpy(Buf + Len, &V, 2);
    Len += 2;
  }

  void Emit32(uint32_t V) {
    if (__builtin_expect(Cap - Len < 4, 0)) {
      GrowSlow(4);
    }
    memcpy(Buf + Len, &V, 4);
    Len += 4;
  }

  void Emit64(uint64_t V) {
    if (__builtin_expect(Cap - Len < 8, 0)) {
      GrowSlow(8);
    }
    memcpy(Buf + Len, &V, 8);
    Len += 8;
  }

  void EmitOpcodeAnd32(uint8_t Op, uint32_t V) {
    if (__builtin_expect(Cap - Len < 5, 0)) {
      GrowSlow(5);
    }
    Buf[Len] = Op;
    memcpy(Buf + Len + 1, &V, 4);
    Len += 5;
  }

  void EmitOpcodeAnd64(uint8_t Op, uint64_t V) {
    if (__builtin_expect(Cap - Len < 9, 0)) {
      GrowSlow(9);
    }
    Buf[Len] = Op;
    memcpy(Buf + Len + 1, &V, 8);
    Len += 9;
  }

  static size_t ULEB128Size(uint64_t V) noexcept {
    if (__builtin_expect(V < 0x80, 1)) {
      return 1;
    }
    size_t N = 0;
    do {
      V >>= 7;
      ++N;
    } while (V != 0);
    return N;
  }

  void EmitULEB128(uint64_t V) {
    if (__builtin_expect(V < 0x80, 1)) {
      Emit8(static_cast<uint8_t>(V));
      return;
    }
    if (__builtin_expect(Cap - Len < 10, 0)) {
      GrowSlow(10);
    }
    uint8_t* Out = Buf + Len;
    size_t N = 0;
    do {
      uint8_t Byte = V & 0x7F;
      V >>= 7;
      if (V != 0) {
        Byte |= 0x80;
      }
      Out[N++] = Byte;
    } while (V != 0);
    Len += N;
  }

  void EmitMemArg(uint32_t AlignLog2, uint64_t Offset) {
    if (__builtin_expect(AlignLog2 < 0x80u && Offset < 0x80u, 1)) {
      EmitU8x2(static_cast<uint8_t>(AlignLog2), static_cast<uint8_t>(Offset));
      return;
    }
    if (__builtin_expect(AlignLog2 < 0x80u, 1)) {
      if (__builtin_expect(Cap - Len < 11, 0)) {
        GrowSlow(11);
      }
      uint8_t* Out = Buf + Len;
      Out[0] = static_cast<uint8_t>(AlignLog2);
      size_t N = 1;
      uint64_t V = Offset;
      do {
        uint8_t Byte = static_cast<uint8_t>(V & 0x7Fu);
        V >>= 7;
        if (V != 0) {
          Byte |= 0x80u;
        }
        Out[N++] = Byte;
      } while (V != 0);
      Len += N;
      return;
    }
    EmitULEB128(AlignLog2);
    EmitULEB128(Offset);
  }

  void EmitOpcodeAndMemArg(uint8_t Op, uint32_t AlignLog2, uint64_t Offset) {
    if (__builtin_expect(AlignLog2 < 0x80u && Offset < 0x80u, 1)) {
      if (__builtin_expect(Cap - Len < 3, 0)) {
        GrowSlow(3);
      }
      Buf[Len] = Op;
      Buf[Len + 1] = static_cast<uint8_t>(AlignLog2);
      Buf[Len + 2] = static_cast<uint8_t>(Offset);
      Len += 3;
      return;
    }
    if (__builtin_expect(AlignLog2 < 0x80u, 1)) {
      if (__builtin_expect(Cap - Len < 12, 0)) {
        GrowSlow(12);
      }
      uint8_t* Out = Buf + Len;
      Out[0] = Op;
      Out[1] = static_cast<uint8_t>(AlignLog2);
      size_t N = 2;
      uint64_t V = Offset;
      do {
        uint8_t Byte = static_cast<uint8_t>(V & 0x7Fu);
        V >>= 7;
        if (V != 0) {
          Byte |= 0x80u;
        }
        Out[N++] = Byte;
      } while (V != 0);
      Len += N;
      return;
    }
    Emit8(Op);
    EmitULEB128(AlignLog2);
    EmitULEB128(Offset);
  }

  void EmitOpcodeAndULEB128(uint8_t Op, uint64_t V) {
    if (__builtin_expect(V < 0x80, 1)) {
      EmitU8x2(Op, static_cast<uint8_t>(V));
      return;
    }
    if (__builtin_expect(Cap - Len < 11, 0)) {
      GrowSlow(11);
    }
    uint8_t* Out = Buf + Len;
    Out[0] = Op;
    size_t N = 1;
    do {
      uint8_t Byte = V & 0x7F;
      V >>= 7;
      if (V != 0) {
        Byte |= 0x80;
      }
      Out[N++] = Byte;
    } while (V != 0);
    Len += N;
  }

  void EmitSLEB128(int64_t V) {
    if (__builtin_expect(V >= -64 && V <= 63, 1)) {
      Emit8(static_cast<uint8_t>(V & 0x7F));
      return;
    }
    if (__builtin_expect(Cap - Len < 10, 0)) {
      GrowSlow(10);
    }
    uint8_t* Out = Buf + Len;
    size_t N = 0;
    // Canonical signed LEB128 (fits in 64 bits, loop terminates on sign bits).
    for (;;) {
      uint8_t Byte = V & 0x7F;
      V >>= 7; // Arithmetic shift; implementation-defined pre-C++20 but fine on our targets.
      bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        Out[N++] = Byte;
        Len += N;
        return;
      }
      Out[N++] = Byte | 0x80;
    }
  }

  void EmitOpcodeAndSLEB128(uint8_t Op, int64_t V) {
    if (__builtin_expect(V >= -64 && V <= 63, 1)) {
      EmitU8x2(Op, static_cast<uint8_t>(V & 0x7F));
      return;
    }
    if (__builtin_expect(Cap - Len < 11, 0)) {
      GrowSlow(11);
    }
    uint8_t* Out = Buf + Len;
    Out[0] = Op;
    size_t N = 1;
    for (;;) {
      uint8_t Byte = V & 0x7F;
      V >>= 7;
      bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        Out[N++] = Byte;
        Len += N;
        return;
      }
      Out[N++] = Byte | 0x80;
    }
  }

  void Append(void const* Ptr, size_t Size) {
    if (Size == 0 || Ptr == nullptr) {
      return;
    }
    if (__builtin_expect(Size > Cap - Len, 0)) {
      GrowSlow(Size);
    }
    memcpy(Buf + Len, Ptr, Size);
    Len += Size;
  }

  void Append(CodeBuffer const& Other) {
    Append(Other.Buf, Other.Len);
  }

  void Prepend(void const* Ptr, size_t Size) {
    if (Size == 0 || Ptr == nullptr) {
      return;
    }
    if (__builtin_expect(Size > Cap - Len, 0)) {
      GrowSlow(Size);
    }
    if (Len != 0) {
      memmove(Buf + Size, Buf, Len);
    }
    memcpy(Buf, Ptr, Size);
    Len += Size;
  }

  size_t Capacity() const {
    return Cap;
  }

  size_t Size() const {
    return Len;
  }

  uint8_t const* Ptr() const {
    return Buf;
  }

  void PatchByte(size_t Offset, uint8_t V) {
    if (Offset < Len) {
      Buf[Offset] = V;
    }
  }

  void Truncate(size_t NewSize) {
    if (NewSize < Len) {
      Len = NewSize;
    }
  }

  void Clear() {
    Len = 0;
  }

  void ShrinkIfExceeds(size_t MaxCap) {
    if (__builtin_expect(Cap > MaxCap, 0)) {
      fextl::vector<uint8_t>().swap(Data);
      Buf = nullptr;
      Len = 0;
      Cap = 0;
    }
  }

  fextl::vector<uint8_t> TakeData() {
    Data.resize(Len);
    Buf = nullptr;
    Len = 0;
    Cap = 0;
    return std::move(Data);
  }

private:
  __attribute__((noinline)) void GrowSlow(size_t Need) {
    const size_t MaxSize = Data.max_size();
    if (__builtin_expect(Need > MaxSize - Len, 0)) {
      Data.resize(MaxSize);
    } else {
      const size_t Required = Len + Need;
      const size_t Doubled = Cap <= MaxSize / 2 ? Cap * 2 : MaxSize;
      size_t NewCap = Doubled > Required ? Doubled : Required;
      if (NewCap < 64 && MaxSize >= 64) {
        NewCap = 64;
      }
      Data.resize(NewCap);
    }
    Buf = Data.data();
    Cap = Data.size();
  }

  fextl::vector<uint8_t> Data;
  uint8_t* Buf = nullptr;
  size_t Len = 0;
  size_t Cap = 0;
};

} // namespace CodeEmitter
