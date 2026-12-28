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
  void Reserve(size_t Size) {
    const size_t CurrentSize = Data.size();
    const size_t MaxSize = Data.max_size();
    if (Size > MaxSize - CurrentSize) {
      Data.reserve(MaxSize);
      return;
    }
    Data.reserve(CurrentSize + Size);
  }

  void Emit8(uint8_t V) {
    Data.push_back(V);
  }

  void Emit16(uint16_t V) {
    Data.resize(Data.size() + 2);
    memcpy(&Data[Data.size() - 2], &V, 2);
  }

  void Emit32(uint32_t V) {
    Data.resize(Data.size() + 4);
    memcpy(&Data[Data.size() - 4], &V, 4);
  }

  void Emit64(uint64_t V) {
    Data.resize(Data.size() + 8);
    memcpy(&Data[Data.size() - 8], &V, 8);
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
      Data.push_back(static_cast<uint8_t>(V));
      return;
    }
    uint8_t Tmp[10];
    size_t N = 0;
    do {
      uint8_t Byte = V & 0x7F;
      V >>= 7;
      if (V != 0) {
        Byte |= 0x80;
      }
      Tmp[N++] = Byte;
    } while (V != 0);
    Append(Tmp, N);
  }

  void EmitMemArg(uint32_t AlignLog2, uint64_t Offset) {
    if (__builtin_expect(AlignLog2 < 0x80u && Offset < 0x80u, 1)) {
      const size_t Old = Data.size();
      if (__builtin_expect(Old + 2 <= Data.capacity(), 1)) {
        Data.resize(Old + 2);
        Data[Old] = static_cast<uint8_t>(AlignLog2);
        Data[Old + 1] = static_cast<uint8_t>(Offset);
        return;
      }
      const uint8_t Pair[2] = {static_cast<uint8_t>(AlignLog2), static_cast<uint8_t>(Offset)};
      Append(Pair, 2);
      return;
    }
    if (__builtin_expect(AlignLog2 < 0x80u, 1)) {
      uint8_t Tmp[11];
      Tmp[0] = static_cast<uint8_t>(AlignLog2);
      size_t N = 1;
      uint64_t V = Offset;
      do {
        uint8_t Byte = static_cast<uint8_t>(V & 0x7Fu);
        V >>= 7;
        if (V != 0) {
          Byte |= 0x80u;
        }
        Tmp[N++] = Byte;
      } while (V != 0);
      Append(Tmp, N);
      return;
    }
    EmitULEB128(AlignLog2);
    EmitULEB128(Offset);
  }

  void EmitOpcodeAndMemArg(uint8_t Op, uint32_t AlignLog2, uint64_t Offset) {
    if (__builtin_expect(AlignLog2 < 0x80u && Offset < 0x80u, 1)) {
      const size_t Old = Data.size();
      if (__builtin_expect(Old + 3 <= Data.capacity(), 1)) {
        Data.resize(Old + 3);
        Data[Old] = Op;
        Data[Old + 1] = static_cast<uint8_t>(AlignLog2);
        Data[Old + 2] = static_cast<uint8_t>(Offset);
        return;
      }
      const uint8_t Triple[3] = {Op, static_cast<uint8_t>(AlignLog2), static_cast<uint8_t>(Offset)};
      Append(Triple, 3);
      return;
    }
    if (__builtin_expect(AlignLog2 < 0x80u, 1)) {
      uint8_t Tmp[12];
      Tmp[0] = Op;
      Tmp[1] = static_cast<uint8_t>(AlignLog2);
      size_t N = 2;
      uint64_t V = Offset;
      do {
        uint8_t Byte = static_cast<uint8_t>(V & 0x7Fu);
        V >>= 7;
        if (V != 0) {
          Byte |= 0x80u;
        }
        Tmp[N++] = Byte;
      } while (V != 0);
      Append(Tmp, N);
      return;
    }
    Emit8(Op);
    EmitULEB128(AlignLog2);
    EmitULEB128(Offset);
  }

  void EmitOpcodeAndULEB128(uint8_t Op, uint64_t V) {
    if (__builtin_expect(V < 0x80, 1)) {
      const size_t Old = Data.size();
      if (__builtin_expect(Old + 2 <= Data.capacity(), 1)) {
        Data.resize(Old + 2);
        Data[Old] = Op;
        Data[Old + 1] = static_cast<uint8_t>(V);
      } else {
        const uint8_t Pair[2] = {Op, static_cast<uint8_t>(V)};
        Append(Pair, 2);
      }
      return;
    }
    uint8_t Tmp[11];
    Tmp[0] = Op;
    size_t N = 1;
    do {
      uint8_t Byte = V & 0x7F;
      V >>= 7;
      if (V != 0) {
        Byte |= 0x80;
      }
      Tmp[N++] = Byte;
    } while (V != 0);
    Append(Tmp, N);
  }

  void EmitSLEB128(int64_t V) {
    if (__builtin_expect(V >= -64 && V <= 63, 1)) {
      Data.push_back(static_cast<uint8_t>(V & 0x7F));
      return;
    }
    uint8_t Tmp[10];
    size_t N = 0;
    // Canonical signed LEB128 (fits in 64 bits, loop terminates on sign bits).
    for (;;) {
      uint8_t Byte = V & 0x7F;
      V >>= 7; // Arithmetic shift; implementation-defined pre-C++20 but fine on our targets.
      bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        Tmp[N++] = Byte;
        Append(Tmp, N);
        return;
      }
      Tmp[N++] = Byte | 0x80;
    }
  }

  void EmitOpcodeAndSLEB128(uint8_t Op, int64_t V) {
    if (__builtin_expect(V >= -64 && V <= 63, 1)) {
      const size_t Old = Data.size();
      if (__builtin_expect(Old + 2 <= Data.capacity(), 1)) {
        Data.resize(Old + 2);
        Data[Old] = Op;
        Data[Old + 1] = static_cast<uint8_t>(V & 0x7F);
      } else {
        const uint8_t Pair[2] = {Op, static_cast<uint8_t>(V & 0x7F)};
        Append(Pair, 2);
      }
      return;
    }
    uint8_t Tmp[11];
    Tmp[0] = Op;
    size_t N = 1;
    for (;;) {
      uint8_t Byte = V & 0x7F;
      V >>= 7;
      bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        Tmp[N++] = Byte;
        Append(Tmp, N);
        return;
      }
      Tmp[N++] = Byte | 0x80;
    }
  }

  void Append(void const* Ptr, size_t Size) {
    if (Size == 0 || Ptr == nullptr) {
      return;
    }
    const size_t Old = Data.size();
    Data.resize(Old + Size);
    memcpy(Data.data() + Old, Ptr, Size);
  }

  void Append(CodeBuffer const& Other) {
    Append(Other.Data.data(), Other.Data.size());
  }

  void Prepend(void const* Ptr, size_t Size) {
    if (Size == 0 || Ptr == nullptr) {
      return;
    }
    const size_t Old = Data.size();
    Data.resize(Old + Size);
    if (Old != 0) {
      memmove(Data.data() + Size, Data.data(), Old);
    }
    memcpy(Data.data(), Ptr, Size);
  }

  size_t Capacity() const {
    return Data.capacity();
  }

  size_t Size() const {
    return Data.size();
  }

  uint8_t const* Ptr() const {
    return Data.data();
  }

  void PatchByte(size_t Offset, uint8_t V) {
    if (Offset < Data.size()) {
      Data[Offset] = V;
    }
  }

  void Truncate(size_t NewSize) {
    if (NewSize < Data.size()) {
      Data.resize(NewSize);
    }
  }

  void Clear() {
    Data.clear();
  }

  fextl::vector<uint8_t> TakeData() {
    return std::move(Data);
  }

private:
  fextl::vector<uint8_t> Data;
};

} // namespace CodeEmitter
