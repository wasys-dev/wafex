// SPDX-License-Identifier: MIT
#include <zlib.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {
constexpr char FilePath[] = "/tmp/fex-libz-gzip-puts.tmp";
constexpr char First[] = "alpha";
constexpr char Second[] = " beta";
constexpr char AcrossPage[] = " gamma across guest page boundary";
constexpr char Complete[] = "alpha beta gamma across guest page boundary";
constexpr char SuccessToken[] = "LIBZ_GZIP_PUTS_OK\n";
constexpr std::size_t CompleteSize = sizeof(Complete) - 1;

int Fail(int Code, gzFile File = nullptr, int FD = -1, void* Mapping = MAP_FAILED,
         std::size_t MappingSize = 0) {
  if (File) {
    (void)::gzclose(File);
  } else if (FD >= 0) {
    (void)::close(FD);
  }
  if (Mapping != MAP_FAILED) {
    (void)::munmap(Mapping, MappingSize);
  }
  (void)::unlink(FilePath);
  return Code;
}

bool ReadExact(gzFile File, char* Output, std::size_t Length) {
  std::size_t Offset {};
  while (Offset != Length) {
    const int Result = ::gzread(File, Output + Offset, static_cast<unsigned>(Length - Offset));
    if (Result <= 0 || static_cast<std::size_t>(Result) > Length - Offset) {
      return false;
    }
    Offset += static_cast<std::size_t>(Result);
  }
  return true;
}
} // namespace

int main() {
  (void)::unlink(FilePath);
  const long PageSizeResult = ::sysconf(_SC_PAGESIZE);
  if (PageSizeResult <= 0) {
    return Fail(1);
  }
  const std::size_t PageSize = static_cast<std::size_t>(PageSizeResult);
  if (PageSize > static_cast<std::size_t>(-1) / 2) {
    return Fail(2);
  }
  const std::size_t MappingSize = PageSize * 2;
  void* Mapping = ::mmap(nullptr, MappingSize, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Mapping == MAP_FAILED) {
    return Fail(3);
  }
  if (PageSize <= sizeof(AcrossPage)) {
    return Fail(4, nullptr, -1, Mapping, MappingSize);
  }
  char* CrossPageString = static_cast<char*>(Mapping) + PageSize - 5;
  std::memcpy(CrossPageString, AcrossPage, sizeof(AcrossPage));

  int FD = ::open(FilePath, O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (FD < 0) {
    return Fail(5, nullptr, -1, Mapping, MappingSize);
  }
  gzFile Writer = ::gzdopen(FD, "wb");
  if (!Writer) {
    return Fail(6, nullptr, FD, Mapping, MappingSize);
  }
  FD = -1;

  if (::gzputs(Writer, First) != static_cast<int>(sizeof(First) - 1) ||
      ::gztell64(Writer) != static_cast<z_off64_t>(sizeof(First) - 1)) {
    return Fail(7, Writer, -1, Mapping, MappingSize);
  }
  if (::gzputs(Writer, "") != 0 || ::gztell64(Writer) != static_cast<z_off64_t>(sizeof(First) - 1)) {
    return Fail(8, Writer, -1, Mapping, MappingSize);
  }
  if (::gzputs(Writer, Second) != static_cast<int>(sizeof(Second) - 1) ||
      ::gztell64(Writer) != static_cast<z_off64_t>(sizeof(First) + sizeof(Second) - 2)) {
    return Fail(9, Writer, -1, Mapping, MappingSize);
  }
  if (::gzputs(Writer, CrossPageString) != static_cast<int>(sizeof(AcrossPage) - 1) ||
      ::gztell64(Writer) != static_cast<z_off64_t>(CompleteSize)) {
    return Fail(10, Writer, -1, Mapping, MappingSize);
  }
  if (::gzclose(Writer) != Z_OK) {
    return Fail(11, nullptr, -1, Mapping, MappingSize);
  }
  Writer = nullptr;

  FD = ::open(FilePath, O_RDONLY);
  if (FD < 0) {
    return Fail(12, nullptr, -1, Mapping, MappingSize);
  }
  gzFile Reader = ::gzdopen(FD, "rb");
  if (!Reader) {
    return Fail(13, nullptr, FD, Mapping, MappingSize);
  }
  FD = -1;
  char Output[CompleteSize] {};
  if (!ReadExact(Reader, Output, sizeof(Output)) ||
      std::memcmp(Output, Complete, CompleteSize) != 0 ||
      ::gztell64(Reader) != static_cast<z_off64_t>(CompleteSize)) {
    return Fail(14, Reader, -1, Mapping, MappingSize);
  }
  char Extra {};
  const int ExtraRead = ::gzread(Reader, &Extra, 1);
  const int ReaderClose = ::gzclose(Reader);
  Reader = nullptr;
  if (ExtraRead != 0 || ReaderClose != Z_OK) {
    return Fail(15, nullptr, -1, Mapping, MappingSize);
  }
  if (::munmap(Mapping, MappingSize) != 0) {
    return Fail(16);
  }
  if (::unlink(FilePath) != 0) {
    return 17;
  }
  if (::write(STDOUT_FILENO, SuccessToken, sizeof(SuccessToken) - 1) !=
      static_cast<ssize_t>(sizeof(SuccessToken) - 1)) {
    return 18;
  }
  return 7;
}
