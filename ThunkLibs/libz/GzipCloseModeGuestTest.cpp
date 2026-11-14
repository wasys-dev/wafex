// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdio>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-close-mode.tmp";
constexpr char Payload[] = "mode-specific gzip close preserves the stream";
constexpr std::size_t PayloadSize = sizeof(Payload) - 1;
constexpr char SuccessToken[] = "LIBZ_GZIP_CLOSE_MODE_OK\n";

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

  constexpr char First[] = "mode-specific ";
  constexpr char Second[] = "gzip close preserves the stream";
  if (::gzwrite(Writer, First, sizeof(First) - 1) != sizeof(First) - 1) {
    return Fail(3, Writer);
  }
  if (::gzclose_r(Writer) != Z_STREAM_ERROR) {
    return Fail(4, Writer);
  }
  if (::gzwrite(Writer, Second, sizeof(Second) - 1) != sizeof(Second) - 1) {
    return Fail(5, Writer);
  }
  if (::gzclose_w(Writer) != Z_OK) {
    return Fail(6, Writer);
  }
  Writer = nullptr;

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(7);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(8, nullptr, FD);
  }
  if (::gzclose_w(Reader) != Z_STREAM_ERROR) {
    return Fail(9, Reader);
  }

  char Output[PayloadSize + 1] {};
  const int Read = ::gzread(Reader, Output, PayloadSize);
  if (Read != static_cast<int>(PayloadSize) ||
      std::memcmp(Output, Payload, PayloadSize) != 0) {
    return Fail(10, Reader);
  }
  if (::gzclose_r(Reader) != Z_OK) {
    return Fail(11, Reader);
  }
  Reader = nullptr;

  if (::unlink(FilePath) != 0) {
    return 12;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 13;
  }
  return 7;
}
