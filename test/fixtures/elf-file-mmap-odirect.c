// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int fail(const char* Message) {
  perror(Message);
  return 1;
}

int main(int argc, char** argv) {
  if (argc > 2) {
    fputs("usage: elf-file-mmap-odirect [temporary-directory]\n", stderr);
    return 1;
  }
#ifndef O_DIRECT
  fputs("O_DIRECT is unavailable in this ABI\n", stderr);
  return 77;
#else
  const char* Directory = argc == 2 ? argv[1] : "/tmp";
  if (Directory[0] == '\0') {
    fputs("temporary directory must not be empty\n", stderr);
    return 1;
  }

  char Path[4096];
  const int PathLength = snprintf(Path, sizeof(Path), "%s/fex-mmap-odirect-XXXXXX", Directory);
  if (PathLength < 0 || (size_t)PathLength >= sizeof(Path)) {
    fputs("temporary file path is too long\n", stderr);
    return 1;
  }
  const int SeedFD = mkstemp(Path);
  if (SeedFD < 0) {
    return fail("mkstemp");
  }
  if (close(SeedFD) != 0) {
    unlink(Path);
    return fail("close seed fd");
  }

  const int FD = open(Path, O_RDWR | O_DIRECT | O_CLOEXEC);
  const int OpenError = errno;
  if (FD < 0) {
    unlink(Path);
    errno = OpenError;
    if (errno == EINVAL || errno == EOPNOTSUPP || errno == ENOTSUP) {
      fputs("O_DIRECT is unsupported by the test filesystem\n", stderr);
      return 77;
    }
    return fail("open O_DIRECT");
  }

  const long RawPageSize = sysconf(_SC_PAGESIZE);
  if (RawPageSize <= 0) {
    close(FD);
    unlink(Path);
    return fail("sysconf page size");
  }
  const size_t PageSize = (size_t)RawPageSize;
  if (PageSize > (size_t)INT64_MAX / 2) {
    close(FD);
    unlink(Path);
    fputs("host page size is too large for the fixture\n", stderr);
    return 1;
  }

  const off_t FileSize = (off_t)PageSize + 128;
  if (ftruncate(FD, FileSize) != 0) {
    close(FD);
    unlink(Path);
    return fail("ftruncate");
  }
  const int OriginalFlags = fcntl(FD, F_GETFL);
  if (OriginalFlags < 0 || (OriginalFlags & O_DIRECT) == 0) {
    close(FD);
    unlink(Path);
    fputs("O_DIRECT was not retained on the original fd\n", stderr);
    return 1;
  }
  const int BufferedReadFD = open(Path, O_RDONLY | O_CLOEXEC);
  if (BufferedReadFD < 0) {
    close(FD);
    unlink(Path);
    return fail("open buffered verification fd");
  }

  const size_t MappingLength = PageSize * 2;
  unsigned char* Mapping = mmap(NULL, MappingLength, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  const int MappingError = errno;
  if (unlink(Path) != 0) {
    if (Mapping != MAP_FAILED) {
      munmap(Mapping, MappingLength);
    }
    close(BufferedReadFD);
    close(FD);
    return fail("unlink mapped file");
  }
  if (Mapping == MAP_FAILED) {
    close(BufferedReadFD);
    close(FD);
    errno = MappingError;
    return fail("mmap O_DIRECT fd");
  }

  Mapping[PageSize + 127] = 0x5a;
  if (msync(Mapping + PageSize, PageSize, MS_SYNC) != 0) {
    munmap(Mapping, MappingLength);
    close(BufferedReadFD);
    close(FD);
    return fail("msync partial EOF page");
  }

  void* ReadBuffer = NULL;
  if (posix_memalign(&ReadBuffer, PageSize, PageSize) != 0) {
    munmap(Mapping, MappingLength);
    close(BufferedReadFD);
    close(FD);
    fputs("posix_memalign failed\n", stderr);
    return 1;
  }
  memset(ReadBuffer, 0, PageSize);
  const ssize_t ReadSize = pread(BufferedReadFD, ReadBuffer, PageSize, (off_t)PageSize);
  if (ReadSize != 128 || ((unsigned char*)ReadBuffer)[127] != 0x5a) {
    free(ReadBuffer);
    munmap(Mapping, MappingLength);
    close(BufferedReadFD);
    close(FD);
    if (ReadSize < 0) {
      return fail("pread O_DIRECT partial EOF");
    }
    fprintf(stderr, "unexpected direct read result: %zd\n", ReadSize);
    return 1;
  }
  free(ReadBuffer);

  const int FinalFlags = fcntl(FD, F_GETFL);
  if (FinalFlags < 0 || (FinalFlags & O_DIRECT) == 0 ||
      (FinalFlags & (O_ACCMODE | O_DIRECT)) != (OriginalFlags & (O_ACCMODE | O_DIRECT))) {
    munmap(Mapping, MappingLength);
    close(BufferedReadFD);
    close(FD);
    fputs("the original fd flags changed\n", stderr);
    return 1;
  }

  if (munmap(Mapping, MappingLength) != 0) {
    close(BufferedReadFD);
    close(FD);
    return fail("munmap");
  }
  if (close(BufferedReadFD) != 0) {
    close(FD);
    return fail("close buffered verification fd");
  }
  if (close(FD) != 0) {
    return fail("close O_DIRECT fd");
  }
  puts("MMAP_ODIRECT_OK");
  return 0;
#endif
}
