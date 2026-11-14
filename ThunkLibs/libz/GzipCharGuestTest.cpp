// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-char.tmp";
constexpr uint8_t Characters[] {0x41, 0x00, 0xff, 0x80, 0x0a};
constexpr char SuccessToken[] = "LIBZ_GZIP_CHAR_OK\n";

bool PositionIs(gzFile File, z_off64_t Position) {
#if defined(FEXWASM_GZIP_GUEST_TEST)
  return File && File->have == 0 && File->next == nullptr && File->pos == Position;
#else
  return File && File->pos == Position;
#endif
}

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
  for (std::size_t Index = 0; Index < sizeof(Characters); ++Index) {
    if (::gzputc(Writer, Characters[Index]) != Characters[Index] ||
        !PositionIs(Writer, static_cast<z_off64_t>(Index + 1))) {
      return Fail(3, Writer);
    }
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
  for (std::size_t Index = 0; Index < sizeof(Characters); ++Index) {
    const int Value = gzgetc(Reader);
    if (Value != Characters[Index] ||
        !PositionIs(Reader, static_cast<z_off64_t>(Index + 1))) {
      return Fail(7, Reader);
    }
  }
  if (gzgetc(Reader) != -1 ||
      !PositionIs(Reader, static_cast<z_off64_t>(sizeof(Characters)))) {
    return Fail(8, Reader);
  }
  if (::gzclose(Reader) != Z_OK) {
    return Fail(9);
  }
  if (::unlink(FilePath) != 0) {
    return 10;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 11;
  }
  return 7;
}
