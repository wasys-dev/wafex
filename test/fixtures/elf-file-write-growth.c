// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-file-write-growth.c -o /tmp/elf-file-write-growth
//   /tmp/elf-file-write-growth
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

enum { PAGE_SIZE = 4096, MAP_SIZE = 3 * PAGE_SIZE };

int main(void) {
  int FD = -1;
  char Path[] = "/tmp/fex-file-write-growth-XXXXXX";
  uint8_t* SharedA = MAP_FAILED;
  uint8_t* SharedB = MAP_FAILED;
  uint8_t* PrivateClean = MAP_FAILED;
  uint8_t* PrivateCow = MAP_FAILED;
  uint8_t Initial[PAGE_SIZE];
  uint8_t Readback[7] = {};
  const uint8_t CrossEOF[] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
  uint8_t VectorA[] = {0xA1, 0xA2, 0xA3};
  uint8_t VectorB[] = {0xB1, 0xB2, 0xB3, 0xB4};
  struct iovec Vectors[] = {
    {.iov_base = VectorA, .iov_len = sizeof(VectorA)},
    {.iov_base = VectorB, .iov_len = sizeof(VectorB)},
  };
  const char* Stage = "setup";
  int ReturnCode = 1;

  for (size_t Index = 0; Index < sizeof(Initial); ++Index) {
    Initial[Index] = (uint8_t)(0x20U + (Index * 17U) % 0xC0U);
  }

  FD = mkstemp(Path);
  if (FD < 0) {
    Stage = "mkstemp";
    goto cleanup;
  }
  if (unlink(Path) != 0) {
    Stage = "unlink temporary file";
    goto cleanup;
  }
  if (pwrite(FD, Initial, sizeof(Initial), 0) != (ssize_t)sizeof(Initial)) {
    Stage = "initialize file";
    goto cleanup;
  }

  SharedA = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  SharedB = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  PrivateClean = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  PrivateCow = mmap(NULL, MAP_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, FD, 0);
  if (SharedA == MAP_FAILED || SharedB == MAP_FAILED || PrivateClean == MAP_FAILED || PrivateCow == MAP_FAILED) {
    Stage = "map shared and private aliases";
    goto cleanup;
  }
  if (memcmp(SharedA, Initial, PAGE_SIZE) != 0 || memcmp(SharedB, Initial, PAGE_SIZE) != 0 ||
      memcmp(PrivateClean, Initial, PAGE_SIZE) != 0 || memcmp(PrivateCow, Initial, PAGE_SIZE) != 0) {
    Stage = "fault initial file pages";
    errno = EIO;
    goto cleanup;
  }
  PrivateCow[17] = 0xE7;

  if (pwrite(FD, CrossEOF, sizeof(CrossEOF), PAGE_SIZE - 2) != (ssize_t)sizeof(CrossEOF)) {
    Stage = "pwrite across old EOF";
    goto cleanup;
  }
  if (memcmp(SharedA + PAGE_SIZE - 2, CrossEOF, sizeof(CrossEOF)) != 0 ||
      memcmp(SharedB + PAGE_SIZE - 2, CrossEOF, sizeof(CrossEOF)) != 0 ||
      memcmp(PrivateClean + PAGE_SIZE - 2, CrossEOF, sizeof(CrossEOF)) != 0) {
    Stage = "pwrite grows shared aliases and private clean view";
    errno = EIO;
    goto cleanup;
  }
  if (PrivateCow[17] != 0xE7 || memcmp(PrivateCow + PAGE_SIZE - 2, Initial + PAGE_SIZE - 2, 2) != 0) {
    Stage = "pwrite preserves private COW page";
    errno = EIO;
    goto cleanup;
  }

  const off_t VectorOffset = 2 * PAGE_SIZE + 3;
  if (pwritev(FD, Vectors, 2, VectorOffset) != (ssize_t)(sizeof(VectorA) + sizeof(VectorB))) {
    Stage = "pwritev grows through sparse gap";
    goto cleanup;
  }
  struct stat FileInfo = {};
  const off_t ExpectedSize = VectorOffset + (off_t)sizeof(VectorA) + (off_t)sizeof(VectorB);
  if (fstat(FD, &FileInfo) != 0 || FileInfo.st_size != ExpectedSize) {
    Stage = "pwritev file size";
    errno = EIO;
    goto cleanup;
  }
  if (SharedA[PAGE_SIZE + 100] != 0 || SharedB[PAGE_SIZE + 100] != 0 || PrivateClean[PAGE_SIZE + 100] != 0 ||
      memcmp(SharedA + VectorOffset, VectorA, sizeof(VectorA)) != 0 ||
      memcmp(SharedA + VectorOffset + sizeof(VectorA), VectorB, sizeof(VectorB)) != 0 ||
      memcmp(SharedB + VectorOffset, VectorA, sizeof(VectorA)) != 0 ||
      memcmp(PrivateClean + VectorOffset, VectorA, sizeof(VectorA)) != 0 ||
      memcmp(PrivateClean + VectorOffset + sizeof(VectorA), VectorB, sizeof(VectorB)) != 0 ||
      memcmp(PrivateCow + VectorOffset, VectorA, sizeof(VectorA)) != 0 ||
      memcmp(PrivateCow + VectorOffset + sizeof(VectorA), VectorB, sizeof(VectorB)) != 0) {
    Stage = "pwritev maps zero gap and writes all aliases";
    errno = EIO;
    goto cleanup;
  }
  if (PrivateCow[PAGE_SIZE + 100] != 0 || PrivateCow[17] != 0xE7) {
    Stage = "pwritev preserves private COW state";
    errno = EIO;
    goto cleanup;
  }
  if (pread(FD, Readback, sizeof(Readback), VectorOffset) != (ssize_t)sizeof(Readback) ||
      memcmp(Readback, "\xA1\xA2\xA3\xB1\xB2\xB3\xB4", sizeof(Readback)) != 0) {
    Stage = "read back pwritev payload";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (SharedA != MAP_FAILED) (void)munmap(SharedA, MAP_SIZE);
    if (SharedB != MAP_FAILED) (void)munmap(SharedB, MAP_SIZE);
    if (PrivateClean != MAP_FAILED) (void)munmap(PrivateClean, MAP_SIZE);
    if (PrivateCow != MAP_FAILED) (void)munmap(PrivateCow, MAP_SIZE);
    if (FD >= 0) (void)close(FD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "file write growth failure: %s (errno=%d)\n", Stage ? Stage : "unknown", errno);
    return ReturnCode;
  }
#ifdef EXPECT_FEX
  puts("FILE_WRITE_GROWTH_OK");
#else
  puts("NATIVE_FILE_WRITE_GROWTH_OK");
#endif
  return 7;
}
