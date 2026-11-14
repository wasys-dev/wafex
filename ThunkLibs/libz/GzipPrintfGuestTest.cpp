// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-printf.tmp";
constexpr char SuccessToken[] = "LIBZ_GZIP_PRINTF_OK\n";

int CallVprintf(gzFile File, const char* Format, ...) {
  va_list Arguments;
  va_start(Arguments, Format);
  const int Result = ::gzvprintf(File, Format, Arguments);
  va_end(Arguments);
  return Result;
}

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

  int PrintedCount = -1;
  const int First = ::gzprintf(Writer, "x:%s:%c:%c%n!", "guest", 0, 0xff, &PrintedCount);
  constexpr std::array<uint8_t, 12> FirstBytes {
    'x', ':', 'g', 'u', 'e', 's', 't', ':', 0x00, ':', 0xff, '!',
  };
  if (First != static_cast<int>(FirstBytes.size()) || PrintedCount != 11 ||
      !PositionIs(Writer, static_cast<z_off64_t>(FirstBytes.size()))) {
    return Fail(3, Writer);
  }

  int VprintfCount = -1;
  const int Second = CallVprintf(Writer, "|%s|%d|%c%n", "v", 42, 'Z', &VprintfCount);
  constexpr std::array<uint8_t, 7> SecondBytes {'|', 'v', '|', '4', '2', '|', 'Z'};
  if (Second != static_cast<int>(SecondBytes.size()) ||
      VprintfCount != static_cast<int>(SecondBytes.size()) ||
      !PositionIs(Writer, static_cast<z_off64_t>(FirstBytes.size() + SecondBytes.size()))) {
    return Fail(4, Writer);
  }

  int EmptyCount = -1;
  if (::gzprintf(Writer, "%n", &EmptyCount) != 0 || EmptyCount != 0 ||
      !PositionIs(Writer, static_cast<z_off64_t>(FirstBytes.size() + SecondBytes.size()))) {
    return Fail(5, Writer);
  }

  std::array<char, 8193> Oversize {};
  Oversize.fill('o');
  Oversize.back() = '\0';
  int OversizeCount = -1;
  if (::gzprintf(Writer, "%s%n", Oversize.data(), &OversizeCount) != 0 ||
      OversizeCount != 8192 ||
      !PositionIs(Writer, static_cast<z_off64_t>(FirstBytes.size() + SecondBytes.size()))) {
    return Fail(6, Writer);
  }

  int Error = Z_STREAM_ERROR;
  if (!::gzerror(Writer, &Error) || Error != Z_OK) {
    return Fail(7, Writer);
  }

  constexpr char Tail[] = "<tail>";
  if (::gzprintf(Writer, "%s", Tail) != static_cast<int>(sizeof(Tail) - 1) ||
      !PositionIs(Writer, static_cast<z_off64_t>(FirstBytes.size() + SecondBytes.size() +
                                                sizeof(Tail) - 1))) {
    return Fail(8, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(9);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(10);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(11, nullptr, FD);
  }

  std::array<uint8_t, FirstBytes.size() + SecondBytes.size() + sizeof(Tail) - 1> Expected {};
  std::memcpy(Expected.data(), FirstBytes.data(), FirstBytes.size());
  std::memcpy(Expected.data() + FirstBytes.size(), SecondBytes.data(), SecondBytes.size());
  std::memcpy(Expected.data() + FirstBytes.size() + SecondBytes.size(), Tail, sizeof(Tail) - 1);

  std::array<uint8_t, Expected.size()> Output {};
  const int Read = ::gzread(Reader, Output.data(), static_cast<unsigned>(Output.size()));
  if (Read != static_cast<int>(Expected.size()) || Output != Expected ||
      !PositionIs(Reader, static_cast<z_off64_t>(Expected.size())) || gzgetc(Reader) != -1) {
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
