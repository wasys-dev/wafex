// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-gets.tmp";
constexpr char Payload[] = "first\nsecond\0inside\nlast-no-newline";
constexpr char FirstLine[] = "first\n";
constexpr char SecondLine[] = "second\0inside\n";
constexpr char PendingSkipLine[] = "cond\0inside\n";
constexpr char FinalPrefix[] = "last-no";
constexpr char FinalSuffix[] = "-newline";
constexpr char SuccessToken[] = "LIBZ_GZIP_GETS_OK\n";
constexpr std::size_t PayloadSize = sizeof(Payload) - 1;
constexpr std::size_t FirstLineSize = sizeof(FirstLine) - 1;
constexpr std::size_t SecondLineSize = sizeof(SecondLine) - 1;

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
  if (::gzwrite(Writer, Payload, PayloadSize) != static_cast<int>(PayloadSize)) {
    return Fail(3, Writer);
  }
  const int WriterClose = ::gzclose(Writer);
  Writer = nullptr;
  if (WriterClose != Z_OK) {
    return Fail(3);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(4);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(5, nullptr, FD);
  }

  char Byte = static_cast<char>(0x5a);
  errno = E2BIG;
  if (::gzgets(Reader, &Byte, 0) != nullptr || Byte != static_cast<char>(0x5a) ||
      errno != E2BIG) {
    return Fail(6, Reader);
  }
  if (::gzgets(Reader, &Byte, -1) != nullptr || Byte != static_cast<char>(0x5a) ||
      ::gzgets(Reader, nullptr, 8) != nullptr ||
      ::gzgets(Reader, &Byte, 1) != nullptr || Byte != static_cast<char>(0x5a) ||
      !PositionIs(Reader, 0)) {
    return Fail(7, Reader);
  }
  // A len-one call does not allocate the read buffers in pinned zlib, so a
  // subsequent pre-read buffer configuration must still succeed.
  if (::gzbuffer(Reader, 32768) != 0) {
    return Fail(8, Reader);
  }

  char Buffer[32];
  std::memset(Buffer, 0x6b, sizeof(Buffer));
  if (::gzgets(Reader, Buffer, sizeof(Buffer)) != Buffer ||
      std::memcmp(Buffer, FirstLine, FirstLineSize) != 0 ||
      Buffer[FirstLineSize] != '\0' ||
      !PositionIs(Reader, static_cast<z_off64_t>(FirstLineSize))) {
    return Fail(9, Reader);
  }

  std::memset(Buffer, 0x6b, sizeof(Buffer));
  if (::gzgets(Reader, Buffer, sizeof(Buffer)) != Buffer ||
      std::memcmp(Buffer, SecondLine, SecondLineSize) != 0 ||
      Buffer[SecondLineSize] != '\0' ||
      !PositionIs(Reader, static_cast<z_off64_t>(FirstLineSize + SecondLineSize))) {
    return Fail(10, Reader);
  }

  std::memset(Buffer, 0x6b, sizeof(Buffer));
  if (::gzgets(Reader, Buffer, 8) != Buffer ||
      std::memcmp(Buffer, FinalPrefix, sizeof(FinalPrefix) - 1) != 0 ||
      Buffer[sizeof(FinalPrefix) - 1] != '\0' ||
      !PositionIs(Reader, static_cast<z_off64_t>(FirstLineSize + SecondLineSize + 7))) {
    return Fail(11, Reader);
  }

  std::memset(Buffer, 0x6b, sizeof(Buffer));
  if (::gzgets(Reader, Buffer, sizeof(Buffer)) != Buffer ||
      std::memcmp(Buffer, FinalSuffix, sizeof(FinalSuffix) - 1) != 0 ||
      Buffer[sizeof(FinalSuffix) - 1] != '\0' ||
      !PositionIs(Reader, static_cast<z_off64_t>(PayloadSize))) {
    return Fail(12, Reader);
  }

  std::memset(Buffer, 0x6b, sizeof(Buffer));
  if (::gzgets(Reader, Buffer, sizeof(Buffer)) != nullptr ||
      Buffer[0] != static_cast<char>(0x6b) || ::gzeof(Reader) != 1) {
    return Fail(13, Reader);
  }
  const int ReaderClose = ::gzclose(Reader);
  Reader = nullptr;
  if (ReaderClose != Z_OK) {
    return Fail(13);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(14);
  }
  gzFile SeekReader = ::gzdopen(FD, "rb");
  if (!SeekReader) {
    return Fail(15, nullptr, FD);
  }
  if (::gzseek64(SeekReader, 8, SEEK_SET) != 8 || ::gztell64(SeekReader) != 8) {
    return Fail(16, SeekReader);
  }
  Byte = static_cast<char>(0x5a);
  if (::gzgets(SeekReader, &Byte, 1) != nullptr || Byte != static_cast<char>(0x5a) ||
      !PositionIs(SeekReader, 8)) {
    return Fail(17, SeekReader);
  }
  std::memset(Buffer, 0x6b, sizeof(Buffer));
  if (::gzgets(SeekReader, Buffer, sizeof(Buffer)) != Buffer ||
      std::memcmp(Buffer, PendingSkipLine, sizeof(PendingSkipLine) - 1) != 0 ||
      Buffer[sizeof(PendingSkipLine) - 1] != '\0' || !PositionIs(SeekReader, 20)) {
    return Fail(18, SeekReader);
  }
  const int SeekReaderClose = ::gzclose(SeekReader);
  SeekReader = nullptr;
  if (SeekReaderClose != Z_OK) {
    return Fail(19);
  }

  if (::unlink(FilePath) != 0) {
    return 20;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 21;
  }
  return 7;
}
