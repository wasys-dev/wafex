// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
constexpr char SuccessToken[] = "LIBZ_DEFLATE_PARAMS_OK\n";

int Fail(int Code, z_stream* Deflater = nullptr, z_stream* Inflater = nullptr) {
  if (Deflater && Deflater->state) {
    (void)::deflateEnd(Deflater);
  }
  if (Inflater && Inflater->state) {
    (void)::inflateEnd(Inflater);
  }
  std::fprintf(stderr, "deflateParams test failed: %d\n", Code);
  return Code;
}

std::size_t Produced(const z_stream& Stream, uInt Before) {
  return static_cast<std::size_t>(Before - Stream.avail_out);
}

bool CompressForTune(const std::vector<Bytef>& Plain, bool Tune, std::vector<Bytef>& Compressed) {
  z_stream Stream {};
  if (::deflateInit(&Stream, Z_DEFAULT_COMPRESSION) != Z_OK) {
    return false;
  }
  constexpr uInt PrefixSize = 64;
  Stream.next_in = const_cast<Bytef*>(Plain.data());
  Stream.avail_in = PrefixSize;
  Stream.next_out = Compressed.data();
  Stream.avail_out = static_cast<uInt>(Compressed.size());
  bool Correct = ::deflate(&Stream, Z_SYNC_FLUSH) == Z_OK &&
                 Stream.avail_in == 0 && Stream.total_out != 0;
  if (Correct && Tune) {
    const z_stream Saved = Stream;
    auto* Inaccessible = reinterpret_cast<Bytef*>(uintptr_t {1});
    Stream.next_in = Inaccessible;
    Stream.next_out = Inaccessible;
    Stream.avail_in = 7;
    Stream.avail_out = 9;
    errno = EDOM;
    Correct = ::deflateTune(&Stream, -1, -2, -3, -4) == Z_OK &&
              ::deflateTune(&Stream, 1, 1, 3, 1) == Z_OK && errno == EDOM &&
              Stream.next_in == Inaccessible && Stream.avail_in == 7 &&
              Stream.next_out == Inaccessible && Stream.avail_out == 9 &&
              Stream.total_in == Saved.total_in && Stream.total_out == Saved.total_out &&
              Stream.msg == Saved.msg && Stream.state == Saved.state;
    Stream.next_out = Saved.next_out;
    Stream.avail_out = Saved.avail_out;
  }
  if (Correct) {
    Stream.next_in = const_cast<Bytef*>(Plain.data() + PrefixSize);
    Stream.avail_in = static_cast<uInt>(Plain.size() - PrefixSize);
    Correct = ::deflate(&Stream, Z_FINISH) == Z_STREAM_END && Stream.total_in == Plain.size();
  }
  const uLong CompressedLength = Stream.total_out;
  const int End = ::deflateEnd(&Stream);
  if (!Correct || End != Z_OK || ::deflateTune(&Stream, 1, 1, 3, 1) != Z_STREAM_ERROR) {
    return false;
  }
  Compressed.resize(CompressedLength);
  return true;
}

bool CheckDeflateTune() {
  errno = EDOM;
  if (::deflateTune(nullptr, 1, 1, 3, 1) != Z_STREAM_ERROR || errno != EDOM) {
    return false;
  }
  // Many records share a short prefix. Changing match-search depth should
  // change the compressed bytes while preserving the decoded payload.
  constexpr std::size_t RecordSize = 13;
  std::vector<Bytef> Plain(1024 * RecordSize);
  for (std::size_t Offset = 0; Offset < Plain.size(); Offset += RecordSize) {
    std::memcpy(Plain.data() + Offset, "ABC", 3);
    const std::size_t Pattern = (Offset / RecordSize) % 7;
    for (std::size_t Index = 3; Index < RecordSize; ++Index) {
      Plain[Offset + Index] = static_cast<Bytef>(Pattern * RecordSize + Index);
    }
  }
  std::vector<Bytef> Baseline(Plain.size() * 2);
  std::vector<Bytef> Tuned(Baseline.size());
  if (!CompressForTune(Plain, false, Baseline) || !CompressForTune(Plain, true, Tuned) ||
      Baseline == Tuned) {
    return false;
  }
  std::vector<Bytef> Decoded(Plain.size());
  for (const auto* Compressed : {&Baseline, &Tuned}) {
    uLongf Length = Decoded.size();
    if (::uncompress(Decoded.data(), &Length, Compressed->data(), Compressed->size()) != Z_OK ||
        Length != Plain.size() || Decoded != Plain) {
      return false;
    }
  }
  return true;
}
} // namespace

