// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 test/fixtures/elf-mremap-dontunmap.c -o /tmp/elf-mremap-dontunmap
//   /tmp/elf-mremap-dontunmap
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

enum {
  GuestPageSize = 4096,
  MappingLength = GuestPageSize * 2,
};

static int Fail(const char* Stage) {
  fprintf(stderr, "mremap DONTUNMAP failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static int CheckInvalidCases(void) {
  unsigned char* Source = mmap(NULL, MappingLength, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Source == MAP_FAILED) {
    return Fail("invalid-case mmap");
  }
  Source[0] = 0x5a;

  errno = 0;
  if (mremap(Source, MappingLength, GuestPageSize, MREMAP_MAYMOVE | MREMAP_DONTUNMAP) != MAP_FAILED ||
      errno != EINVAL) {
    munmap(Source, MappingLength);
    return Fail("DONTUNMAP unequal rounded lengths must return EINVAL");
  }
  if (Source[0] != 0x5a) {
    munmap(Source, MappingLength);
    return Fail("unequal-length error changed the source mapping");
  }

  errno = 0;
  if (mremap(Source, MappingLength, MappingLength, MREMAP_DONTUNMAP) != MAP_FAILED || errno != EINVAL) {
    munmap(Source, MappingLength);
    return Fail("DONTUNMAP without MAYMOVE must return EINVAL");
  }
  if (Source[0] != 0x5a) {
    munmap(Source, MappingLength);
    return Fail("missing-MAYMOVE error changed the source mapping");
  }

  errno = 0;
  if (mremap(Source, MappingLength, MappingLength, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP,
             Source) != MAP_FAILED ||
      errno != EINVAL) {
    munmap(Source, MappingLength);
    return Fail("fixed DONTUNMAP overlap must return EINVAL");
  }
  if (Source[0] != 0x5a) {
    munmap(Source, MappingLength);
    return Fail("overlap error changed the source mapping");
  }

  if (munmap(Source, MappingLength) != 0) {
    return Fail("invalid-case munmap");
  }
  return 0;
}

static int CheckMove(int FixedTarget) {
  unsigned char* Source = mmap(NULL, MappingLength, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Source == MAP_FAILED) {
    return Fail("source mmap");
  }
  Source[0] = 0x18;
  Source[GuestPageSize - 1] = 0x29;
  Source[GuestPageSize] = 0x3a;
  Source[MappingLength - 1] = 0x4b;

  unsigned char* RequestedTarget = NULL;
  int Flags = MREMAP_MAYMOVE | MREMAP_DONTUNMAP;
  if (FixedTarget) {
    RequestedTarget = mmap(NULL, MappingLength, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (RequestedTarget == MAP_FAILED) {
      munmap(Source, MappingLength);
      return Fail("fixed target mmap");
    }
    Flags |= MREMAP_FIXED;
  } else {
    // The fifth mremap argument is ignored without MREMAP_FIXED, including
    // for MREMAP_DONTUNMAP.
    RequestedTarget = (void*)(uintptr_t)UINTPTR_MAX;
  }

  void* Result = mremap(Source, MappingLength, MappingLength, Flags, RequestedTarget);
  if (Result == MAP_FAILED) {
    const int Error = errno;
    if (FixedTarget) {
      munmap(RequestedTarget, MappingLength);
    }
    munmap(Source, MappingLength);
    errno = Error;
    return Fail(FixedTarget ? "fixed DONTUNMAP" : "nonfixed DONTUNMAP");
  }

  unsigned char* Target = Result;
  if (Target == Source || (FixedTarget && Target != RequestedTarget)) {
    munmap(Target, MappingLength);
    munmap(Source, MappingLength);
    return Fail("mremap returned an invalid target");
  }
  if (Target[0] != 0x18 || Target[GuestPageSize - 1] != 0x29 ||
      Target[GuestPageSize] != 0x3a || Target[MappingLength - 1] != 0x4b) {
    munmap(Target, MappingLength);
    munmap(Source, MappingLength);
    return Fail("target did not retain source contents");
  }
  if (Source[0] != 0 || Source[GuestPageSize - 1] != 0 ||
      Source[GuestPageSize] != 0 || Source[MappingLength - 1] != 0) {
    munmap(Target, MappingLength);
    munmap(Source, MappingLength);
    return Fail("old address did not fault in as zero-filled memory");
  }

  Source[0] = 0xa5;
  Source[GuestPageSize] = 0xb6;
  if (Target[0] != 0x18 || Target[GuestPageSize] != 0x3a) {
    munmap(Target, MappingLength);
    munmap(Source, MappingLength);
    return Fail("old and new addresses still alias their data");
  }

  if (munmap(Source, MappingLength) != 0 || munmap(Target, MappingLength) != 0) {
    return Fail("move cleanup");
  }
  return 0;
}

static int CheckPrivateFileMove(void) {
  char Path[] = "/tmp/fex-mremap-dontunmap-XXXXXX";
  int FD = mkstemp(Path);
  if (FD < 0) {
    return Fail("file mkstemp");
  }

  unsigned char Contents[GuestPageSize];
  memset(Contents, 0x39, sizeof(Contents));
  if (write(FD, Contents, sizeof(Contents)) != sizeof(Contents)) {
    close(FD);
    unlink(Path);
    return Fail("file initialization");
  }

  int ObserverFD = open(Path, O_RDONLY | O_CLOEXEC);
  if (ObserverFD < 0) {
    close(FD);
    unlink(Path);
    return Fail("file observer open");
  }

  unsigned char* Source = mmap(NULL, GuestPageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  if (Source == MAP_FAILED) {
    close(ObserverFD);
    close(FD);
    unlink(Path);
    return Fail("private file mmap");
  }
  close(FD);

  Source[37] = 0xa5;
  void* Result = mremap(Source, GuestPageSize, GuestPageSize, MREMAP_MAYMOVE | MREMAP_DONTUNMAP,
                        (void*)(uintptr_t)UINTPTR_MAX);
  if (Result == MAP_FAILED) {
    const int Error = errno;
    munmap(Source, GuestPageSize);
    close(ObserverFD);
    unlink(Path);
    errno = Error;
    return Fail("private file DONTUNMAP");
  }

  unsigned char* Target = Result;
  unsigned char OriginalByte = 0;
  if (Target == Source || Target[37] != 0xa5 || Source[37] != 0x39 ||
      pread(ObserverFD, &OriginalByte, 1, 37) != 1 || OriginalByte != 0x39) {
    munmap(Target, GuestPageSize);
    munmap(Source, GuestPageSize);
    close(ObserverFD);
    unlink(Path);
    return Fail("private file source was not independently reloaded");
  }

  Source[38] = 0xb6;
  if (Target[38] != 0x39 || pread(ObserverFD, &OriginalByte, 1, 38) != 1 || OriginalByte != 0x39) {
    munmap(Target, GuestPageSize);
    munmap(Source, GuestPageSize);
    close(ObserverFD);
    unlink(Path);
    return Fail("private file remap did not preserve COW isolation");
  }

  if (munmap(Target, GuestPageSize) != 0 || munmap(Source, GuestPageSize) != 0) {
    close(ObserverFD);
    unlink(Path);
    return Fail("private file move cleanup");
  }
  close(ObserverFD);
  if (unlink(Path) != 0) {
    return Fail("private file unlink");
  }
  puts("MREMAP_FILE_DONTUNMAP_OK");
  return 0;
}

static int CheckPrivateFileGrow(int ForceMove) {
  char Path[] = "/tmp/fex-mremap-grow-XXXXXX";
  int FD = mkstemp(Path);
  if (FD < 0) {
    return Fail("grow mkstemp");
  }

  unsigned char Contents[GuestPageSize * 2];
  memset(Contents, 0x31, GuestPageSize);
  memset(Contents + GuestPageSize, 0x72, GuestPageSize);
  if (write(FD, Contents, sizeof(Contents)) != sizeof(Contents)) {
    close(FD);
    unlink(Path);
    return Fail("grow file initialization");
  }

  const uintptr_t RequestedBase = ForceMove ? UINT64_C(0x2100000000) : UINT64_C(0x2000000000);
  const uintptr_t ObserverBase = ForceMove ? UINT64_C(0x2400000000) : UINT64_C(0x2300000000);
  unsigned char* Source = mmap((void*)RequestedBase, GuestPageSize, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_FIXED_NOREPLACE, FD, 0);
  if (Source == MAP_FAILED) {
    close(FD);
    unlink(Path);
    return Fail("grow source mmap");
  }
  unsigned char* Observer = mmap((void*)ObserverBase, GuestPageSize, PROT_READ,
                                 MAP_PRIVATE | MAP_FIXED_NOREPLACE, FD, GuestPageSize);
  if (Observer == MAP_FAILED) {
    munmap(Source, GuestPageSize);
    close(FD);
    unlink(Path);
    return Fail("grow observer mmap");
  }

  unsigned char* Guard = MAP_FAILED;
  if (ForceMove) {
    Guard = mmap((void*)(RequestedBase + GuestPageSize), GuestPageSize, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (Guard == MAP_FAILED) {
      munmap(Observer, GuestPageSize);
      munmap(Source, GuestPageSize);
      close(FD);
      unlink(Path);
      return Fail("grow movement guard mmap");
    }
  }

  Source[41] = 0xa5;
  close(FD);
  unsigned char* Result = mremap(Source, GuestPageSize, GuestPageSize * 2, MREMAP_MAYMOVE, NULL);
  if (Result == MAP_FAILED) {
    const int Error = errno;
    if (Guard != MAP_FAILED) {
      munmap(Guard, GuestPageSize);
    }
    munmap(Observer, GuestPageSize);
    munmap(Source, GuestPageSize);
    unlink(Path);
    errno = Error;
    return Fail(ForceMove ? "private file moved grow" : "private file in-place grow");
  }

  if ((ForceMove && Result == Source) || (!ForceMove && Result != Source) || Result[41] != 0xa5 ||
      Result[GuestPageSize + 41] != 0x72) {
    munmap(Result, GuestPageSize * 2);
    if (Guard != MAP_FAILED) {
      munmap(Guard, GuestPageSize);
    }
    munmap(Observer, GuestPageSize);
    unlink(Path);
    return Fail("private file grow lost its source or tail contents");
  }

  Result[GuestPageSize + 41] = 0xb6;
  if (Observer[41] != 0x72) {
    munmap(Result, GuestPageSize * 2);
    if (Guard != MAP_FAILED) {
      munmap(Guard, GuestPageSize);
    }
    munmap(Observer, GuestPageSize);
    unlink(Path);
    return Fail("private file grow tail did not keep COW semantics");
  }

  if (munmap(Result, GuestPageSize * 2) != 0 ||
      (Guard != MAP_FAILED && munmap(Guard, GuestPageSize) != 0) || munmap(Observer, GuestPageSize) != 0) {
    unlink(Path);
    return Fail("private file grow cleanup");
  }
  if (unlink(Path) != 0) {
    return Fail("private file grow unlink");
  }
  puts(ForceMove ? "MREMAP_FILE_GROW_MOVE_OK" : "MREMAP_FILE_GROW_INPLACE_OK");
  return 0;
}

static int CheckSharedZeroLengthAlias(void) {
  int FD = memfd_create("fex-mremap-shared-alias", MFD_CLOEXEC);
  if (FD < 0) {
    return Fail("shared alias memfd_create");
  }
  if (ftruncate(FD, MappingLength) != 0) {
    close(FD);
    return Fail("shared alias ftruncate");
  }

  unsigned char* Source = mmap(NULL, MappingLength, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Source == MAP_FAILED) {
    close(FD);
    return Fail("shared alias source mmap");
  }
  Source[0] = 0x31;
  Source[1] = 0x42;
  close(FD);

  // A zero-length mremap of a shareable mapping creates another mapping of
  // the same backing and leaves the source VMA in place.
  unsigned char* Alias = mremap(Source, 0, GuestPageSize, MREMAP_MAYMOVE, (void*)(uintptr_t)UINTPTR_MAX);
  if (Alias == MAP_FAILED) {
    const int Error = errno;
    munmap(Source, MappingLength);
    errno = Error;
    return Fail("shared zero-length nonfixed alias");
  }
  if (Alias == Source || Alias[0] != 0x31 || Alias[1] != 0x42) {
    munmap(Alias, GuestPageSize);
    munmap(Source, MappingLength);
    return Fail("shared nonfixed alias initial contents");
  }
  Source[2] = 0x53;
  Alias[3] = 0x64;
  if (Alias[2] != 0x53 || Source[3] != 0x64) {
    munmap(Alias, GuestPageSize);
    munmap(Source, MappingLength);
    return Fail("shared nonfixed alias did not preserve backing identity");
  }

  unsigned char* FixedTarget = mmap(NULL, GuestPageSize, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (FixedTarget == MAP_FAILED) {
    munmap(Alias, GuestPageSize);
    munmap(Source, MappingLength);
    return Fail("shared alias fixed target mmap");
  }
  unsigned char* FixedAlias = mremap(Source, 0, GuestPageSize,
                                     MREMAP_MAYMOVE | MREMAP_FIXED, FixedTarget);
  if (FixedAlias == MAP_FAILED) {
    const int Error = errno;
    munmap(FixedTarget, GuestPageSize);
    munmap(Alias, GuestPageSize);
    munmap(Source, MappingLength);
    errno = Error;
    return Fail("shared zero-length fixed alias");
  }
  if (FixedAlias != FixedTarget || FixedAlias[2] != 0x53 || FixedAlias[3] != 0x64) {
    munmap(FixedAlias, GuestPageSize);
    munmap(Alias, GuestPageSize);
    munmap(Source, MappingLength);
    return Fail("shared fixed alias target contents");
  }
  FixedAlias[4] = 0x75;
  if (Source[4] != 0x75 || Alias[4] != 0x75) {
    munmap(FixedAlias, GuestPageSize);
    munmap(Alias, GuestPageSize);
    munmap(Source, MappingLength);
    return Fail("shared fixed alias did not retain the same backing");
  }

  if (munmap(FixedAlias, GuestPageSize) != 0 || munmap(Alias, GuestPageSize) != 0 ||
      munmap(Source, MappingLength) != 0) {
    return Fail("shared alias cleanup");
  }
  puts("MREMAP_SHARED_ZERO_ALIAS_OK");
  return 0;
}

int main(void) {
  if (CheckInvalidCases() != 0 || CheckMove(0) != 0 || CheckMove(1) != 0 || CheckPrivateFileMove() != 0 ||
      CheckPrivateFileGrow(0) != 0 || CheckPrivateFileGrow(1) != 0 || CheckSharedZeroLengthAlias() != 0) {
    return 1;
  }
  puts("MREMAP_DONTUNMAP_OK");
  return 7;
}
