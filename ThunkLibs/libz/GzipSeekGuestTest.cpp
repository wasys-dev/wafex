// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

#ifdef gzseek
#undef gzseek
#endif
#ifdef gztell
#undef gztell
#endif

namespace {
static_assert(sizeof(z_off_t) == sizeof(int64_t));
static_assert(sizeof(z_off64_t) == sizeof(int64_t));

constexpr char FilePath[] = "/tmp/fex-libz-gzip-seek.tmp";
constexpr int64_t ExpectedLength = 5;
constexpr char SuccessToken[] = "LIBZ_GZIP_SEEK_OK\n";

bool PositionIs(gzFile File, z_off64_t Position) {
#if defined(FEXWASM_GZIP_GUEST_TEST)
  return File && File->have == 0 && File->next == nullptr && File->pos == Position;
#else
  return File && ::gztell64(File) == Position;
#endif
}

int Fail(int Code, gzFile File = nullptr, int FD = -1) {
  std::fprintf(stderr, "gzip seek consumer failed at step %d\n", Code);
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
  if (::gzputc(Writer, 'A') != 'A' || !PositionIs(Writer, 1)) {
    return Fail(3, Writer);
  }
  if (::gzseek64(Writer, 3, SEEK_CUR) != 4 || !PositionIs(Writer, 4)) {
    return Fail(4, Writer);
  }
  if (::gzputc(Writer, 'Z') != 'Z' || !PositionIs(Writer, ExpectedLength)) {
    return Fail(5, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(6);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(7);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(8, nullptr, FD);
  }
  if (::gztell64(Reader) != 0 || ::gztell(Reader) != 0 || !PositionIs(Reader, 0)) {
    return Fail(9, Reader);
  }
  if (gzgetc(Reader) != 'A' || !PositionIs(Reader, 1)) {
    return Fail(10, Reader);
  }
  if (::gzseek64(Reader, 4, SEEK_SET) != 4 ||
      ::gztell64(Reader) != 4 || !PositionIs(Reader, 4)) {
    return Fail(11, Reader);
  }
  if (gzgetc(Reader) != 'Z' || !PositionIs(Reader, ExpectedLength)) {
    return Fail(12, Reader);
  }
  if (::gzseek(Reader, -2, SEEK_CUR) != 3 ||
      ::gztell(Reader) != 3 || !PositionIs(Reader, 3)) {
    return Fail(13, Reader);
  }
  if (gzgetc(Reader) != 0 || !PositionIs(Reader, 4)) {
    return Fail(14, Reader);
  }
  if (::gzseek64(Reader, 0, SEEK_END) != -1 || ::gztell64(Reader) != 4) {
    return Fail(15, Reader);
  }
  if (::gzseek(Reader, ExpectedLength, SEEK_SET) != ExpectedLength ||
      ::gztell(Reader) != ExpectedLength || gzgetc(Reader) != -1 ||
      !PositionIs(Reader, ExpectedLength)) {
    return Fail(16, Reader);
  }
  if (::gzclose(Reader) != Z_OK) {
    return Fail(17);
  }
  if (::unlink(FilePath) != 0) {
    return 18;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 19;
  }
  return 7;
}
