// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace {
constexpr char SuccessToken[] = "LIBZ_DEFLATE_BOUND_OK\n";

uLong ConservativeBound(uLong SourceLength) {
  const uLong FixedLength = SourceLength + (SourceLength >> 3) + (SourceLength >> 8) +
                            (SourceLength >> 9) + 4;
  const uLong StoredLength = SourceLength + (SourceLength >> 5) + (SourceLength >> 7) +
                             (SourceLength >> 11) + 7;
  return std::max(FixedLength, StoredLength) + 6;
}

int Fail(int Code, z_stream* Deflater = nullptr, z_stream* Inflater = nullptr) {
  if (Deflater && Deflater->state) {
    (void)::deflateEnd(Deflater);
  }
  if (Inflater && Inflater->state) {
    (void)::inflateEnd(Inflater);
  }
  std::fprintf(stderr, "deflateBound test failed: %d\n", Code);
  return Code;
}
} // namespace

int main() {
  static_assert(sizeof(uLong) == sizeof(uint64_t));
  static_assert(sizeof(uLong) == sizeof(std::size_t));

  constexpr uLong LargeSourceLength = (UINT64_C(1) << 32) + 17;
  if (::deflateBound(Z_NULL, LargeSourceLength) != ConservativeBound(LargeSourceLength)) {
    return Fail(1);
  }

  z_stream Invalid {};
  constexpr uLong SourceLength = 32768;
  const uLong NullBound = ::deflateBound(Z_NULL, SourceLength);
  if (NullBound != ConservativeBound(SourceLength) ||
      ::deflateBound(&Invalid, SourceLength) != NullBound) {
    return Fail(2);
  }

  std::vector<Bytef> Plain(SourceLength);
  uint32_t State = UINT32_C(0x9e3779b9);
  for (std::size_t Index = 0; Index < Plain.size(); ++Index) {
    State = State * UINT32_C(1103515245) + UINT32_C(12345);
    Plain[Index] = static_cast<Bytef>(State >> 24);
  }

  z_stream Deflater {};
  if (::deflateInit(&Deflater, Z_DEFAULT_COMPRESSION) != Z_OK) {
    return Fail(3, &Deflater);
  }
  const auto* OriginalNextIn = Deflater.next_in;
  const auto* OriginalNextOut = Deflater.next_out;
  const uInt OriginalAvailableIn = Deflater.avail_in;
  const uInt OriginalAvailableOut = Deflater.avail_out;
  const uLong OriginalTotalIn = Deflater.total_in;
  const uLong OriginalTotalOut = Deflater.total_out;
  const uLong Bound = ::deflateBound(&Deflater, SourceLength);
  const uLong ExpectedDefaultBound = SourceLength + (SourceLength >> 12) +
                                     (SourceLength >> 14) + (SourceLength >> 25) + 13;
  if (Bound != ExpectedDefaultBound || Deflater.next_in != OriginalNextIn ||
      Deflater.next_out != OriginalNextOut || Deflater.avail_in != OriginalAvailableIn ||
      Deflater.avail_out != OriginalAvailableOut || Deflater.total_in != OriginalTotalIn ||
      Deflater.total_out != OriginalTotalOut || Bound > std::numeric_limits<std::size_t>::max()) {
    return Fail(4, &Deflater);
  }

  std::vector<Bytef> Compressed(static_cast<std::size_t>(Bound));
  Deflater.next_in = Plain.data();
  Deflater.avail_in = static_cast<uInt>(Plain.size());
  Deflater.next_out = Compressed.data();
  Deflater.avail_out = static_cast<uInt>(Compressed.size());
  const int DeflateResult = ::deflate(&Deflater, Z_FINISH);
  const std::size_t CompressedLength = static_cast<std::size_t>(Deflater.total_out);
  if (DeflateResult != Z_STREAM_END || Deflater.avail_in != 0 ||
      Deflater.avail_out != Compressed.size() - CompressedLength ||
      ::deflateEnd(&Deflater) != Z_OK) {
    return Fail(5, &Deflater);
  }

  z_stream Inflater {};
  if (::inflateInit(&Inflater) != Z_OK) {
    return Fail(6, nullptr, &Inflater);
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
    return Fail(7);
  }

  if (std::fwrite(SuccessToken, 1, sizeof(SuccessToken) - 1, stdout) != sizeof(SuccessToken) - 1) {
    return 8;
  }
  return 0;
}
