// SPDX-License-Identifier: MIT
#include "ChecksumCombine.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

namespace {
constexpr unsigned InputSize = 8192;
constexpr unsigned InputChunk = 11;
constexpr unsigned OutputChunk = 37;
constexpr unsigned DeflateInputChunk = 17;
constexpr unsigned DeflateOutputChunk = 31;

bool CheckCodesUsed(bool Fixed) {
  constexpr uLong InvalidCount = std::numeric_limits<uLong>::max();
  Bytef Payload[4096];
  for (unsigned Index = 0; Index < sizeof(Payload); ++Index) {
    Payload[Index] = static_cast<Bytef>(Index % 7);
  }
  Bytef Encoded[128] {};
  z_stream Encoder {};
  if (::deflateInit2(&Encoder, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS,
                     8, Fixed ? Z_FIXED : Z_DEFAULT_STRATEGY) != Z_OK) {
    return false;
  }
  Encoder.next_in = Payload;
  Encoder.avail_in = sizeof(Payload);
  Encoder.next_out = Encoded;
  Encoder.avail_out = sizeof(Encoded);
  const int Finish = ::deflate(&Encoder, Z_FINISH);
  const uInt EncodedSize = static_cast<uInt>(Encoder.total_out);
  if (::deflateEnd(&Encoder) != Z_OK || Finish != Z_STREAM_END ||
      EncodedSize == 0 || ((Encoded[0] >> 1) & 3U) != (Fixed ? 1U : 2U)) {
    return false;
  }

  z_stream Reader {};
  if (::inflateInit2(&Reader, -MAX_WBITS) != Z_OK) {
    return false;
  }
  const auto CheckLiveCount = [&]() {
    if (::inflateCodesUsed(&Reader) != 0) {
      return false;
    }
    Bytef Decoded[sizeof(Payload)] {};
    Reader.next_in = Encoded;
    Reader.avail_in = EncodedSize;
    Reader.next_out = Decoded;
    Reader.avail_out = sizeof(Decoded);
    if (::inflate(&Reader, Z_TREES) != Z_OK || (Reader.data_type & 256) == 0 ||
        Reader.total_out != 0) {
      return false;
    }
    // The block header and any dynamic tables have been consumed, but no
    // payload bytes have been decoded. The query needs only stream identity.
    const z_stream Saved = Reader;
    auto* Inaccessible = reinterpret_cast<Bytef*>(uintptr_t {1});
    Reader.next_in = Inaccessible;
    Reader.avail_in = 7;
    Reader.next_out = Inaccessible;
    Reader.avail_out = 9;
    errno = EDOM;
    const uLong Count = ::inflateCodesUsed(&Reader);
    const bool CountMatches = Fixed ? Count == 0 : Count != 0 && Count != InvalidCount;
    if (!CountMatches || errno != EDOM ||
        Reader.next_in != Inaccessible || Reader.avail_in != 7 ||
        Reader.next_out != Inaccessible || Reader.avail_out != 9 ||
        Reader.total_in != Saved.total_in || Reader.total_out != Saved.total_out ||
        Reader.msg != Saved.msg || Reader.state != Saved.state) {
      return false;
    }
    Reader.next_in = Saved.next_in;
    Reader.avail_in = Saved.avail_in;
    Reader.next_out = Saved.next_out;
    Reader.avail_out = Saved.avail_out;
    return ::inflate(&Reader, Z_FINISH) == Z_STREAM_END &&
           Reader.total_out == sizeof(Payload) &&
           std::memcmp(Decoded, Payload, sizeof(Payload)) == 0 &&
           ::inflateReset(&Reader) == Z_OK && ::inflateCodesUsed(&Reader) == 0;
  };
  const bool Correct = CheckLiveCount();
  const int End = ::inflateEnd(&Reader);
  return Correct && End == Z_OK && ::inflateCodesUsed(&Reader) == InvalidCount;
}

bool CheckValidationToggle(bool Gzip) {
  const int WindowBits = MAX_WBITS + (Gzip ? 16 : 0);
  Bytef Payload[] = "validation is controlled by the live inflater";
  Bytef Encoded[128] {};
  z_stream Encoder {};
  if (::deflateInit2(&Encoder, Z_DEFAULT_COMPRESSION, Z_DEFLATED, WindowBits,
                     8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return false;
  }
  Encoder.next_in = Payload;
  Encoder.avail_in = sizeof(Payload);
  Encoder.next_out = Encoded;
  Encoder.avail_out = sizeof(Encoded);
  const int EncodedResult = ::deflate(&Encoder, Z_FINISH);
  const uInt EncodedLength = static_cast<uInt>(Encoder.total_out);
  const uInt HeaderLength = Gzip ? 10 : 2;
  const uInt TailLength = Gzip ? 8 : 4;
  if (::deflateEnd(&Encoder) != Z_OK || EncodedResult != Z_STREAM_END ||
      EncodedLength <= HeaderLength + TailLength) {
    return false;
  }

  const uInt ChecksumIndex = EncodedLength - TailLength;
  Encoded[ChecksumIndex] ^= 1;
  z_stream Reader {};
  if (::inflateInit2(&Reader, WindowBits) != Z_OK) {
    return false;
  }
  const auto InflateWithValidation = [&](int Check, int Expected) {
    Bytef Decoded[sizeof(Payload)] {};
    Reader.next_in = Encoded;
    Reader.avail_in = HeaderLength;
    Reader.next_out = Decoded;
    Reader.avail_out = sizeof(Decoded);
    if (::inflate(&Reader, Z_NO_FLUSH) != Z_OK || Reader.total_in != HeaderLength ||
        Reader.total_out != 0 || Reader.avail_in != 0) {
      return false;
    }

    // Toggle after consuming the wrapper header. This state-only call must
    // not look through the nested pointers or alter visible stream progress.
    const z_stream Saved = Reader;
    auto* Inaccessible = reinterpret_cast<Bytef*>(uintptr_t {1});
    Reader.next_in = Inaccessible;
    Reader.avail_in = 7;
    Reader.next_out = Inaccessible;
    Reader.avail_out = 9;
    errno = EDOM;
    if (::inflateValidate(&Reader, Check) != Z_OK || errno != EDOM ||
        Reader.next_in != Inaccessible || Reader.avail_in != 7 ||
        Reader.next_out != Inaccessible || Reader.avail_out != 9 ||
        Reader.total_in != Saved.total_in || Reader.total_out != Saved.total_out ||
        Reader.adler != Saved.adler || Reader.msg != Saved.msg || Reader.state != Saved.state) {
      return false;
    }
    Reader.next_in = Saved.next_in;
    Reader.avail_in = EncodedLength - HeaderLength;
    Reader.next_out = Saved.next_out;
    Reader.avail_out = Saved.avail_out;
    if (::inflate(&Reader, Z_FINISH) != Expected ||
        Reader.total_out != sizeof(Payload) ||
        std::memcmp(Decoded, Payload, sizeof(Payload)) != 0) {
      return false;
    }
    return Expected == Z_STREAM_END ? Reader.msg == nullptr :
      Reader.msg && std::strcmp(Reader.msg, "incorrect data check") == 0;
  };

  bool Correct = InflateWithValidation(0, Z_STREAM_END) &&
                 ::inflateReset(&Reader) == Z_OK &&
                 InflateWithValidation(-1, Z_DATA_ERROR);
  Encoded[ChecksumIndex] ^= 1;
  Correct = Correct && ::inflateReset(&Reader) == Z_OK &&
            InflateWithValidation(1, Z_STREAM_END);
  const int End = ::inflateEnd(&Reader);
  return Correct && End == Z_OK && ::inflateValidate(&Reader, 0) == Z_STREAM_ERROR;
}

int CheckCombinedChecksums() {
  struct Checksums {
    uLong CRC;
    uLong Adler;
    bool operator==(const Checksums&) const = default;
  };
  const auto Digest = [](const Bytef* Buffer, uInt Size) {
    return Checksums {
      ::crc32(::crc32(0, nullptr, 0), Buffer, Size),
      ::adler32(::adler32(0, nullptr, 0), Buffer, Size),
    };
  };
  const auto Combine = [](Checksums Left, Checksums Right, z_off_t Length) {
    return Checksums {
      ::crc32_combine(Left.CRC, Right.CRC, Length),
      ::adler32_combine(Left.Adler, Right.Adler, Length),
    };
  };
  const auto Combine64 = [](Checksums Left, Checksums Right, z_off64_t Length) {
    return Checksums {
      ::crc32_combine64(Left.CRC, Right.CRC, Length),
      ::adler32_combine64(Left.Adler, Right.Adler, Length),
    };
  };

  const Bytef Input[] {0, 0x83, 'a', 0, 0xff, 'b', 0, 'u', 0xfe, 0, 0x91};
  constexpr uInt PrefixSize = 5;
  constexpr uInt SuffixSize = sizeof(Input) - PrefixSize;
  const auto Prefix = Digest(Input, PrefixSize);
  const auto Suffix = Digest(Input + PrefixSize, SuffixSize);
  const auto Whole = Digest(Input, sizeof(Input));
  const auto Empty = Digest(nullptr, 0);
  errno = EDOM;
  if (Combine(Prefix, Suffix, SuffixSize) != Whole ||
      Combine64(Prefix, Suffix, SuffixSize) != Whole ||
      Combine(Prefix, Empty, 0) != Prefix || Combine64(Prefix, Empty, 0) != Prefix ||
      errno != EDOM) {
    return 1;
  }
  const uLong Operator = ::crc32_combine_gen(SuffixSize);
  const uLong EmptyOperator = ::crc32_combine_gen64(0);
  if (Operator != ::crc32_combine_gen64(SuffixSize) ||
      ::crc32_combine_op(Prefix.CRC, Suffix.CRC, Operator) != Whole.CRC ||
      ::crc32_combine_op(Suffix.CRC, Suffix.CRC, Operator) !=
        ::crc32(Suffix.CRC, Input + PrefixSize, SuffixSize) ||
      EmptyOperator != ::crc32_combine_gen(0) ||
      ::crc32_combine_op(Prefix.CRC, Empty.CRC, EmptyOperator) != Prefix.CRC ||
      errno != EDOM) {
    return 4;
  }
  if (::adler32_combine(Prefix.Adler, Suffix.Adler, -1) != 0xffffffffUL ||
      ::adler32_combine64(Prefix.Adler, Suffix.Adler, -1) != 0xffffffffUL || errno != EDOM) {
    return 2;
  }

  // Build a 4 GiB virtual all-zero suffix via segments small enough for
  // a signed 32-bit length. A single combine must accept the full length.
  constexpr z_off_t Segment = z_off_t {1} << 30;
  const Bytef Zeros[256] {};
  auto ZeroSegment = Digest(Zeros, sizeof(Zeros));
  for (z_off_t Length = sizeof(Zeros); Length < Segment; Length *= 2) {
    ZeroSegment = Combine(ZeroSegment, ZeroSegment, Length);
  }
  auto Expected = Prefix;
  auto LongSuffix = Empty;
  for (int Index = 0; Index < 4; ++Index) {
    Expected = Combine(Expected, ZeroSegment, Segment);
    LongSuffix = Combine(LongSuffix, ZeroSegment, Segment);
  }
  if (Combine(Prefix, LongSuffix, Segment * 4) != Expected ||
      Combine64(Prefix, LongSuffix, Segment * 4) != Expected ||
      Combine(Prefix, LongSuffix, 0) == Expected || errno != EDOM) {
    return 3;
  }
  const uLong LongOperator = ::crc32_combine_gen64(Segment * 4);
  if (LongOperator != ::crc32_combine_gen(Segment * 4) || LongOperator == EmptyOperator ||
      ::crc32_combine_op(Prefix.CRC, LongSuffix.CRC, LongOperator) != Expected.CRC ||
      errno != EDOM) {
    return 5;
  }
  return 0;
}

int CheckPrimeAndMark() {
  constexpr long OutsideBlock = -(1L << 16);
  errno = EDOM;
  if (::inflatePrime(nullptr, -1, 0) != Z_STREAM_ERROR ||
      ::inflateMark(nullptr) != OutsideBlock || errno != EDOM) {
    return 1;
  }

  Bytef Content[] = "the payload starts inside an earlier byte";
  Bytef Raw[128] {};
  z_stream Encoder {};
  if (::deflateInit2(&Encoder, Z_BEST_COMPRESSION, Z_DEFLATED, -MAX_WBITS,
                     8, Z_FIXED) != Z_OK) {
    return 2;
  }
  Encoder.next_in = Content;
  Encoder.avail_in = sizeof(Content);
  Encoder.next_out = Raw;
  Encoder.avail_out = sizeof(Raw);
  const int Finish = ::deflate(&Encoder, Z_FINISH);
  const uInt RawSize = static_cast<uInt>(Encoder.total_out);
  if (::deflateEnd(&Encoder) != Z_OK || Finish != Z_STREAM_END ||
      RawSize == 0 || (Raw[0] & 7U) != 3U) {
    return 3;
  }

  // Prepend a non-final fixed block with just an end-of-block code. Its
  // three-bit header and seven-bit code place the next block at bit 2.
  constexpr uInt BlockStart = 10;
  Bytef Shifted[sizeof(Raw) + 2] {2};
  for (uInt Bit = 0; Bit < RawSize * 8; ++Bit) {
    const uInt Offset = BlockStart + Bit;
    Shifted[Offset / 8] |= static_cast<Bytef>(((Raw[Bit / 8] >> (Bit % 8)) & 1U) << (Offset % 8));
  }
  const uInt ShiftedSize = (BlockStart + RawSize * 8 + 7) / 8;
  const uInt FirstFullByte = (BlockStart + 7) / 8;
  Bytef Decoded[sizeof(Content)] {};
  z_stream Reader {};
  if (::inflateInit2(&Reader, -MAX_WBITS) != Z_OK) {
    return 4;
  }
  const auto CheckIndexedBlock = [&]() {
    errno = EDOM;
    if (::inflateMark(&Reader) != OutsideBlock ||
        ::inflatePrime(&Reader, 17, 0) != Z_STREAM_ERROR ||
        ::inflatePrime(&Reader, 16, -1) != Z_OK ||
        ::inflatePrime(&Reader, 16, -1) != Z_OK ||
        ::inflatePrime(&Reader, 1, 0) != Z_STREAM_ERROR ||
        ::inflatePrime(&Reader, 0, 0) != Z_OK ||
        ::inflatePrime(&Reader, -9, 0) != Z_OK ||
        ::inflatePrime(&Reader, 8 - (BlockStart % 8),
                       Shifted[BlockStart / 8] >> (BlockStart % 8)) != Z_OK ||
        Reader.total_in != 0 || Reader.total_out != 0 || errno != EDOM) {
      return 5;
    }
    Reader.next_in = Shifted + FirstFullByte;
    Reader.avail_in = ShiftedSize - FirstFullByte;
    Reader.next_out = Decoded;
    Reader.avail_out = sizeof(Decoded);
    if (::inflate(&Reader, Z_FINISH) != Z_STREAM_END ||
        Reader.total_out != sizeof(Content) || Reader.avail_in > 1 ||
        Reader.total_in + Reader.avail_in != ShiftedSize - FirstFullByte ||
        Reader.next_in != Shifted + FirstFullByte + Reader.total_in ||
        std::memcmp(Decoded, Content, sizeof(Content)) != 0 ||
        ::inflateMark(&Reader) != OutsideBlock) {
      return 6;
    }
    return 0;
  };
  int Failure = CheckIndexedBlock();
  if (::inflateEnd(&Reader) != Z_OK || Failure != 0) {
    return Failure ? Failure : 7;
  }

  // The low word reports the bytes still to copy from a stored block.
  Bytef Stored[] {1, 5, 0, 250, 255, 'a', 'b', 'c', 'd', 'e'};
  Reader = {};
  if (::inflateInit2(&Reader, -MAX_WBITS) != Z_OK) {
    return 8;
  }
  Reader.next_in = Stored;
  Reader.avail_in = sizeof(Stored);
  Reader.next_out = Decoded;
  Reader.avail_out = 2;
  if (::inflate(&Reader, Z_NO_FLUSH) != Z_OK ||
      ::inflateMark(&Reader) != OutsideBlock + 3 ||
      Reader.total_out != 2 || std::memcmp(Decoded, "ab", 2) != 0) {
    Failure = 9;
  } else {
    Reader.avail_out = sizeof(Decoded) - 2;
    if (::inflate(&Reader, Z_FINISH) != Z_STREAM_END || ::inflateMark(&Reader) != OutsideBlock ||
        Reader.total_out != 5 || std::memcmp(Decoded, "abcde", 5) != 0) {
      Failure = 10;
    }
  }
  if (::inflateEnd(&Reader) != Z_OK || Failure != 0) {
    return Failure ? Failure : 11;
  }
  return 0;
}

int CheckSyncRecovery() {
  // A full flush after an uncompressed block gives the input scanner more
  // than one staging chunk to search. The final four bytes are the marker.
  constexpr uInt PrefixSize = 17029;
  Bytef Prefix[PrefixSize];
  std::memset(Prefix, 'A', sizeof(Prefix));
  Bytef Tail[] = "recover this independent block after the damaged prefix";
  Bytef Encoded[PrefixSize + 256] {};
  z_stream Encoder {};
  if (::deflateInit(&Encoder, Z_NO_COMPRESSION) != Z_OK) {
    return 1;
  }
  Encoder.next_in = Prefix;
  Encoder.avail_in = sizeof(Prefix);
  Encoder.next_out = Encoded;
  Encoder.avail_out = sizeof(Encoded);
  const int Flush = ::deflate(&Encoder, Z_FULL_FLUSH);
  const uInt FlushEnd = static_cast<uInt>(Encoder.total_out);
  static constexpr Bytef Marker[] {0, 0, 255, 255};
  if (Flush != Z_OK || Encoder.avail_in != 0 || FlushEnd < sizeof(Marker) ||
      std::memcmp(Encoded + FlushEnd - sizeof(Marker), Marker, sizeof(Marker)) != 0) {
    (void)::deflateEnd(&Encoder);
    return 2;
  }
  Encoder.next_in = Tail;
  Encoder.avail_in = sizeof(Tail);
  const int Finish = ::deflate(&Encoder, Z_FINISH);
  const uInt EncodedSize = static_cast<uInt>(Encoder.total_out);
  if (::deflateEnd(&Encoder) != Z_OK || Finish != Z_STREAM_END) {
    return 3;
  }

  Bytef Decoded[PrefixSize + sizeof(Tail)] {};
  z_stream Reader {};
  if (::inflateInit(&Reader) != Z_OK) {
    return 4;
  }
  int Failure = 0;
  errno = EDOM;
  if (::inflateSync(nullptr) != Z_STREAM_ERROR || ::inflateSyncPoint(nullptr) != Z_STREAM_ERROR ||
      ::inflateSync(&Reader) != Z_BUF_ERROR || ::inflateSyncPoint(&Reader) != 0 || errno != EDOM) {
    Failure = 5;
  } else {
    Reader.next_in = Encoded;
    Reader.avail_in = FlushEnd - sizeof(Marker);
    Reader.next_out = Decoded;
    Reader.avail_out = sizeof(Decoded);
    if (::inflate(&Reader, Z_NO_FLUSH) != Z_OK || Reader.avail_in != 0 ||
        Reader.total_out != PrefixSize || ::inflateSyncPoint(&Reader) != 1) {
      Failure = 6;
    }
  }
  if (::inflateEnd(&Reader) != Z_OK || Failure != 0) {
    return Failure ? Failure : 7;
  }

  Reader = {};
  if (::inflateInit(&Reader) != Z_OK) {
    return 8;
  }
  const auto CheckDamagedInput = [&]() {
    // The first byte after the two-byte zlib header contains BTYPE.
    Encoded[2] |= 6;
    Reader.next_in = Encoded;
    Reader.avail_in = FlushEnd - 2;
    Reader.next_out = Decoded;
    Reader.avail_out = sizeof(Decoded);
    if (::inflate(&Reader, Z_NO_FLUSH) != Z_DATA_ERROR || Reader.msg == nullptr ||
        ::inflateSyncPoint(&Reader) != 0) {
      return 9;
    }
    const char* ErrorMessage = Reader.msg;
    errno = EDOM;
    if (::inflateSync(&Reader) != Z_DATA_ERROR || Reader.avail_in != 0 ||
        Reader.next_in != Encoded + FlushEnd - 2 || Reader.total_in != FlushEnd - 2 ||
        Reader.msg != ErrorMessage || errno != EDOM) {
      return 10;
    }
    Reader.avail_in = EncodedSize - (FlushEnd - 2);
    if (::inflateSync(&Reader) != Z_OK || Reader.next_in != Encoded + FlushEnd ||
        Reader.avail_in != EncodedSize - FlushEnd || Reader.total_in != FlushEnd ||
        Reader.next_out != Decoded || Reader.avail_out != sizeof(Decoded) ||
        Reader.total_out != 0 || Reader.msg != nullptr || Reader.adler != 1 || errno != EDOM) {
      return 11;
    }
    if (::inflate(&Reader, Z_FINISH) != Z_STREAM_END || Reader.total_in != EncodedSize ||
        Reader.total_out != sizeof(Tail) || std::memcmp(Decoded, Tail, sizeof(Tail)) != 0 ||
        ::inflateSyncPoint(&Reader) != 0) {
      return 12;
    }
    return 0;
  };
  Failure = CheckDamagedInput();
  if (::inflateEnd(&Reader) != Z_OK || Failure != 0) {
    return Failure ? Failure : 13;
  }
  return 0;
}

int DeflateInChunks(z_streamp Stream, const Bytef* Input, uLong InputLength,
                    Bytef* Output, uLong OutputCapacity) {
  Stream->next_in = Z_NULL;
  Stream->avail_in = 0;
  Stream->next_out = Z_NULL;
  Stream->avail_out = 0;
  uLong Submitted {};
  unsigned Calls {};
  int Result {Z_OK};
  while (Calls++ < 4096) {
    if (Stream->avail_in == 0 && Submitted < InputLength) {
      const uLong Remaining = InputLength - Submitted;
      const uInt Count = static_cast<uInt>(Remaining < DeflateInputChunk ? Remaining : DeflateInputChunk);
      Stream->next_in = const_cast<Bytef*>(Input + Submitted);
      Stream->avail_in = Count;
      Submitted += Count;
    }
    if (Stream->avail_out == 0) {
      const uLong Produced = Stream->total_out;
      if (Produced >= OutputCapacity) {
        return 1;
      }
      const uLong Remaining = OutputCapacity - Produced;
      Stream->next_out = Output + Produced;
      Stream->avail_out = static_cast<uInt>(Remaining < DeflateOutputChunk ? Remaining : DeflateOutputChunk);
    }

    const uInt InputBefore = Stream->avail_in;
    const uInt OutputBefore = Stream->avail_out;
    const int Flush = Submitted == InputLength ? Z_FINISH : Z_NO_FLUSH;
    Result = ::deflate(Stream, Flush);
    if (Result == Z_STREAM_END) {
      break;
    }
    if (Result != Z_OK && Result != Z_BUF_ERROR) {
      return 2;
    }
    if (InputBefore == Stream->avail_in && OutputBefore == Stream->avail_out &&
        Stream->avail_in != 0 && Stream->avail_out != 0) {
      return 3;
    }
  }
  return Result == Z_STREAM_END && Stream->total_in == InputLength &&
         Stream->total_out != 0 && Stream->total_out <= OutputCapacity
    ? 0
    : 4;
}

int DecompressInChunks(z_streamp Stream, const Bytef* Compressed, uLong CompressedSize,
                       const Bytef* Expected, uLong ExpectedSize) {
  Stream->next_in = Z_NULL;
  Stream->avail_in = 0;
  Stream->next_out = Z_NULL;
  Stream->avail_out = 0;
  if (::inflateInit(Stream) != Z_OK || Stream->zalloc == Z_NULL || Stream->zfree == Z_NULL) {
    return 1;
  }

  Bytef Output[InputSize] {};
  uLong Submitted {};
  unsigned Calls {};
  int Result {Z_OK};
  while (Calls++ < 4096) {
    if (Stream->avail_in == 0 && Submitted < CompressedSize) {
      const uLong Remaining = CompressedSize - Submitted;
      const uInt Count = static_cast<uInt>(Remaining < InputChunk ? Remaining : InputChunk);
      Stream->next_in = const_cast<Bytef*>(Compressed + Submitted);
      Stream->avail_in = Count;
      Submitted += Count;
    }
    if (Stream->avail_out == 0) {
      const uLong Produced = Stream->total_out;
      if (Produced >= sizeof(Output)) {
        (void)::inflateEnd(Stream);
        return 2;
      }
      const uLong Remaining = sizeof(Output) - Produced;
      Stream->next_out = Output + Produced;
      Stream->avail_out = static_cast<uInt>(Remaining < OutputChunk ? Remaining : OutputChunk);
    }

    const uInt InputBefore = Stream->avail_in;
    const uInt OutputBefore = Stream->avail_out;
    Result = ::inflate(Stream, Z_NO_FLUSH);
    if (Result == Z_STREAM_END) {
      break;
    }
    if (Result != Z_OK && Result != Z_BUF_ERROR) {
      (void)::inflateEnd(Stream);
      return 3;
    }
    if (InputBefore == Stream->avail_in && OutputBefore == Stream->avail_out &&
        Stream->avail_in != 0 && Stream->avail_out != 0) {
      (void)::inflateEnd(Stream);
      return 4;
    }
  }

  const bool ContentMatches = Result == Z_STREAM_END && Stream->total_in == CompressedSize &&
    Stream->total_out == ExpectedSize && std::memcmp(Output, Expected, ExpectedSize) == 0;
  if (::inflateEnd(Stream) != Z_OK || Stream->state != Z_NULL || !ContentMatches) {
    return 5;
  }
  return 0;
}

int CheckBadHeaderMessage() {
  z_stream Stream {};
  if (::inflateInit2(&Stream, MAX_WBITS) != Z_OK) {
    return 1;
  }
  // A valid DEFLATE CMF byte with a deliberately invalid FCHECK value reaches
  // zlib's pinned "incorrect header check" diagnostic.
  const Bytef BadHeader[] {0x78, 0x00, 0, 0};
  Bytef Output[32] {};
  Stream.next_in = const_cast<Bytef*>(BadHeader);
  Stream.avail_in = sizeof(BadHeader);
  Stream.next_out = Output;
  Stream.avail_out = sizeof(Output);
  const int Result = ::inflate(&Stream, Z_NO_FLUSH);
  const bool MessageMatches = Stream.msg != Z_NULL &&
    std::strcmp(Stream.msg, "incorrect header check") == 0;
  const bool FailedAsExpected = Result == Z_DATA_ERROR && MessageMatches;
  if (::inflateEnd(&Stream) != Z_OK || !FailedAsExpected) {
    return 2;
  }
  return 0;
}

int CheckResetApis(const Bytef* Compressed, uLong CompressedSize,
                   const Bytef* Expected, uLong ExpectedSize) {
  z_stream Stream {};
  if (::inflateInit(&Stream) != Z_OK) {
    return 1;
  }

  Bytef PartialOutput[32] {};
  Stream.next_in = const_cast<Bytef*>(Compressed);
  Stream.avail_in = static_cast<uInt>(CompressedSize < 13 ? CompressedSize : 13);
  Stream.next_out = PartialOutput;
  Stream.avail_out = sizeof(PartialOutput);
  const int Partial = ::inflate(&Stream, Z_NO_FLUSH);
  if ((Partial != Z_OK && Partial != Z_BUF_ERROR) || Stream.total_in == 0) {
    (void)::inflateEnd(&Stream);
    return 2;
  }

  const auto State = Stream.state;
  const auto Allocate = Stream.zalloc;
  const auto Free = Stream.zfree;
  const auto NextIn = Stream.next_in;
  const auto AvailableIn = Stream.avail_in;
  const auto NextOut = Stream.next_out;
  const auto AvailableOut = Stream.avail_out;
  char MessageSentinel[] = "reset sentinel";
  Stream.msg = MessageSentinel;
  Stream.data_type = 0x1234;
  if (::inflateReset(&Stream) != Z_OK || Stream.state != State || Stream.msg != Z_NULL ||
      Stream.total_in != 0 || Stream.total_out != 0 || Stream.adler != 1 ||
      Stream.zalloc != Allocate || Stream.zfree != Free || Stream.next_in != NextIn ||
      Stream.avail_in != AvailableIn || Stream.next_out != NextOut ||
      Stream.avail_out != AvailableOut || Stream.data_type != 0x1234) {
    (void)::inflateEnd(&Stream);
    return 3;
  }

  const auto AdlerBeforeInvalid = Stream.adler;
  const auto TotalInBeforeInvalid = Stream.total_in;
  const auto TotalOutBeforeInvalid = Stream.total_out;
  Stream.msg = MessageSentinel;
  if (::inflateReset2(&Stream, 7) != Z_STREAM_ERROR || Stream.state != State ||
      Stream.msg != MessageSentinel || Stream.total_in != TotalInBeforeInvalid ||
      Stream.total_out != TotalOutBeforeInvalid || Stream.adler != AdlerBeforeInvalid) {
    (void)::inflateEnd(&Stream);
    return 4;
  }

  if (::inflateReset2(&Stream, 31) != Z_OK || Stream.state != State || Stream.msg != Z_NULL ||
      Stream.total_in != 0 || Stream.total_out != 0 || Stream.adler != 0 ||
      Stream.zalloc != Allocate || Stream.zfree != Free || Stream.data_type != 0x1234) {
    (void)::inflateEnd(&Stream);
    return 5;
  }

  if (::inflateReset2(&Stream, 0) != Z_OK || Stream.state != State || Stream.msg != Z_NULL ||
      Stream.total_in != 0 || Stream.total_out != 0 || Stream.adler != 1 ||
      Stream.zalloc != Allocate || Stream.zfree != Free || Stream.data_type != 0x1234) {
    (void)::inflateEnd(&Stream);
    return 6;
  }

  Bytef Output[InputSize] {};
  Stream.next_in = const_cast<Bytef*>(Compressed);
  Stream.avail_in = static_cast<uInt>(CompressedSize);
  Stream.next_out = Output;
  Stream.avail_out = sizeof(Output);
  const int Result = ::inflate(&Stream, Z_FINISH);
  const bool ContentMatches = Result == Z_STREAM_END && Stream.total_in == CompressedSize &&
    Stream.total_out == ExpectedSize && std::memcmp(Output, Expected, ExpectedSize) == 0;
  if (::inflateEnd(&Stream) != Z_OK || !ContentMatches) {
    return 7;
  }
  return 0;
}

bool CheckResetKeep() {
  constexpr char History[] = "history bytes";
  constexpr uInt HistorySize = sizeof(History) - 1;
  Bytef First[] {0x01, 0x0d, 0, 0xf2, 0xff, 'h', 'i', 's', 't', 'o', 'r',
                 'y', ' ', 'b', 'y', 't', 'e', 's'};
  // A raw DEFLATE block encoded with History as its preset dictionary.
  Bytef Next[] {0xcb, 0x40, 0xe6, 0, 0};
  z_stream Stream {};
  if (::inflateInit2(&Stream, -MAX_WBITS) != Z_OK) {
    return false;
  }

  Bytef Output[HistorySize] {};
  const auto Decode = [&](Bytef* Input, uInt Size) {
    Stream.next_in = Input;
    Stream.avail_in = Size;
    Stream.next_out = Output;
    Stream.avail_out = sizeof(Output);
    return ::inflate(&Stream, Z_NO_FLUSH);
  };
  const auto CheckWindow = [&]() {
    if (Decode(First, sizeof(First)) != Z_STREAM_END ||
        Stream.total_out != HistorySize || std::memcmp(Output, History, HistorySize) != 0) {
      return false;
    }

    auto* Inaccessible = reinterpret_cast<Bytef*>(uintptr_t {1});
    Stream.next_in = Inaccessible;
    Stream.avail_in = 7;
    Stream.next_out = Inaccessible;
    Stream.avail_out = 9;
    Stream.data_type = 0x1234;
    Stream.adler = 0x5678;
    char Message[] = "reset sentinel";
    Stream.msg = Message;
    const z_stream Saved = Stream;
    errno = EDOM;
    if (::inflateResetKeep(&Stream) != Z_OK || errno != EDOM || Stream.msg != nullptr ||
        Stream.total_in != 0 || Stream.total_out != 0 || Stream.adler != Saved.adler ||
        Stream.state != Saved.state || Stream.zalloc != Saved.zalloc || Stream.zfree != Saved.zfree ||
        Stream.next_in != Saved.next_in || Stream.next_out != Saved.next_out ||
        Stream.avail_in != Saved.avail_in || Stream.avail_out != Saved.avail_out ||
        Stream.data_type != Saved.data_type) {
      return false;
    }

    Bytef Dictionary[32768] {};
    uInt DictionarySize {};
    return ::inflateGetDictionary(&Stream, Dictionary, &DictionarySize) == Z_OK &&
      DictionarySize == HistorySize && std::memcmp(Dictionary, History, HistorySize) == 0 &&
      Decode(Next, sizeof(Next)) == Z_STREAM_END && Stream.total_out == HistorySize &&
      std::memcmp(Output, History, HistorySize) == 0 &&
      ::inflateReset(&Stream) == Z_OK &&
      ::inflateGetDictionary(&Stream, nullptr, &DictionarySize) == Z_OK && DictionarySize == 0 &&
      Decode(Next, sizeof(Next)) == Z_DATA_ERROR;
  };
  const bool Correct = CheckWindow();
  const int End = ::inflateEnd(&Stream);
  errno = EDOM;
  return Correct && End == Z_OK && ::inflateResetKeep(&Stream) == Z_STREAM_ERROR &&
    ::inflateResetKeep(nullptr) == Z_STREAM_ERROR && errno == EDOM;
}
} // namespace

int main() {
  Bytef Input[InputSize] {};
  for (unsigned Index = 0; Index < InputSize; ++Index) {
    Input[Index] = static_cast<Bytef>((Index * 29U + (Index >> 4U)) & 0xffU);
  }

  Bytef Compressed[InputSize + 128] {};
  z_stream Deflater {};
  if (::deflateInit(&Deflater, Z_BEST_COMPRESSION) != Z_OK ||
      Deflater.zalloc == Z_NULL || Deflater.zfree == Z_NULL) {
    return 6;
  }
  const auto DeflateState = Deflater.state;
  if (::inflateEnd(&Deflater) != Z_STREAM_ERROR || Deflater.state != DeflateState) {
    (void)::deflateEnd(&Deflater);
    return 7;
  }
  if (DeflateInChunks(&Deflater, Input, sizeof(Input), Compressed, sizeof(Compressed)) != 0) {
    (void)::deflateEnd(&Deflater);
    return 8;
  }
  if (::deflateReset(&Deflater) != Z_OK || Deflater.state != DeflateState || Deflater.total_in != 0 ||
      Deflater.total_out != 0 || Deflater.adler != 1 || Deflater.msg != Z_NULL ||
      Deflater.data_type != Z_UNKNOWN) {
    (void)::deflateEnd(&Deflater);
    return 9;
  }
  std::memset(Compressed, 0, sizeof(Compressed));
  if (DeflateInChunks(&Deflater, Input, sizeof(Input), Compressed, sizeof(Compressed)) != 0) {
    (void)::deflateEnd(&Deflater);
    return 10;
  }
  const uLongf CompressedSize = Deflater.total_out;
  if (::deflateEnd(&Deflater) != Z_OK || Deflater.state != Z_NULL) {
    return 11;
  }

  z_stream Reused {};
  int Result = DecompressInChunks(&Reused, Compressed, CompressedSize, Input, sizeof(Input));
  if (Result != 0) {
    return 10 + Result;
  }
  if (DecompressInChunks(&Reused, Compressed, CompressedSize, Input, sizeof(Input)) != 0) {
    return 20;
  }

  if (CheckBadHeaderMessage() != 0) {
    return 30;
  }
  const int ResetResult = CheckResetApis(Compressed, CompressedSize, Input, sizeof(Input));
  if (ResetResult != 0) {
    return 30 + ResetResult;
  }
  if (const int SyncResult = CheckSyncRecovery()) {
    return 60 + SyncResult;
  }
  if (const int IndexResult = CheckPrimeAndMark()) {
    return 80 + IndexResult;
  }
  if (const int ChecksumResult = CheckCombinedChecksums()) {
    return 100 + ChecksumResult;
  }
  errno = EDOM;
  if (::inflateValidate(nullptr, 0) != Z_STREAM_ERROR || errno != EDOM ||
      !CheckValidationToggle(false) || !CheckValidationToggle(true)) {
    return 110;
  }
  errno = EDOM;
  if (::inflateCodesUsed(nullptr) != std::numeric_limits<uLong>::max() || errno != EDOM ||
      !CheckCodesUsed(true) || !CheckCodesUsed(false)) {
    return 111;
  }
  if (!CheckResetKeep()) {
    return 112;
  }
  std::puts("LIBZ_INFLATE_STREAM_OK");
  return 0;
}
