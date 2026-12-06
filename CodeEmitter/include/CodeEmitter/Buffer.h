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

  void EmitULEB128(uint64_t V) {
    do {
      uint8_t Byte = V & 0x7F;
      V >>= 7;
      if (V != 0) {
        Byte |= 0x80;
      }
      Data.push_back(Byte);
    } while (V != 0);
  }

  void EmitSLEB128(int64_t V) {
    // Canonical signed LEB128 (fits in 64 bits, loop terminates on sign bits).
    for (;;) {
      uint8_t Byte = V & 0x7F;
      V >>= 7; // Arithmetic shift; implementation-defined pre-C++20 but fine on our targets.
      bool SignBitSet = (Byte & 0x40) != 0;
      if ((V == 0 && !SignBitSet) || (V == -1 && SignBitSet)) {
        Data.push_back(Byte);
        return;
      }
      Data.push_back(Byte | 0x80);
    }
  }

  void Append(void const* Ptr, size_t Size) {
    if (Size == 0 || Ptr == nullptr) {
      return;
    }
    Data.resize(Data.size() + Size);
    memcpy(&Data[Data.size() - Size], Ptr, Size);
  }

  void Append(CodeBuffer const& Other) {
    Append(Other.Data.data(), Other.Data.size());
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
