// SPDX-License-Identifier: MIT
#include <zlib.h>

#ifdef gzgetc
#undef gzgetc
#endif

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-ungetc.tmp";
constexpr char Payload[] = "AB";
constexpr uint8_t InvalidGzipHeader[] {0x1f, 0x8b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
constexpr char SuccessToken[] = "LIBZ_GZIP_UNGETC_OK\n";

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
  (void)::unlink(FilePath);
  int FD = ::open(FilePath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(1);
  }
  gzFile Writer = ::gzdopen(FD, "wb");
  if (!Writer) {
    return Fail(2, nullptr, FD);
  }
  if (::gzungetc('x', Writer) != -1 || ::gztell64(Writer) != 0 ||
      ::gzwrite(Writer, Payload, sizeof(Payload) - 1) != static_cast<int>(sizeof(Payload) - 1)) {
    return Fail(3, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(4);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(5);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(6, nullptr, FD);
  }
  if (::gzgetc(Reader) != 'A' || ::gztell64(Reader) != 1) {
    return Fail(7, Reader);
  }
  errno = EDOM;
  if (::gzungetc(-1, Reader) != -1 || errno != EDOM || ::gztell64(Reader) != 1) {
    return Fail(8, Reader);
  }
  if (::gzungetc('A', Reader) != 'A' || ::gztell64(Reader) != 0 || ::gzeof(Reader) != 0 ||
      ::gzgetc(Reader) != 'A' || ::gztell64(Reader) != 1) {
    return Fail(9, Reader);
  }
  if (::gzgetc(Reader) != 'B' || ::gztell64(Reader) != 2 ||
      ::gzgetc(Reader) != -1 || ::gzeof(Reader) != 1) {
    return Fail(10, Reader);
  }
  if (::gzungetc(0x123, Reader) != 0x123 || ::gzeof(Reader) != 0 ||
      ::gztell64(Reader) != 1 || ::gzgetc(Reader) != 0x23 ||
      ::gztell64(Reader) != 2 || ::gzeof(Reader) != 0) {
    return Fail(11, Reader);
  }
  if (::gzgetc(Reader) != -1 || ::gzeof(Reader) != 1 ||
      ::gzungetc('Z', nullptr) != -1) {
    return Fail(12, Reader);
  }
  if (::gzclose(Reader) != Z_OK) {
    return Fail(13);
  }

  FD = ::open(FilePath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(14);
  }
  if (::write(FD, InvalidGzipHeader, sizeof(InvalidGzipHeader)) !=
      static_cast<ssize_t>(sizeof(InvalidGzipHeader))) {
    return Fail(15, nullptr, FD);
  }
  if (::close(FD) != 0) {
    return Fail(16);
  }
  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(17);
  }
  gzFile ErrorReader = ::gzdopen(FD, "rb");
  if (!ErrorReader) {
    return Fail(18, nullptr, FD);
  }
  char Byte {};
  int ErrorCode {};
  if (::gzread(ErrorReader, &Byte, 1) != -1 ||
      ::gzerror(ErrorReader, &ErrorCode) == nullptr || ErrorCode != Z_DATA_ERROR ||
      ::gzungetc('x', ErrorReader) != -1) {
    return Fail(19, ErrorReader);
  }
  (void)::gzclose(ErrorReader);
  if (::unlink(FilePath) != 0) {
    return 20;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 21;
  }
  return 7;
}
