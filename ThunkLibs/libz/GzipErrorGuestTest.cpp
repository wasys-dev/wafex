// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-error.tmp";
constexpr unsigned char InvalidGzipHeader[] {0x1f, 0x8b, 0x00, 0x00, 0x00,
                                              0x00, 0x00, 0x00, 0x00, 0x03};
constexpr char SuccessToken[] = "LIBZ_GZIP_ERROR_OK\n";

int Fail(int Code, gzFile File = nullptr, int FD = -1) {
  if (File) {
    (void)::gzclose(File);
  } else if (FD >= 0) {
    (void)::close(FD);
  }
  (void)::unlink(FilePath);
  return Code;
}
} // namespace

int main() {
  int UntouchedError = 0x12345678;
  if (::gzerror(nullptr, &UntouchedError) != nullptr || UntouchedError != 0x12345678) {
    return 1;
  }

  (void)::unlink(FilePath);
  int FD = ::open(FilePath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(2);
  }
  gzFile Writer = ::gzdopen(FD, "wb");
  if (!Writer) {
    return Fail(3, nullptr, FD);
  }
  int ErrorCode = -1;
  const char* EmptyMessage = ::gzerror(Writer, &ErrorCode);
  if (!EmptyMessage || ErrorCode != Z_OK || EmptyMessage[0] != '\0') {
    return Fail(4, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(5);
  }

  FD = ::open(FilePath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(6);
  }
  if (::write(FD, InvalidGzipHeader, sizeof(InvalidGzipHeader)) !=
        static_cast<ssize_t>(sizeof(InvalidGzipHeader)) ||
      ::close(FD) != 0) {
    return Fail(7, nullptr, FD);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(8);
  }
  char ExpectedError[64] {};
  const int ExpectedLength = std::snprintf(
    ExpectedError, sizeof(ExpectedError), "<fd:%d>: unknown compression method", FD);
  if (ExpectedLength < 0 || static_cast<std::size_t>(ExpectedLength) >= sizeof(ExpectedError)) {
    return Fail(9, nullptr, FD);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(9, nullptr, FD);
  }
  unsigned char Output[8] {};
  if (::gzread(Reader, Output, sizeof(Output)) != -1) {
    return Fail(10, Reader);
  }

  ErrorCode = -1;
  const char* Message = ::gzerror(Reader, &ErrorCode);
  if (!Message || ErrorCode != Z_DATA_ERROR ||
      std::strcmp(Message, ExpectedError) != 0) {
    return Fail(11, Reader);
  }
  const char* Again = ::gzerror(Reader, nullptr);
  if (!Again || std::strcmp(Again, ExpectedError) != 0) {
    return Fail(12, Reader);
  }
  if (::gzclose(Reader) != Z_OK) {
    return Fail(13);
  }
  if (::unlink(FilePath) != 0) {
    return 14;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 15;
  }
  return 7;
}
