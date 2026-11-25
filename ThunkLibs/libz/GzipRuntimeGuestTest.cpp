// SPDX-License-Identifier: MIT
#define _LARGEFILE64_SOURCE 1
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>

#ifdef gzoffset
#undef gzoffset
#endif

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-runtime.tmp";
constexpr char FirstLine[] = "configured gzip writer reaches gzgets\n";
constexpr char SecondLine[] = "and mode-specific close keeps it alive\n";
constexpr char SuccessToken[] = "LIBZ_GZIP_RUNTIME_INTEGRATION_OK\n";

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

  if (::gzbuffer(Writer, 16 * 1024) != Z_OK ||
      ::gzsetparams(Writer, Z_DEFAULT_COMPRESSION, Z_DEFAULT_STRATEGY) != Z_OK) {
    return Fail(3, Writer);
  }
  if (::gzwrite(Writer, FirstLine, sizeof(FirstLine) - 1) != sizeof(FirstLine) - 1) {
    return Fail(4, Writer);
  }
  // The first write fits in zlib's buffer: the logical position advances
  // before any compressed bytes reach the file.
  if (::gzoffset(Writer) != 0 || ::gzoffset64(Writer) != 0 ||
      ::gztell(Writer) != sizeof(FirstLine) - 1) {
    return Fail(17, Writer);
  }
  if (::gzclose_r(Writer) != Z_STREAM_ERROR) {
    return Fail(5, Writer);
  }
  if (::gzwrite(Writer, SecondLine, sizeof(SecondLine) - 1) != sizeof(SecondLine) - 1) {
    return Fail(6, Writer);
  }
  if (::gzclose_w(Writer) != Z_OK) {
    return Fail(7, Writer);
  }
  Writer = nullptr;

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(8);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(9, nullptr, FD);
  }
  if (::gzbuffer(Reader, 8 * 1024) != Z_OK || ::gzdirect(Reader) != 0) {
    return Fail(10, Reader);
  }
  // gzdirect has read ahead. The compressed offset excludes pending input.
  const z_off64_t BufferedOffset = ::gzoffset64(Reader);
  if (BufferedOffset < 0 || BufferedOffset >= ::lseek(FD, 0, SEEK_CUR) ||
      ::gzoffset(Reader) != BufferedOffset) {
    return Fail(18, Reader);
  }
  if (::gzclose_w(Reader) != Z_STREAM_ERROR) {
    return Fail(11, Reader);
  }

  char Line[96] {};
  if (::gzgets(Reader, Line, sizeof(Line)) != Line ||
      std::strcmp(Line, FirstLine) != 0) {
    return Fail(12, Reader);
  }
  if (::gzgets(Reader, Line, sizeof(Line)) != Line ||
      std::strcmp(Line, SecondLine) != 0) {
    return Fail(13, Reader);
  }
  if (::gzgets(Reader, Line, sizeof(Line)) != nullptr || ::gzeof(Reader) != 1 ||
      ::gzoffset64(Reader) != ::lseek(FD, 0, SEEK_CUR)) {
    return Fail(19, Reader);
  }
  if (::gzclose_r(Reader) != Z_OK) {
    return Fail(14, Reader);
  }

  // Seek without writing to exercise a large compressed offset without a
  // large fixture. gzdopen starts with a zero logical position at that offset.
  constexpr z_off64_t LargeOffset = (z_off64_t {1} << 33) + 37;
  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0 || ::lseek(FD, LargeOffset, SEEK_SET) != LargeOffset) {
    return Fail(25, nullptr, FD);
  }
  Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(26, nullptr, FD);
  }
  if (::gzoffset(Reader) != LargeOffset || ::gzoffset64(Reader) != LargeOffset ||
      ::gztell(Reader) != 0) {
    return Fail(27, Reader);
  }
  if (::gzclose_r(Reader) != Z_OK) {
    return Fail(28);
  }

  errno = EDOM;
  if (::gzoffset(nullptr) != -1 || ::gzoffset64(nullptr) != -1 || errno != EDOM) {
    return Fail(20);
  }

  int Pipe[2];
  if (::pipe(Pipe) != 0) {
    return Fail(21);
  }
  (void)::close(Pipe[1]);
  gzFile PipeReader = ::gzdopen(Pipe[0], "rb");
  if (!PipeReader) {
    return Fail(22, nullptr, Pipe[0]);
  }
  errno = EDOM;
  if (::gzoffset64(PipeReader) != -1 || errno != ESPIPE) {
    return Fail(23, PipeReader);
  }
  if (::gzclose(PipeReader) != Z_OK) {
    return Fail(24);
  }

  if (::unlink(FilePath) != 0) {
    return 15;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 16;
  }
  return 7;
}
