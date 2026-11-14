// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-errno.tmp";
constexpr char Payload[] = "errno survives gzip bridge housekeeping";
constexpr char SuccessToken[] = "LIBZ_GZIP_ERRNO_OK\n";
constexpr int SentinelErrno = E2BIG;

int Fail(int Code, gzFile File = nullptr, int FD = -1) {
  if (File) {
    (void)::gzclose(File);
  } else if (FD >= 0) {
    (void)::close(FD);
  }
  (void)::unlink(FilePath);
  std::fprintf(stderr, "LIBZ_GZIP_ERRNO_FAIL code=%d errno=%d\n", Code, errno);
  return Code;
}

bool Preserves(int Result, int Expected) {
  return Result == Expected && errno == SentinelErrno;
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

  errno = SentinelErrno;
  if (!Preserves(::gzwrite(Writer, Payload, sizeof(Payload) - 1), sizeof(Payload) - 1)) {
    return Fail(3, Writer);
  }
  int ErrorCode = -1;
  errno = SentinelErrno;
  const char* InitialError = ::gzerror(Writer, &ErrorCode);
  if (!InitialError || ErrorCode != Z_OK || InitialError[0] != '\0' ||
      errno != SentinelErrno) {
    return Fail(4, Writer);
  }
  errno = SentinelErrno;
  const char* ReusedError = ::gzerror(Writer, nullptr);
  if (!ReusedError || ReusedError[0] != '\0' || errno != SentinelErrno) {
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

  errno = SentinelErrno;
  if (!Preserves(static_cast<int>(::gzseek64(Reader, 0, SEEK_SET)), 0)) {
    return Fail(9, Reader);
  }
  char Output[sizeof(Payload)] {};
  errno = SentinelErrno;
  if (!Preserves(::gzread(Reader, Output, sizeof(Payload) - 1), sizeof(Payload) - 1) ||
      std::memcmp(Output, Payload, sizeof(Payload) - 1) != 0) {
    return Fail(10, Reader);
  }
  errno = SentinelErrno;
  if (::gzclose(Reader) != Z_OK || errno != SentinelErrno) {
    return Fail(11);
  }
  if (::unlink(FilePath) != 0) {
    return Fail(12);
  }

  constexpr int BadFDStart = 1000000;
  int BadFD = BadFDStart;
  while (::fcntl(BadFD, F_GETFD) != -1 || errno != EBADF) {
    if (BadFD == BadFDStart + 1024) {
      return Fail(13);
    }
    ++BadFD;
  }

  // zlib accepts the positive descriptor at open time and reports the real
  // EBADF when the stream first reads or closes it.
  errno = SentinelErrno;
  gzFile Invalid = ::gzdopen(BadFD, "rb");
  if (!Invalid) {
    return Fail(14);
  }
  char Byte {};
  errno = SentinelErrno;
  if (::gzread(Invalid, &Byte, 1) != -1 || errno != EBADF) {
    return Fail(15, Invalid);
  }
  errno = SentinelErrno;
  ErrorCode = -1;
  const char* InvalidError = ::gzerror(Invalid, &ErrorCode);
  if (!InvalidError || ErrorCode != Z_ERRNO || errno != SentinelErrno) {
    return Fail(16, Invalid);
  }
  errno = SentinelErrno;
  const char* ReusedInvalidError = ::gzerror(Invalid, nullptr);
  if (!ReusedInvalidError || errno != SentinelErrno) {
    return Fail(17, Invalid);
  }
  errno = SentinelErrno;
  const int CloseStatus = ::gzclose(Invalid);
  if (CloseStatus != Z_ERRNO || errno != EBADF) {
    return Fail(18);
  }

  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return Fail(19);
  }
  return 7;
}
