// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: Growable byte buffer with inline LEB128 emission. Hot path is append-only
raw-pointer writes into a reserved buffer, avoiding std::vector resize/push_back
overhead and zero-fills on hot Wasm emission.
$end_info$
*/

#pragma once

#include <FEXCore/fextl/vector.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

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
      if (Buf == nullptr) {
        std::abort();
      }
      std::memcpy(Buf, Other.Buf, Other.Len);
      Len = Other.Len;
      Cap = Other.Len;
    }
  }

  CodeBuffer& operator=(const CodeBuffer& Other) {
    if (this == &Other) {
      return *this;
    }
    Len = 0;
    if (Other.Len != 0) {
      if (Other.Len > Cap) {
        std::free(Buf);
        Buf = static_cast<uint8_t*>(std::malloc(Other.Len));
        if (Buf == nullptr) {
          std::abort();
        }
        Cap = Other.Len;
      }
      std::memcpy(Buf, Other.Buf, Other.Len);
      Len = Other.Len;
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
    if (this == &Other) {
      return *this;
    }
    std::free(Buf);
    Buf = Other.Buf;
    Len = Other.Len;
    Cap = Other.Cap;
    Other.Buf = nullptr;
    Other.Len = 0;
    Other.Cap = 0;
    return *this;
  }

  void Reserve(size_t Size) {
    constexpr size_t MaxSize = std::numeric_limits<size_t>::max();
    if (Size > MaxSize - Len) {
      std::abort();
    }
    const size_t Needed = Len + Size;
    if (Needed > Cap) {
      GrowTo(Needed);
    }
  }

  void Emit8(uint8_t V) {
    if (__builtin_expect(Len < Cap, 1)) {
      Buf[Len++] = V;
      return;
    }
    GrowForAppend(1);
    Buf[Len++] = V;
  }

  void Emit16(uint16_t V) {
    EnsureFree(2);
    std::memcpy(Buf + Len, &V, 2);
    Len += 2;
  }

  void Emit32(uint32_t V) {
    EnsureFree(4);
    std::memcpy(Buf + Len, &V, 4);
    Len += 4;
  }

  void Emit64(uint64_t V) {
    EnsureFree(8);
    std::memcpy(Buf + Len, &V, 8);
    Len += 8;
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
    if (__builtin_expect(V < 0x80 && Len < Cap, 1)) {
      Buf[Len++] = static_cast<uint8_t>(V);
      return;
    }
    EmitULEB128Slow(V);
  }

  void EmitOpcodeAndULEB128(uint8_t Op, uint64_t V) {
    if (__builtin_expect(V < 0x80 && Len + 2 <= Cap, 1)) {
      Buf[Len] = Op;
      Buf[Len + 1] = static_cast<uint8_t>(V);
      Len += 2;
      return;
    }
    EmitOpcodeAndULEB128Slow(Op, V);
  }

  void EmitSLEB128(int64_t V) {
    if (__builtin_expect(V >= -64 && V <= 63 && Len < Cap, 1)) {
      Buf[Len++] = static_cast<uint8_t>(V & 0x7F);
      return;
    }
    EmitSLEB128Slow(V);
  }

  void EmitOpcodeAndSLEB128(uint8_t Op, int64_t V) {
    if (__builtin_expect(V >= -64 && V <= 63 && Len + 2 <= Cap, 1)) {
      Buf[Len] = Op;
      Buf[Len + 1] = static_cast<uint8_t>(V & 0x7F);
      Len += 2;
      return;
    }
    EmitOpcodeAndSLEB128Slow(Op, V);
  }

  void Append(void const* Ptr, size_t Size) {
    if (__builtin_expect(Size == 0 || Ptr == nullptr, 0)) {
      return;
    }
    EnsureFree(Size);
    std::memcpy(Buf + Len, Ptr, Size);
    Len += Size;
  }

  void Append(CodeBuffer const& Other) {
    Append(Other.Buf, Other.Len);
  }

  size_t Size() const noexcept {
    return Len;
  }

  uint8_t const* Ptr() const noexcept {
    return Buf;
  }

  void PatchByte(size_t Offset, uint8_t V) noexcept {
    if (Offset < Len) {
      Buf[Offset] = V;
    }
  }

  void Truncate(size_t NewSize) noexcept {
    if (NewSize < Len) {
      Len = NewSize;
    }
  }

  void Clear() noexcept {
    Len = 0;
  }

  fextl::vector<uint8_t> TakeData() {
    fextl::vector<uint8_t> Out;
    if (Len != 0) {
      Out.assign(Buf, Buf + Len);
      Len = 0;
    }
    return Out;
  }

private:
  void EnsureFree(size_t N) {
    if (__builtin_expect(N <= Cap - Len, 1)) {
      return;
    }
    GrowForAppend(N);
  }

  __attribute__((noinline)) void GrowForAppend(size_t Extra) {
    constexpr size_t MaxSize = std::numeric_limits<size_t>::max();
    if (Extra > MaxSize - Len) {
      std::abort();
    }
    GrowTo(Len + Extra);
  }

  __attribute__((noinline)) void GrowTo(size_t MinCap) {
    size_t NewCap = Cap == 0 ? size_t {256} : Cap;
    while (NewCap < MinCap) {
      if (NewCap > std::numeric_limits<size_t>::max() / 2) {
        NewCap = MinCap;
        break;
      }
      NewCap *= 2;
    }
    uint8_t* NewBuf = static_cast<uint8_t*>(std::realloc(Buf, NewCap));
    if (NewBuf == nullptr) {
      std::abort();
    }
    Buf = NewBuf;
    Cap = NewCap;
  }

  __attribute__((noinline)) void EmitULEB128Slow(uint64_t V) {
    EnsureFree(10);
    uint8_t* Out = Buf + Len;
    do {
      uint8_t Byte = static_cast<uint8_t>(V & 0x7F);
      V >>= 7;
      if (V != 0) {
        Byte |= 0x80;
      }
      *Out++ = Byte;
    } while (V != 0);
    Len = static_cast<size_t>(Out - Buf);
  }

  __attribute__((noinline)) void EmitOpcodeAndULEB128Slow(uint8_t Op, uint64_t V) {
    EnsureFree(11);
    uint8_t* Out = Buf + Len;
    *Out++ = Op;
    do {
      uint8_t Byte = static_cast<uint8_t>(V & 0x7F);
      V >>= 7;
      if (V != 0) {
        Byte |= 0x80;
      }
      *Out++ = Byte;
    } while (V != 0);
    Len = static_cast<size_t>(Out - Buf);
  }

  __attribute__((noinline)) void EmitSLEB128Slow(int64_t V) {
    EnsureFree(10);
    uint8_t* Out = Buf + Len;
    for (;;) {
      uint8_t Byte = static_cast<uint8_t>(V & 0x7F);
      V >>= 7;
      const bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        *Out++ = Byte;
        Len = static_cast<size_t>(Out - Buf);
        return;
      }
      *Out++ = static_cast<uint8_t>(Byte | 0x80);
    }
  }

  __attribute__((noinline)) void EmitOpcodeAndSLEB128Slow(uint8_t Op, int64_t V) {
    EnsureFree(11);
    uint8_t* Out = Buf + Len;
    *Out++ = Op;
    for (;;) {
      uint8_t Byte = static_cast<uint8_t>(V & 0x7F);
      V >>= 7;
      const bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        *Out++ = Byte;
        Len = static_cast<size_t>(Out - Buf);
        return;
      }
      *Out++ = static_cast<uint8_t>(Byte | 0x80);
    }
  }

  uint8_t* Buf = nullptr;
  size_t Len = 0;
  size_t Cap = 0;
};

} // namespace CodeEmitter
