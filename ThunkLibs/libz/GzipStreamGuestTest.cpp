// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-stream.tmp";
constexpr char Payload[] = "gzip stream bytes span multiple input and output calls\0with a binary tail";
constexpr std::size_t PayloadSize = sizeof(Payload) - 1;
constexpr char SuccessToken[] = "LIBZ_GZIP_STREAM_OK\n";

bool PrefixIsSane(gzFile File, z_off64_t Position) {
#if defined(FEXWASM_GZIP_GUEST_TEST)
  return File && File->have == 0 && File->next == nullptr && File->pos == Position;
#else
  // Native zlib exposes its internal gzFile prefix. In particular, gzwrite
  // is allowed to leave `next` pointing into its private compression buffer.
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
  if (!PrefixIsSane(Writer, 0)) {
    return Fail(3, Writer);
  }

  constexpr unsigned FirstChunk = 17;
  const int FirstWrite = ::gzwrite(Writer, Payload, FirstChunk);
  if (FirstWrite != static_cast<int>(FirstChunk) ||
      !PrefixIsSane(Writer, static_cast<z_off64_t>(FirstChunk))) {
    std::fprintf(stderr, "first gzwrite=%d have=%u next=%p pos=%lld\n", FirstWrite,
                 Writer->have, static_cast<void*>(Writer->next),
                 static_cast<long long>(Writer->pos));
    return Fail(4, Writer);
  }

  const unsigned SecondChunk = static_cast<unsigned>(PayloadSize - FirstChunk);
  const int SecondWrite = ::gzwrite(Writer, Payload + FirstChunk, SecondChunk);
  if (SecondWrite != static_cast<int>(SecondChunk) ||
      !PrefixIsSane(Writer, static_cast<z_off64_t>(PayloadSize))) {
    return Fail(5, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(6);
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
  if (!PrefixIsSane(Reader, 0)) {
    return Fail(9, Reader);
  }

  char Output[PayloadSize] {};
  const int FirstRead = ::gzread(Reader, Output, 23);
  if (FirstRead != 23 || std::memcmp(Output, Payload, 23) != 0 ||
      !PrefixIsSane(Reader, FirstRead)) {
    return Fail(10, Reader);
  }

  const int SecondRead = ::gzread(Reader, Output + FirstRead,
                                  static_cast<unsigned>(PayloadSize - FirstRead));
  if (SecondRead != static_cast<int>(PayloadSize - FirstRead) ||
      std::memcmp(Output, Payload, PayloadSize) != 0 ||
      !PrefixIsSane(Reader, static_cast<z_off64_t>(PayloadSize))) {
    return Fail(11, Reader);
  }

  char Tail {};
  if (::gzread(Reader, &Tail, 1) != 0 ||
      !PrefixIsSane(Reader, static_cast<z_off64_t>(PayloadSize))) {
    return Fail(12, Reader);
  }
  if (::gzclose(Reader) != Z_OK) {
    return Fail(13);
  }
  if (::unlink(FilePath) != 0) {
    return Fail(14);
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 15;
  }
  return 7;
}
