// SPDX-License-Identifier: MIT
// Build with: cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-shared-unpositioned-write.c -o /tmp/elf-shared-unpositioned-write
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

enum { PAGE_SIZE_GUEST = 4096 };

static const char *Stage;

static int Fail(int FD, unsigned char *SharedA, unsigned char *SharedB, unsigned char *Private, unsigned char *Appended) {
  if (Appended != MAP_FAILED) {
    (void)munmap(Appended, PAGE_SIZE_GUEST);
  }
  if (Private != MAP_FAILED) {
    (void)munmap(Private, PAGE_SIZE_GUEST);
  }
  if (SharedB != MAP_FAILED) {
    (void)munmap(SharedB, PAGE_SIZE_GUEST);
  }
  if (SharedA != MAP_FAILED) {
    (void)munmap(SharedA, PAGE_SIZE_GUEST);
  }
  if (FD >= 0) {
    (void)close(FD);
  }
  dprintf(STDERR_FILENO, "unpositioned shared-file write failure: %s (errno=%d)\n", Stage ? Stage : "unknown", errno);
  return 1;
}

int main(void) {
  int FD = memfd_create("fex-unpositioned-write", MFD_CLOEXEC);
  if (FD < 0) {
    Stage = "memfd_create";
    return Fail(FD, MAP_FAILED, MAP_FAILED, MAP_FAILED, MAP_FAILED);
  }
  if (ftruncate(FD, PAGE_SIZE_GUEST) != 0) {
    Stage = "ftruncate";
    return Fail(FD, MAP_FAILED, MAP_FAILED, MAP_FAILED, MAP_FAILED);
  }

  unsigned char *SharedA = mmap(NULL, PAGE_SIZE_GUEST, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  unsigned char *SharedB = mmap(NULL, PAGE_SIZE_GUEST, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  unsigned char *Private = mmap(NULL, PAGE_SIZE_GUEST, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  unsigned char *Appended = MAP_FAILED;
  if (SharedA == MAP_FAILED || SharedB == MAP_FAILED || Private == MAP_FAILED) {
    Stage = "mmap aliases";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }

  // Keep private COW bytes distinct while dirtying several offsets in the
  // shared aliases before the unpositioned host writes.
  Private[100] = 'p';
  Private[200] = 'c';
  Private[400] = 'q';
  SharedA[100] = 'd';
  SharedA[300] = 'D';
  if (lseek(FD, 100, SEEK_SET) != 100) {
    Stage = "seek before write";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }
  if (write(FD, "W", 1) != 1) {
    Stage = "write at current OFD offset";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }
  if (lseek(FD, 0, SEEK_CUR) != 101 || SharedA[100] != 'W' || SharedB[100] != 'W' ||
      SharedA[300] != 'D' || SharedB[300] != 'D' || Private[100] != 'p') {
    Stage = "write result, aliases, COW, or OFD offset";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }

  static const char VecFirst[] = "V";
  static const char VecSecond[] = "2";
  const struct iovec WriteVectors[] = {
    {.iov_base = (void *)VecFirst, .iov_len = sizeof(VecFirst) - 1},
    {.iov_base = (void *)VecSecond, .iov_len = sizeof(VecSecond) - 1},
  };
  if (lseek(FD, 200, SEEK_SET) != 200) {
    Stage = "seek before writev";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }
  if (writev(FD, WriteVectors, 2) != 2) {
    Stage = "writev at current OFD offset";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }
  if (lseek(FD, 0, SEEK_CUR) != 202 || SharedA[200] != 'V' || SharedA[201] != '2' ||
      SharedB[200] != 'V' || SharedB[201] != '2' || Private[200] != 'c') {
    Stage = "writev result, aliases, COW, or OFD offset";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }

  static const char PositionedVector[] = "P";
  const struct iovec PositionedVectors[] = {
    {.iov_base = (void *)PositionedVector, .iov_len = sizeof(PositionedVector) - 1},
  };
  if (pwritev2(FD, PositionedVectors, 1, -1, 0) != 1) {
    Stage = "pwritev2 offset -1";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }
  if (lseek(FD, 0, SEEK_CUR) != 203 || SharedA[202] != 'P' || SharedB[202] != 'P') {
    Stage = "pwritev2 current-offset semantics";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }

  SharedA[400] = 'A';
  errno = 0;
  int Flags = fcntl(FD, F_GETFL);
  if (Flags < 0 || fcntl(FD, F_SETFL, Flags | O_APPEND) != 0 || lseek(FD, 5, SEEK_SET) != 5) {
    Stage = "enable append and set the shared OFD offset";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }
  static const char AppendFirst[] = "+";
  static const char AppendSecond[] = "A";
  const struct iovec AppendVectors[] = {
    {.iov_base = (void *)AppendFirst, .iov_len = sizeof(AppendFirst) - 1},
    {.iov_base = (void *)AppendSecond, .iov_len = sizeof(AppendSecond) - 1},
  };
  if (writev(FD, AppendVectors, 2) != 2) {
    Stage = "append writev";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }

  struct stat FileStatus = {0};
  Flags = fcntl(FD, F_GETFL);
  if (fstat(FD, &FileStatus) != 0 || FileStatus.st_size != PAGE_SIZE_GUEST + 2 ||
      lseek(FD, 0, SEEK_CUR) != PAGE_SIZE_GUEST + 2 || Flags < 0 || (Flags & O_APPEND) == 0 ||
      SharedA[400] != 'A' || SharedB[400] != 'A' || Private[400] != 'q') {
    Stage = "append size, OFD offset, flag, aliases, or COW";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }
  Appended = mmap(NULL, PAGE_SIZE_GUEST, PROT_READ, MAP_SHARED, FD, PAGE_SIZE_GUEST);
  if (Appended == MAP_FAILED || Appended[0] != '+' || Appended[1] != 'A') {
    Stage = "read back appended bytes through a fresh shared mapping";
    return Fail(FD, SharedA, SharedB, Private, Appended);
  }

  (void)munmap(Appended, PAGE_SIZE_GUEST);
  (void)munmap(Private, PAGE_SIZE_GUEST);
  (void)munmap(SharedB, PAGE_SIZE_GUEST);
  (void)munmap(SharedA, PAGE_SIZE_GUEST);
  (void)close(FD);
  static const char Success[] = "UNPOSITIONED_SHARED_WRITE_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != (ssize_t)(sizeof(Success) - 1)) {
    return 2;
  }
  return 7;
}
