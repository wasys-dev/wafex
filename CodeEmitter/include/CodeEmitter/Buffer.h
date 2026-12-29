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
#include <cstdlib>
#include <cstring>
#include <limits>

namespace CodeEmitter {

class CodeBuffer {
public:
  CodeBuffer() = default;

  ~CodeBuffer() {
    std::free(Buf);
  }

  CodeBuffer(const CodeBuffer& Other) {
    if (Other.Len != 0) {
      Buf = static_cast<uint8_t*>(std::malloc(Other.Len));
      if (!Buf) {
        std::abort();
      }
      memcpy(Buf, Other.Buf, Other.Len);
      Len = Other.Len;
      Cap = Other.Len;
    }
  }

  CodeBuffer& operator=(const CodeBuffer& Other) {
    if (this != &Other) {
      if (Other.Len == 0) {
        Len = 0;
      } else {
        if (Other.Len > Cap) {
          uint8_t* NewBuf = static_cast<uint8_t*>(std::realloc(Buf, Other.Len));
          if (!NewBuf) {
            std::abort();
          }
          Buf = NewBuf;
          Cap = Other.Len;
        }
        memcpy(Buf, Other.Buf, Other.Len);
        Len = Other.Len;
      }
    }
    return *this;
  }

  CodeBuffer(CodeBuffer&& Other) noexcept
    : Buf(Other.Buf), Len(Other.Len), Cap(Other.Cap) {
    Other.Buf = nullptr;
    Other.Len = 0;
    Other.Cap = 0;
  }

  CodeBuffer& operator=(CodeBuffer&& Other) noexcept {
    if (this != &Other) {
      std::free(Buf);
      Buf = Other.Buf;
      Len = Other.Len;
      Cap = Other.Cap;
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
    return (static_cast<size_t>(64 - __builtin_clzll(V)) + 6u) / 7u;
  }

  void EmitULEB128(uint64_t V) {
    if (__builtin_expect(V < 0x80, 1)) {
      Emit8(static_cast<uint8_t>(V));
      return;
    }
    if (__builtin_expect(V < 0x4000, 1)) {
      EmitU8x2(static_cast<uint8_t>((V & 0x7Fu) | 0x80u), static_cast<uint8_t>(V >> 7));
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
    if (__builtin_expect(V < 0x4000, 1)) {
      if (__builtin_expect(Cap - Len < 3, 0)) {
        GrowSlow(3);
      }
      Buf[Len] = Op;
      Buf[Len + 1] = static_cast<uint8_t>((V & 0x7Fu) | 0x80u);
      Buf[Len + 2] = static_cast<uint8_t>(V >> 7);
      Len += 3;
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
      std::free(Buf);
      Buf = nullptr;
      Len = 0;
      Cap = 0;
    }
  }

  fextl::vector<uint8_t> TakeData() {
    fextl::vector<uint8_t> Out;
    if (Len != 0) {
      Out.resize(Len);
      memcpy(Out.data(), Buf, Len);
    }
    std::free(Buf);
    Buf = nullptr;
    Len = 0;
    Cap = 0;
    return Out;
  }

private:
  // Z2 W562: Use uninitialized realloc backing (eliminates memset(0) on every Reserve/GrowSlow).
  __attribute__((noinline)) void GrowSlow(size_t Need) {
    const size_t MaxSize = std::numeric_limits<size_t>::max() / 2;
    size_t NewCap = MaxSize;
    if (__builtin_expect(Need <= MaxSize - Len, 1)) {
      const size_t Required = Len + Need;
      const size_t Doubled = Cap <= MaxSize / 2 ? Cap * 2 : MaxSize;
      NewCap = Doubled > Required ? Doubled : Required;
      if (NewCap < 256 && MaxSize >= 256) {
        NewCap = 256;
      }
    }
    uint8_t* NewBuf = static_cast<uint8_t*>(std::realloc(Buf, NewCap));
    if (__builtin_expect(!NewBuf, 0)) {
      std::abort();
    }
    Buf = NewBuf;
    Cap = NewCap;
  }

  uint8_t* Buf = nullptr;
  size_t Len = 0;
  size_t Cap = 0;
};

} // namespace CodeEmitter
