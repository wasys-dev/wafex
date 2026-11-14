// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr unsigned InputSize = 8192;
constexpr unsigned InputChunk = 11;
constexpr unsigned OutputChunk = 37;
constexpr unsigned DeflateInputChunk = 17;
constexpr unsigned DeflateOutputChunk = 31;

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
  std::puts("LIBZ_INFLATE_STREAM_OK");
  return 0;
}