int main() {
  constexpr std::size_t FirstLength = 32768;
  constexpr std::size_t SecondLength = 8193;
  std::vector<Bytef> Plain(FirstLength + SecondLength);
  uint32_t State = UINT32_C(0x12345678);
  for (std::size_t Index = 0; Index < Plain.size(); ++Index) {
    State = State * UINT32_C(1664525) + UINT32_C(1013904223);
    Plain[Index] = static_cast<Bytef>(State >> 24);
  }

  std::vector<Bytef> Compressed(Plain.size() * 2 + 4096);
  z_stream Deflater {};
  if (::deflateInit(&Deflater, Z_BEST_COMPRESSION) != Z_OK) {
    return Fail(1, &Deflater);
  }

  // Invalid parameters are rejected before zlib touches either nested buffer.
  Deflater.next_in = reinterpret_cast<Bytef*>(uintptr_t {1});
  Deflater.avail_in = 7;
  Deflater.next_out = reinterpret_cast<Bytef*>(uintptr_t {1});
  Deflater.avail_out = 9;
  if (::deflateParams(&Deflater, Z_BEST_COMPRESSION - 1, Z_DEFAULT_STRATEGY) != Z_OK ||
      Deflater.next_in != reinterpret_cast<Bytef*>(uintptr_t {1}) ||
      Deflater.avail_in != 7 ||
      Deflater.next_out != reinterpret_cast<Bytef*>(uintptr_t {1}) ||
      Deflater.avail_out != 9 ||
      ::deflateParams(&Deflater, 10, Z_DEFAULT_STRATEGY) != Z_STREAM_ERROR ||
      ::deflateParams(&Deflater, Z_BEST_SPEED, Z_FIXED + 1) != Z_STREAM_ERROR ||
      Deflater.next_in != reinterpret_cast<Bytef*>(uintptr_t {1}) ||
      Deflater.avail_in != 7 ||
      Deflater.next_out != reinterpret_cast<Bytef*>(uintptr_t {1}) ||
      Deflater.avail_out != 9) {
    return Fail(2, &Deflater);
  }

  Deflater.next_in = Plain.data();
  Deflater.avail_in = static_cast<uInt>(FirstLength);
  Deflater.next_out = Compressed.data();
  Deflater.avail_out = 1;
  int Result = ::deflate(&Deflater, Z_NO_FLUSH);
  if (Result != Z_OK) {
    return Fail(3, &Deflater);
  }
  std::size_t CompressedLength = Produced(Deflater, 1);
  if (Deflater.avail_in == 0) {
    return Fail(4, &Deflater);
  }

  // Changing levels within zlib's slow-compression class does not flush the
  // pending block. The stream's non-NULL nested pointers are deliberately
  // inaccessible here and must remain untouched.
  const Bytef* SavedInput = Deflater.next_in;
  const uInt SavedInputAvailable = Deflater.avail_in;
  Deflater.next_in = reinterpret_cast<Bytef*>(uintptr_t {1});
  Deflater.avail_in = SavedInputAvailable;
  Deflater.next_out = reinterpret_cast<Bytef*>(uintptr_t {1});
  Deflater.avail_out = 9;
  if (::deflateParams(&Deflater, Z_BEST_COMPRESSION - 2, Z_DEFAULT_STRATEGY) != Z_OK ||
      Deflater.next_in != reinterpret_cast<Bytef*>(uintptr_t {1}) ||
      Deflater.avail_in != SavedInputAvailable ||
      Deflater.next_out != reinterpret_cast<Bytef*>(uintptr_t {1}) ||
      Deflater.avail_out != 9) {
    return Fail(5, &Deflater);
  }
  Deflater.next_in = const_cast<Bytef*>(SavedInput);
  Deflater.next_out = Compressed.data() + CompressedLength;
  Deflater.avail_out = static_cast<uInt>(Compressed.size() - CompressedLength);

  // A one-byte output range forces the old block/strategy flush to pause.
  Deflater.next_out = Compressed.data() + CompressedLength;
  Deflater.avail_out = 1;
  Result = ::deflateParams(&Deflater, Z_BEST_SPEED, Z_FILTERED);
  CompressedLength += Produced(Deflater, 1);
  if (Result != Z_BUF_ERROR) {
    return Fail(6, &Deflater);
  }

  // The same request resumes the pending flush. Count any bytes from each
  // attempt before handing the next owned output range to zlib.
  for (unsigned Attempt = 0; Attempt < 8 && Result == Z_BUF_ERROR; ++Attempt) {
    if (CompressedLength >= Compressed.size()) {
      return Fail(7, &Deflater);
    }
    const uInt Capacity = static_cast<uInt>(Compressed.size() - CompressedLength);
    Deflater.next_out = Compressed.data() + CompressedLength;
    Deflater.avail_out = Capacity;
    Result = ::deflateParams(&Deflater, Z_BEST_SPEED, Z_FILTERED);
    CompressedLength += Produced(Deflater, Capacity);
  }
  if (Result != Z_OK || Deflater.avail_in != 0) {
    return Fail(8, &Deflater);
  }

  Deflater.next_in = Plain.data() + FirstLength;
  Deflater.avail_in = static_cast<uInt>(SecondLength);
  do {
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
  } while (Result != Z_STREAM_END);

  if (Deflater.total_in != Plain.size() || Deflater.total_out != CompressedLength ||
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
  Result = ::inflate(&Inflater, Z_FINISH);
  const bool Correct = Result == Z_STREAM_END && Inflater.total_in == CompressedLength &&
                       Inflater.total_out == Plain.size() && Restored == Plain;
  if (::inflateEnd(&Inflater) != Z_OK || !Correct) {
    return Fail(13);
  }

  if (!CheckDeflateTune()) {
    return Fail(15);
  }
  if (std::fwrite(SuccessToken, 1, sizeof(SuccessToken) - 1, stdout) != sizeof(SuccessToken) - 1) {
    return 14;
  }
  return 0;
}
