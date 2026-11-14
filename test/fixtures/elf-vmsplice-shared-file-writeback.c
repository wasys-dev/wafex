// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 -Wall -Wextra -Werror test/fixtures/elf-vmsplice-shared-file-writeback.c -o /tmp/elf-vmsplice-shared-file-writeback
//   /tmp/elf-vmsplice-shared-file-writeback
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

enum {
  GuestPageSize = 4096,
  FullOffset = 128,
  PartialOffset = 0,
  PrefixLength = GuestPageSize,
  FaultOffset = 512,
  FaultPrefixLength = 8,
};

static int Fail(const char* Stage) {
  fprintf(stderr, "vmsplice shared-file writeback failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static long Vmsplice(int PipeRead, const struct iovec* Vectors, unsigned long Count) {
  return syscall(SYS_vmsplice, PipeRead, (uintptr_t)Vectors, Count, 0UL);
}

int main(int Argc, char** Argv) {
  const int ExpectFEX = Argc > 1 && strcmp(Argv[1], "--expect-fex") == 0;
  static const unsigned char FullPayload[] = "vmsplice-shared-data";
  static const unsigned char SuffixPayload[] = "bad-tail";
  static const unsigned char FaultPayload[] = "fault-prefix";
  unsigned char PrefixPayload[GuestPageSize];
  unsigned char Observed[GuestPageSize] = {};
  for (size_t Index = 0; Index < sizeof(PrefixPayload); ++Index) {
    PrefixPayload[Index] = (unsigned char)(Index * 31U + 7U);
  }

  const int FileFD = memfd_create("fex-vmsplice-shared-file-writeback", MFD_CLOEXEC);
  if (FileFD < 0) {
    return Fail("memfd_create");
  }
  if (ftruncate(FileFD, GuestPageSize) != 0) {
    close(FileFD);
    return Fail("ftruncate");
  }
  unsigned char* Mapping = mmap(NULL, GuestPageSize, PROT_READ | PROT_WRITE, MAP_SHARED, FileFD, 0);
  if (Mapping == MAP_FAILED) {
    close(FileFD);
    return Fail("MAP_SHARED");
  }
  int PipeFDs[2] = {-1, -1};
  if (pipe(PipeFDs) != 0) {
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("pipe");
  }

  if (write(PipeFDs[1], FullPayload, sizeof(FullPayload)) != (ssize_t)sizeof(FullPayload)) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("write full payload to pipe");
  }
  const struct iovec FullVector = {.iov_base = Mapping + FullOffset, .iov_len = sizeof(FullPayload)};
  const long FullResult = Vmsplice(PipeFDs[0], &FullVector, 1);
  if (FullResult != (long)sizeof(FullPayload)) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("vmsplice complete shared-file destination");
  }
  if (msync(Mapping, GuestPageSize, MS_SYNC) != 0 ||
      pread(FileFD, Observed, sizeof(FullPayload), FullOffset) != (ssize_t)sizeof(FullPayload) ||
      memcmp(Observed, FullPayload, sizeof(FullPayload)) != 0) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("complete transfer msync/pread");
  }

  if (write(PipeFDs[1], PrefixPayload, sizeof(PrefixPayload)) != (ssize_t)sizeof(PrefixPayload) ||
      write(PipeFDs[1], SuffixPayload, sizeof(SuffixPayload)) != (ssize_t)sizeof(SuffixPayload)) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("write partial payload to pipe");
  }
  void* NoAccess = mmap(NULL, GuestPageSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (NoAccess == MAP_FAILED) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("PROT_NONE mmap");
  }
  const struct iovec PartialVectors[2] = {
    {.iov_base = Mapping + PartialOffset, .iov_len = sizeof(PrefixPayload)},
    {.iov_base = NoAccess, .iov_len = sizeof(SuffixPayload)},
  };
  const long PartialResult = Vmsplice(PipeFDs[0], PartialVectors, 2);
  if (PartialResult != PrefixLength) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(NoAccess, GuestPageSize);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("vmsplice partial prefix before bad destination");
  }
  memset(Observed, 0, sizeof(Observed));
  if (msync(Mapping, GuestPageSize, MS_SYNC) != 0 ||
      pread(FileFD, Observed, PrefixLength, PartialOffset) != PrefixLength ||
      memcmp(Observed, PrefixPayload, PrefixLength) != 0) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(NoAccess, GuestPageSize);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("partial prefix msync/pread");
  }

  if (close(PipeFDs[0]) != 0 || close(PipeFDs[1]) != 0 || pipe(PipeFDs) != 0) {
    munmap(NoAccess, GuestPageSize);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("reset pipe for same-buffer fault case");
  }
  if (write(PipeFDs[1], FaultPayload, sizeof(FaultPayload)) != (ssize_t)sizeof(FaultPayload)) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(NoAccess, GuestPageSize);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("write same-buffer fault payload");
  }
  const struct iovec FaultVectors[2] = {
    {.iov_base = Mapping + FaultOffset, .iov_len = FaultPrefixLength},
    {.iov_base = NoAccess, .iov_len = sizeof(FaultPayload) - FaultPrefixLength},
  };
  errno = 0;
  const long FaultResult = Vmsplice(PipeFDs[0], FaultVectors, 2);
  if (FaultResult != -1 || errno != EFAULT || memcmp(Mapping + FaultOffset, FaultPayload, FaultPrefixLength) != 0) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(NoAccess, GuestPageSize);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("negative EFAULT still copied destination prefix");
  }
  memset(Observed, 0, sizeof(Observed));
  if (msync(Mapping, GuestPageSize, MS_SYNC) != 0 ||
      pread(FileFD, Observed, FaultPrefixLength, FaultOffset) != FaultPrefixLength ||
      memcmp(Observed, FaultPayload, FaultPrefixLength) != 0) {
    close(PipeFDs[0]);
    close(PipeFDs[1]);
    munmap(NoAccess, GuestPageSize);
    munmap(Mapping, GuestPageSize);
    close(FileFD);
    return Fail("negative EFAULT prefix msync/pread");
  }

  if (close(PipeFDs[0]) != 0 || close(PipeFDs[1]) != 0 || munmap(NoAccess, GuestPageSize) != 0 ||
      munmap(Mapping, GuestPageSize) != 0 || close(FileFD) != 0) {
    return Fail("cleanup");
  }
  puts(ExpectFEX ? "FEX_VMSPLICE_SHARED_FILE_WRITEBACK_OK" : "NATIVE_VMSPLICE_SHARED_FILE_WRITEBACK_OK");
  return 7;
}
