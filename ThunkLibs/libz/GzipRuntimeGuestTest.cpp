// SPDX-License-Identifier: MIT
#define _LARGEFILE64_SOURCE 1
#include <zlib.h>

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>

#ifdef gzoffset
#undef gzoffset
#endif
#ifdef gzopen
#undef gzopen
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

int CheckItemIO() {
  constexpr z_size_t ItemSize = 3;
  constexpr z_size_t PayloadSize = 2 * 65536 + 3;
  constexpr z_size_t WholeItems = PayloadSize / ItemSize;
  constexpr z_size_t Tail = PayloadSize % ItemSize;
  constexpr z_size_t OverflowCount = std::numeric_limits<z_size_t>::max() / 2 + 1;
  static_assert(Tail != 0);
  static unsigned char Input[PayloadSize];
  static unsigned char Output[PayloadSize + ItemSize];
  for (z_size_t I = 0; I < PayloadSize; ++I) {
    Input[I] = static_cast<unsigned char>(31 * I + I / 251);
  }
  std::memset(Output, 0xff, sizeof(Output));

  int FD = ::open(FilePath, O_CREAT | O_EXCL | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(29);
  }
  gzFile Writer = ::gzdopen(FD, "wb");
  if (!Writer) {
    return Fail(30, nullptr, FD);
  }
  int Error {};
  errno = EDOM;
  if (::gzfread(nullptr, 2, OverflowCount, Writer) != 0 ||
      ::gzfwrite(nullptr, 0, OverflowCount, Writer) != 0 ||
      ::gzfwrite(nullptr, OverflowCount, 0, Writer) != 0 ||
      ::gztell64(Writer) != 0 || errno != EDOM) {
    return Fail(31, Writer);
  }
  ::gzerror(Writer, &Error);
  if (Error != Z_OK || ::gzfwrite(nullptr, 2, OverflowCount, Writer) != 0 ||
      ::gzfwrite(Input, ItemSize, 1, Writer) != 0) {
    return Fail(32, Writer);
  }
  ::gzerror(Writer, &Error);
  if (Error != Z_STREAM_ERROR || ::gztell64(Writer) != 0) {
    return Fail(33, Writer);
  }
  ::gzclearerr(Writer);
  if (::gzfwrite(Input, ItemSize, WholeItems, Writer) != WholeItems ||
      ::gzfwrite(Input + WholeItems * ItemSize, 1, Tail, Writer) != Tail ||
      ::gztell64(Writer) != PayloadSize) {
    return Fail(34, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(35);
  }

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(36);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(37, nullptr, FD);
  }
  errno = EDOM;
  if (::gzfwrite(nullptr, 2, OverflowCount, Reader) != 0 ||
      ::gzfread(nullptr, 0, OverflowCount, Reader) != 0 ||
      ::gzfread(nullptr, OverflowCount, 0, Reader) != 0 ||
      ::gzfread(nullptr, 2, OverflowCount, nullptr) != 0 ||
      ::gztell64(Reader) != 0 || errno != EDOM) {
    return Fail(38, Reader);
  }
  ::gzerror(Reader, &Error);
  if (Error != Z_OK || ::gzfread(nullptr, 2, OverflowCount, Reader) != 0 ||
      ::gzfread(Output, ItemSize, 1, Reader) != 0) {
    return Fail(39, Reader);
  }
  ::gzerror(Reader, &Error);
  if (Error != Z_STREAM_ERROR || ::gztell64(Reader) != 0) {
    return Fail(40, Reader);
  }
  ::gzclearerr(Reader);
  // Items cross the staging chunk boundary and the final short item must
  // appear in the destination even though only complete items are counted.
  if (::gzfread(Output, ItemSize, WholeItems + 1, Reader) != WholeItems ||
      std::memcmp(Output, Input, PayloadSize) != 0 || Output[PayloadSize] != 0xff ||
      ::gztell64(Reader) != PayloadSize || ::gzeof(Reader) != 1) {
    return Fail(41, Reader);
  }
  if (::gzclose(Reader) != Z_OK || ::unlink(FilePath) != 0) {
    return Fail(42);
  }
  return 0;
}

int CheckPathOpen() {
  if (::chdir("/tmp") != 0) {
    return Fail(43);
  }
  constexpr const char* RelativePath = FilePath + sizeof("/tmp/") - 1;
  errno = EDOM;
  if (::gzopen(RelativePath, "wb+") != nullptr ||
      ::gzopen64(RelativePath, "rT") != nullptr ||
      ::gzopen(RelativePath, "e9x") != nullptr || errno != EDOM) {
    return Fail(44);
  }
  if (::gzopen64(RelativePath, "rb") != nullptr || errno != ENOENT) {
    return Fail(45);
  }
  const int StreamFD = ::open(".", O_RDONLY | O_DIRECTORY);
  if (StreamFD < 0) {
    return Fail(46);
  }
  errno = EDOM;
  if (::gzdopen(StreamFD, "r+") != nullptr || errno != EDOM ||
      ::fcntl(StreamFD, F_GETFD) < 0 || ::close(StreamFD) != 0) {
    return Fail(62);
  }

  gzFile Writer = ::gzopen(RelativePath, "wbe9F");
  if (!Writer) {
    return Fail(47);
  }
  if (::fcntl(StreamFD, F_GETFD) != FD_CLOEXEC || ::gzwrite(Writer, "first-", 6) != 6) {
    return Fail(48, Writer);
  }
  if (::gzclose(Writer) != Z_OK || ::fcntl(StreamFD, F_GETFD) != -1 || errno != EBADF) {
    return Fail(49);
  }
  if (::gzopen64(RelativePath, "wbx") != nullptr || errno != EEXIST) {
    return Fail(50);
  }

  Writer = ::gzopen64(RelativePath, "ab");
  if (!Writer) {
    return Fail(51);
  }
  if (::gzoffset64(Writer) <= 0 || ::gztell64(Writer) != 0 ||
      ::gzwrite(Writer, "second", 6) != 6) {
    return Fail(52, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(53);
  }

  // The last access mode wins, and x has no effect for a read-only open.
  gzFile Reader = ::gzopen64(RelativePath, "warbxQ");
  if (!Reader) {
    return Fail(54);
  }
  char Buffer[16] {};
  if (::gzread(Reader, Buffer, sizeof(Buffer)) != 12 ||
      std::memcmp(Buffer, "first-second", 12) != 0) {
    return Fail(55, Reader);
  }
  if (::gzclose(Reader) != Z_OK) {
    return Fail(56);
  }

  Writer = ::gzopen(RelativePath, "wT");
  if (!Writer) {
    return Fail(57);
  }
  if (::gzwrite(Writer, "raw", 3) != 3) {
    return Fail(58, Writer);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(59);
  }
  const int RawFD = ::open(RelativePath, O_RDONLY);
  if (RawFD < 0 || ::read(RawFD, Buffer, sizeof(Buffer)) != 3 ||
      std::memcmp(Buffer, "raw", 3) != 0) {
    return Fail(60, nullptr, RawFD);
  }
  if (::close(RawFD) != 0 || ::unlink(RelativePath) != 0) {
    return Fail(61);
  }
  return 0;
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
  if (const int ItemsFailure = CheckItemIO()) {
    return ItemsFailure;
  }
  if (const int PathFailure = CheckPathOpen()) {
    return PathFailure;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 16;
  }
  return 7;
}
