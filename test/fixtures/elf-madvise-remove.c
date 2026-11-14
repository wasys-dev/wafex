// SPDX-License-Identifier: MIT
/* Native reference build:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none \
 *     test/fixtures/elf-madvise-remove.c -o /tmp/elf-madvise-remove
 *   /tmp/elf-madvise-remove
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MADV_REMOVE
#define MADV_REMOVE 9
#endif

enum {
  PAGE_SIZE = 4096,
  FILE_SIZE = PAGE_SIZE * 2,
};

static int Fail(int Code) {
  return Code;
}

static int CreateTestFile(uint64_t Size) {
  int FD;
#ifdef TEST_FILE_PATH
  char Path[] = TEST_FILE_PATH;
  FD = mkstemp(Path);
  if (FD >= 0 && unlink(Path) != 0) {
    const int Error = errno;
    (void)close(FD);
    errno = Error;
    return -1;
  }
#else
  FD = memfd_create("madvise-remove", 0);
#endif
  if (FD < 0) {
    return -1;
  }
  if (ftruncate(FD, (off_t)Size) != 0) {
    const int Error = errno;
    (void)close(FD);
    errno = Error;
    return -1;
  }
  return FD;
}

#ifdef TEST_PARTIAL_EOF
static int CheckPartialEOF(void) {
  const uint64_t FileBytes = 1024;
  int FD = CreateTestFile(FileBytes);
  if (FD < 0) {
    return 30;
  }
  uint8_t* Mapping = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Mapping == MAP_FAILED) {
    (void)close(FD);
    return 31;
  }

  Mapping[0] = 0x51;
  Mapping[FileBytes - 1] = 0x52;
  Mapping[FileBytes] = 0x63;
  Mapping[2048] = 0x74;
  Mapping[PAGE_SIZE - 1] = 0x85;
  (void)fprintf(stderr, "PARTIAL_EOF_BEFORE tail=%02x,%02x,%02x,%02x,%02x\n", Mapping[0], Mapping[FileBytes - 1],
                Mapping[FileBytes], Mapping[2048], Mapping[PAGE_SIZE - 1]);

  errno = 0;
  const int AdviceResult = madvise(Mapping, PAGE_SIZE, MADV_REMOVE);
  const int AdviceError = errno;
  struct stat Status = {0};
  if (fstat(FD, &Status) != 0) {
    (void)munmap(Mapping, PAGE_SIZE);
    (void)close(FD);
    return 33;
  }
  (void)fprintf(stderr,
                "PARTIAL_EOF_REMOVE result=%d errno=%d size=%lld tail=%02x,%02x,%02x,%02x,%02x\n",
                AdviceResult, AdviceError, (long long)Status.st_size, Mapping[0], Mapping[FileBytes - 1], Mapping[FileBytes],
                Mapping[2048], Mapping[PAGE_SIZE - 1]);
  (void)munmap(Mapping, PAGE_SIZE);
  (void)close(FD);
  return 0;
}
#endif

int main(void) {
  int FD = -1;
  uint8_t* SharedReadOnly = MAP_FAILED;
  uint8_t* SharedWritable = MAP_FAILED;
  uint8_t* Private = MAP_FAILED;
  int Status = 0;
  uint8_t Initial[FILE_SIZE];
  uint8_t FileBytes[16];
  struct stat Stat = {0};

  memset(Initial, 0x31, PAGE_SIZE);
  memset(Initial + PAGE_SIZE, 0xa7, PAGE_SIZE);

  FD = CreateTestFile(FILE_SIZE);
  if (FD < 0) {
    Status = 11;
    goto Cleanup;
  }
  if (ftruncate(FD, FILE_SIZE) != 0 || pwrite(FD, Initial, sizeof(Initial), 0) != (ssize_t)sizeof(Initial)) {
    Status = 12;
    goto Cleanup;
  }

  // VM_MAYWRITE comes from the read-write descriptor even though this view
  // currently has PROT_READ only; MADV_REMOVE must use the VMA's maximum access.
  SharedReadOnly = mmap(NULL, FILE_SIZE, PROT_READ, MAP_SHARED, FD, 0);
  SharedWritable = mmap(NULL, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (SharedReadOnly == MAP_FAILED || SharedWritable == MAP_FAILED) {
    Status = 13;
    goto Cleanup;
  }
  if (SharedReadOnly[0] != 0x31 || SharedReadOnly[PAGE_SIZE] != 0xa7 || SharedWritable[PAGE_SIZE + 15] != 0xa7) {
    Status = 14;
    goto Cleanup;
  }

  if (madvise(SharedReadOnly + PAGE_SIZE, PAGE_SIZE, MADV_REMOVE) != 0) {
    fprintf(stderr, "MADV_REMOVE failed with errno=%d\n", errno);
    Status = 15;
    goto Cleanup;
  }
  if (SharedReadOnly[0] != 0x31 || SharedWritable[0] != 0x31 || SharedReadOnly[PAGE_SIZE] != 0 ||
      SharedReadOnly[FILE_SIZE - 1] != 0 || SharedWritable[PAGE_SIZE + 15] != 0) {
    Status = 16;
    goto Cleanup;
  }
  memset(FileBytes, 0xff, sizeof(FileBytes));
  if (pread(FD, FileBytes, sizeof(FileBytes), PAGE_SIZE) != (ssize_t)sizeof(FileBytes)) {
    Status = 17;
    goto Cleanup;
  }
  for (size_t Index = 0; Index < sizeof(FileBytes); ++Index) {
    if (FileBytes[Index] != 0) {
      Status = 18;
      goto Cleanup;
    }
  }
  if (fstat(FD, &Stat) != 0 || Stat.st_size != FILE_SIZE) {
    Status = 19;
    goto Cleanup;
  }

  // A write after the hole punch must still be shared by both views and the file.
  SharedWritable[PAGE_SIZE + 8] = 0x5c;
  if (msync(SharedWritable + PAGE_SIZE, PAGE_SIZE, MS_SYNC) != 0 || SharedReadOnly[PAGE_SIZE + 8] != 0x5c) {
    Status = 20;
    goto Cleanup;
  }
  memset(FileBytes, 0, sizeof(FileBytes));
  if (pread(FD, FileBytes, sizeof(FileBytes), PAGE_SIZE) != (ssize_t)sizeof(FileBytes) || FileBytes[8] != 0x5c) {
    Status = 21;
    goto Cleanup;
  }

  Private = mmap(NULL, PAGE_SIZE, PROT_READ, MAP_PRIVATE, FD, 0);
  if (Private == MAP_FAILED) {
    Status = 22;
    goto Cleanup;
  }
  errno = 0;
  if (madvise(Private, PAGE_SIZE, MADV_REMOVE) != -1 || errno != EACCES) {
    Status = 23;
    goto Cleanup;
  }

Cleanup:
  if (Private != MAP_FAILED) (void)munmap(Private, PAGE_SIZE);
  if (SharedWritable != MAP_FAILED) (void)munmap(SharedWritable, FILE_SIZE);
  if (SharedReadOnly != MAP_FAILED) (void)munmap(SharedReadOnly, FILE_SIZE);
  if (FD >= 0) (void)close(FD);
  if (Status != 0) {
    return Fail(Status);
  }

#ifdef TEST_PARTIAL_EOF
  Status = CheckPartialEOF();
  if (Status != 0) {
    return Fail(Status);
  }
#endif

  static const char Success[] = "MADVISE_REMOVE_SHARED_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != (ssize_t)(sizeof(Success) - 1)) {
    return 24;
  }
  return 7;
}
