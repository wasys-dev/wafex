// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
constexpr char SuccessToken[] = "LIBZ_DEFLATE_PENDING_OK\n";

int Fail(int Code, z_stream* Deflater = nullptr, z_stream* Inflater = nullptr) {
  if (Deflater && Deflater->state) {
    (void)::deflateEnd(Deflater);
  }
  if (Inflater && Inflater->state) {
    (void)::inflateEnd(Inflater);
  }
  std::fprintf(stderr, "deflatePending test failed: %d\n", Code);
  return Code;
}

std::size_t Produced(const z_stream& Stream, uInt Before) {
  return static_cast<std::size_t>(Before - Stream.avail_out);
}
} // namespace

int main() {
  static_assert(sizeof(unsigned) == sizeof(uint32_t));
  static_assert(sizeof(int) == sizeof(int32_t));

  unsigned Pending = UINT32_C(0x76543210);
  int Bits = -17;
  z_stream Invalid {};
  if (::deflatePending(Z_NULL, &Pending, &Bits) != Z_STREAM_ERROR ||
      Pending != UINT32_C(0x76543210) || Bits != -17 ||
      ::deflatePending(&Invalid, &Pending, &Bits) != Z_STREAM_ERROR ||
      Pending != UINT32_C(0x76543210) || Bits != -17) {
    return Fail(1);
  }

  constexpr std::size_t PlainLength = 32768;
  std::vector<Bytef> Plain(PlainLength);
  uint32_t State = UINT32_C(0x517cc1b7);
  for (Bytef& Byte : Plain) {
    State = State * UINT32_C(1664525) + UINT32_C(1013904223);
    Byte = static_cast<Bytef>(State >> 24);
  }

  z_stream Deflater {};
  if (::deflateInit(&Deflater, Z_DEFAULT_COMPRESSION) != Z_OK) {
    return Fail(2, &Deflater);
  }

  Pending = UINT32_C(0x76543210);
  Bits = -17;
  if (::deflatePending(&Deflater, &Pending, &Bits) != Z_OK || Pending != 0 || Bits != 0) {
    return Fail(3, &Deflater);
  }

  Deflater.next_in = Plain.data();
  Deflater.avail_in = static_cast<uInt>(Plain.size());
  Bytef FirstByte {};
  Deflater.next_out = &FirstByte;
  Deflater.avail_out = 1;
  const int FirstResult = ::deflate(&Deflater, Z_NO_FLUSH);
  if (FirstResult != Z_OK && FirstResult != Z_BUF_ERROR) {
    return Fail(4, &Deflater);
  }
  const std::size_t FirstProduced = Produced(Deflater, 1);

  if (::deflatePending(&Deflater, &Pending, &Bits) != Z_OK ||
      (Pending == 0 && Bits == 0) || Bits < 0 || Bits > 7) {
    return Fail(5, &Deflater);
  }
  const unsigned ExpectedPending = Pending;
  const int ExpectedBits = Bits;

  int BitsOnly = -1;
  if (::deflatePending(&Deflater, Z_NULL, &BitsOnly) != Z_OK || BitsOnly != ExpectedBits) {
    return Fail(6, &Deflater);
  }
  unsigned PendingOnly = UINT32_C(0xffffffff);
  if (::deflatePending(&Deflater, &PendingOnly, Z_NULL) != Z_OK ||
      PendingOnly != ExpectedPending) {
    return Fail(7, &Deflater);
  }
  if (::deflatePending(&Deflater, Z_NULL, Z_NULL) != Z_OK) {
    return Fail(8, &Deflater);
  }

  std::vector<Bytef> Compressed(Plain.size() * 2 + 4096);
  std::size_t CompressedLength {};
  if (FirstProduced != 0) {
    Compressed[CompressedLength++] = FirstByte;
  }

  int Result = Z_OK;
  for (unsigned Attempt = 0; Attempt < 16 && Result != Z_STREAM_END; ++Attempt) {
    if (CompressedLength >= Compressed.size()) {
      return Fail(9, &Deflater);
    }
    const uInt Capacity = static_cast<uInt>(Compressed.size() - CompressedLength);
    Deflater.next_out = Compressed.data() + CompressedLength;
    Deflater.avail_out = Capacity;
    Result = ::deflate(&Deflater, Z_FINISH);
    CompressedLength += Produced(Deflater, Capacity);
    if (Result != Z_OK && Result != Z_STREAM_END) {
      return Fail(10, &Deflater);
    }
  }
  if (Result != Z_STREAM_END || Deflater.avail_in != 0 ||
      ::deflateEnd(&Deflater) != Z_OK) {
    return Fail(11, &Deflater);
  }

  z_stream Inflater {};
  if (::inflateInit(&Inflater) != Z_OK) {
    return Fail(12, nullptr, &Inflater);
  }
  std::vector<Bytef> Restored(Plain.size());
  Inflater.next_in = Compressed.data();
  Inflater.avail_in = static_cast<uInt>(CompressedLength);
  Inflater.next_out = Restored.data();
  Inflater.avail_out = static_cast<uInt>(Restored.size());
  const int InflateResult = ::inflate(&Inflater, Z_FINISH);
  const bool Correct = InflateResult == Z_STREAM_END && Inflater.total_in == CompressedLength &&
                       Inflater.total_out == Plain.size() && Restored == Plain;
  if (::inflateEnd(&Inflater) != Z_OK || !Correct) {
    return Fail(13);
  }

  if (std::fwrite(SuccessToken, 1, sizeof(SuccessToken) - 1, stdout) != sizeof(SuccessToken) - 1) {
    return 14;
  }
  return 0;
}
