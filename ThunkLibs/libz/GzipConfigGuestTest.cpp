// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr char CompressedPath[] = "/tmp/fex-libz-gzip-config-compressed.tmp";
constexpr char TransparentPath[] = "/tmp/fex-libz-gzip-config-plain.tmp";
constexpr char Prefix[] = "before parameter change:";
constexpr char Suffix[] = " after parameter change";
constexpr char CompressedPayload[] = "before parameter change: after parameter change";
constexpr char TransparentPayload[] = "transparent gzip input is copied directly";
constexpr char SuccessToken[] = "LIBZ_GZIP_CONFIG_OK\n";

constexpr std::size_t PrefixSize = sizeof(Prefix) - 1;
constexpr std::size_t SuffixSize = sizeof(Suffix) - 1;
constexpr std::size_t CompressedPayloadSize = sizeof(CompressedPayload) - 1;
constexpr std::size_t TransparentPayloadSize = sizeof(TransparentPayload) - 1;

int Fail(int Code, gzFile File = nullptr, int FD = -1) {
  if (File) {
    (void)::gzclose(File);
  } else if (FD >= 0) {
    (void)::close(FD);
  }
  (void)::unlink(CompressedPath);
  (void)::unlink(TransparentPath);
  return Code;
}

bool ReadExact(gzFile File, char* Output, std::size_t Length) {
  std::size_t Offset {};
  while (Offset != Length) {
    const int Result = ::gzread(File, Output + Offset,
                                static_cast<unsigned>(Length - Offset));
    if (Result <= 0 || static_cast<std::size_t>(Result) > Length - Offset) {
      return false;
    }
    Offset += static_cast<std::size_t>(Result);
  }
  return true;
}

bool ReadPayload(gzFile File, const char* Expected, std::size_t Length) {
  char Output[128] {};
  if (Length > sizeof(Output) || !ReadExact(File, Output, Length) ||
      std::memcmp(Output, Expected, Length) != 0) {
    return false;
  }
  char Extra {};
  return ::gzread(File, &Extra, 1) == 0;
}
} // namespace

int main() {
  if (::gzbuffer(nullptr, 4096) != -1 ||
      ::gzsetparams(nullptr, Z_BEST_SPEED, Z_DEFAULT_STRATEGY) != Z_STREAM_ERROR ||
      ::gzdirect(nullptr) != 0) {
    return 1;
  }

  (void)::unlink(CompressedPath);
  int FD = ::open(CompressedPath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(2);
  }
  gzFile Writer = ::gzdopen(FD, "wb");
  if (!Writer) {
    return Fail(3, nullptr, FD);
  }
  if (::gzbuffer(Writer, 16384) != 0 || ::gzbuffer(Writer, 32768) != 0 ||
      ::gzwrite(Writer, Prefix, PrefixSize) != static_cast<int>(PrefixSize) ||
      ::gzbuffer(Writer, 4096) != -1) {
    return Fail(4, Writer);
  }
  if (::gzsetparams(Writer, Z_BEST_SPEED, Z_FILTERED) != Z_OK ||
      ::gzwrite(Writer, Suffix, SuffixSize) != static_cast<int>(SuffixSize)) {
    return Fail(5, Writer);
  }
  const int WriterClose = ::gzclose(Writer);
  Writer = nullptr;
  if (WriterClose != Z_OK) {
    return Fail(5);
  }

  FD = ::open(CompressedPath, O_RDONLY);
  if (FD < 0) {
    return Fail(6);
  }
  gzFile CompressedReader = ::gzdopen(FD, "rb");
  if (!CompressedReader) {
    return Fail(7, nullptr, FD);
  }
  if (::gzbuffer(CompressedReader, 16384) != 0 ||
      ::gzdirect(CompressedReader) != 0 ||
      ::gzbuffer(CompressedReader, 4096) != -1 ||
      ::gzsetparams(CompressedReader, Z_DEFAULT_COMPRESSION, Z_DEFAULT_STRATEGY) !=
        Z_STREAM_ERROR ||
      !ReadPayload(CompressedReader, CompressedPayload, CompressedPayloadSize)) {
    return Fail(8, CompressedReader);
  }
  const int CompressedReaderClose = ::gzclose(CompressedReader);
  CompressedReader = nullptr;
  if (CompressedReaderClose != Z_OK) {
    return Fail(8);
  }

  FD = ::open(TransparentPath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(9);
  }
  const ssize_t Written = ::write(FD, TransparentPayload, TransparentPayloadSize);
  if (Written != static_cast<ssize_t>(TransparentPayloadSize)) {
    return Fail(10, nullptr, FD);
  }
  const int WriteClose = ::close(FD);
  FD = -1;
  if (WriteClose != 0) {
    return Fail(10);
  }

  FD = ::open(TransparentPath, O_RDONLY);
  if (FD < 0) {
    return Fail(11);
  }
  gzFile TransparentReader = ::gzdopen(FD, "rb");
  if (!TransparentReader) {
    return Fail(12, nullptr, FD);
  }
  if (::gzbuffer(TransparentReader, 4096) != 0 ||
      ::gzdirect(TransparentReader) != 1 ||
      ::gzbuffer(TransparentReader, 8192) != -1 ||
      !ReadPayload(TransparentReader, TransparentPayload, TransparentPayloadSize)) {
    return Fail(13, TransparentReader);
  }
  const int TransparentReaderClose = ::gzclose(TransparentReader);
  TransparentReader = nullptr;
  if (TransparentReaderClose != Z_OK) {
    return Fail(13);
  }

  if (::unlink(CompressedPath) != 0 || ::unlink(TransparentPath) != 0) {
    return 14;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 15;
  }
  return 7;
}
