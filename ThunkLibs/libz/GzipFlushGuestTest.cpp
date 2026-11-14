// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-flush.tmp";
constexpr char Prefix[] = "visible after sync flush";
constexpr char Suffix[] = " and completed after close";
constexpr char Complete[] = "visible after sync flush and completed after close";
constexpr char SuccessToken[] = "LIBZ_GZIP_FLUSH_OK\n";
constexpr std::size_t PrefixSize = sizeof(Prefix) - 1;
constexpr std::size_t SuffixSize = sizeof(Suffix) - 1;
constexpr std::size_t CompleteSize = sizeof(Complete) - 1;

int Fail(int Code, gzFile File = nullptr, int FD = -1) {
  if (File) {
    (void)::gzclose(File);
  } else if (FD >= 0) {
    (void)::close(FD);
  }
  (void)::unlink(FilePath);
  return Code;
}

bool ReadExact(gzFile File, char* Output, std::size_t Length) {
  std::size_t Offset {};
  while (Offset != Length) {
    const unsigned Request = static_cast<unsigned>(Length - Offset);
    const int Result = ::gzread(File, Output + Offset, Request);
    if (Result <= 0 || static_cast<std::size_t>(Result) > Length - Offset) {
      return false;
    }
    Offset += static_cast<std::size_t>(Result);
  }
  return true;
}
} // namespace

int main() {
  (void)::unlink(FilePath);
  int FD = ::open(FilePath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(1);
  }
  gzFile Writer = ::gzdopen(FD, "wb");
  if (!Writer) {
    return Fail(2, nullptr, FD);
  }
  if (::gzwrite(Writer, Prefix, PrefixSize) != static_cast<int>(PrefixSize)) {
    return Fail(3, Writer);
  }

  errno = E2BIG;
  if (::gzflush(Writer, Z_FINISH + 1) != Z_STREAM_ERROR || errno != E2BIG) {
    return Fail(4, Writer);
  }
  if (::gzflush(Writer, Z_SYNC_FLUSH) != Z_OK) {
    return Fail(5, Writer);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(6, Writer);
  }
  gzFile PrefixReader = ::gzdopen(FD, "rb");
  if (!PrefixReader) {
    return Fail(7, Writer, FD);
  }
  char PrefixOutput[PrefixSize] {};
  if (!ReadExact(PrefixReader, PrefixOutput, sizeof(PrefixOutput)) ||
      std::memcmp(PrefixOutput, Prefix, PrefixSize) != 0) {
    return Fail(8, PrefixReader);
  }
  const int PrefixClose = ::gzclose(PrefixReader);
  PrefixReader = nullptr;
  if (PrefixClose != Z_BUF_ERROR) {
    return Fail(9, Writer);
  }

  if (::gzwrite(Writer, Suffix, SuffixSize) != static_cast<int>(SuffixSize)) {
    return Fail(10, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(11);
  }
  Writer = nullptr;

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(12);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(13, nullptr, FD);
  }
  errno = E2BIG;
  if (::gzflush(Reader, Z_SYNC_FLUSH) != Z_STREAM_ERROR || errno != E2BIG) {
    return Fail(14, Reader);
  }
  char CompleteOutput[CompleteSize] {};
  if (!ReadExact(Reader, CompleteOutput, sizeof(CompleteOutput)) ||
      std::memcmp(CompleteOutput, Complete, CompleteSize) != 0) {
    return Fail(15, Reader);
  }
  char Extra {};
  const int ExtraRead = ::gzread(Reader, &Extra, 1);
  const int ReaderClose = ::gzclose(Reader);
  Reader = nullptr;
  if (ExtraRead != 0 || ReaderClose != Z_OK) {
    return Fail(16, Reader);
  }
  if (::unlink(FilePath) != 0) {
    return 17;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 18;
  }
  return 7;
}
