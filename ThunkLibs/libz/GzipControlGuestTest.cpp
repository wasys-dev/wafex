// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-control.tmp";
constexpr char Payload[] = "read through eof, clear flags, rewind, and read again";
constexpr std::size_t PayloadSize = sizeof(Payload) - 1;
constexpr char SuccessToken[] = "LIBZ_GZIP_CONTROL_OK\n";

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

bool ReadPayload(gzFile Reader) {
  char Buffer[7] {};
  std::size_t Total {};
  for (;;) {
    const int Result = ::gzread(Reader, Buffer, sizeof(Buffer));
    if (Result < 0) {
      return false;
    }
    if (Result == 0) {
      break;
    }
    if (static_cast<std::size_t>(Result) > PayloadSize - Total ||
        std::memcmp(Buffer, Payload + Total, static_cast<std::size_t>(Result)) != 0) {
      return false;
    }
    Total += static_cast<std::size_t>(Result);
  }
  return Total == PayloadSize && PositionIs(Reader, static_cast<z_off64_t>(PayloadSize));
}
} // namespace

int main() {
  if (::gzeof(nullptr) != 0 || ::gzrewind(nullptr) != -1) {
    return 1;
  }
  ::gzclearerr(nullptr);

  (void)::unlink(FilePath);
  int FD = ::open(FilePath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(2);
  }
  gzFile Writer = ::gzdopen(FD, "wb");
  if (!Writer) {
    return Fail(3, nullptr, FD);
  }
  if (::gzeof(Writer) != 0 || ::gzwrite(Writer, Payload, PayloadSize) != PayloadSize ||
      !PositionIs(Writer, static_cast<z_off64_t>(PayloadSize))) {
    return Fail(4, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(5);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(6);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(7, nullptr, FD);
  }
  if (::gzeof(Reader) != 0 || !ReadPayload(Reader) || ::gzeof(Reader) != 1) {
    return Fail(8, Reader);
  }
  const z_off64_t PositionAtEOF = ::gztell64(Reader);
  if (PositionAtEOF != static_cast<z_off64_t>(PayloadSize) || !PositionIs(Reader, PositionAtEOF)) {
    return Fail(9, Reader);
  }

  ::gzclearerr(Reader);
  if (::gzeof(Reader) != 0 || ::gztell64(Reader) != PositionAtEOF ||
      !PositionIs(Reader, PositionAtEOF)) {
    return Fail(10, Reader);
  }
  if (::gzrewind(Reader) != 0 || ::gzeof(Reader) != 0 || ::gztell64(Reader) != 0 ||
      !PositionIs(Reader, 0)) {
    return Fail(11, Reader);
  }
  if (!ReadPayload(Reader) || ::gzeof(Reader) != 1) {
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
