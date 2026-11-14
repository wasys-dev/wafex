// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-shared-pwritev-alias.c -o /tmp/elf-shared-pwritev-alias
//   /tmp/elf-shared-pwritev-alias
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

#ifndef RWF_APPEND
#define RWF_APPEND 0x00000010
#endif
#ifndef RWF_NOAPPEND
#define RWF_NOAPPEND 0x00000020
#endif

#define PAGE_SIZE 4096U
#define FILE_SIZE (2U * PAGE_SIZE)

int main(void) {
  int FD = -1;
  int UnmappedFD = -1;
  char Path[] = "/tmp/fex-shared-pwritev-alias-XXXXXX";
  char UnmappedPath[] = "/tmp/fex-shared-pwritev-plain-XXXXXX";
  uint8_t* AliasA = MAP_FAILED;
  uint8_t* AliasB = MAP_FAILED;
  uint8_t Initial[FILE_SIZE];
  const uint8_t First[] = {0x11, 0x22};
  const uint8_t Second[] = {0x33, 0x44, 0x55, 0x66};
  const uint8_t NoAppend[] = {0xA1, 0xB2, 0xC3};
  const uint8_t Append[] = {0xD4, 0xE5};
  uint8_t Readback[sizeof(Append)] = {};
  const struct iovec CrossPageVectors[] = {
    {.iov_base = (void*)First, .iov_len = sizeof(First)},
    {.iov_base = (void*)Second, .iov_len = sizeof(Second)},
  };
  const struct iovec NoAppendVectors[] = {
    {.iov_base = (void*)NoAppend, .iov_len = sizeof(NoAppend)},
  };
  const struct iovec AppendVectors[] = {
    {.iov_base = (void*)Append, .iov_len = sizeof(Append)},
  };
  const uint8_t PlainFirst[] = {0x71, 0x82};
  const uint8_t PlainSecond[] = {0x93, 0xA4, 0xB5};
  const struct iovec PlainVectors[] = {
    {.iov_base = (void*)PlainFirst, .iov_len = sizeof(PlainFirst)},
    {.iov_base = (void*)PlainSecond, .iov_len = sizeof(PlainSecond)},
  };
  const char* Stage = "setup";
  int ReturnCode = 1;

  memset(Initial, 0x5A, sizeof(Initial));
  FD = mkstemp(Path);
  if (FD < 0) {
    Stage = "mkstemp shared file";
    goto cleanup;
  }
  if (unlink(Path) != 0) {
    Stage = "unlink shared file";
    goto cleanup;
  }
  if (pwrite(FD, Initial, sizeof(Initial), 0) != (ssize_t)sizeof(Initial)) {
    Stage = "initialize shared file";
    goto cleanup;
  }

  AliasA = mmap(NULL, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (AliasA == MAP_FAILED) {
    Stage = "map alias A";
    goto cleanup;
  }
  AliasB = mmap(NULL, FILE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (AliasB == MAP_FAILED) {
    Stage = "map alias B";
    goto cleanup;
  }
  if (AliasA[PAGE_SIZE - 2] != 0x5A || AliasB[PAGE_SIZE + 3] != 0x5A) {
    Stage = "initialize shared aliases";
    goto cleanup;
  }

  if (pwritev(FD, CrossPageVectors, 2, PAGE_SIZE - 2) != (ssize_t)(sizeof(First) + sizeof(Second))) {
    Stage = "pwritev across iovec and guest-page boundary";
    goto cleanup;
  }
  if (memcmp(AliasA + PAGE_SIZE - 2, "\x11\x22\x33\x44\x55\x66", 6) != 0 ||
      memcmp(AliasB + PAGE_SIZE - 2, "\x11\x22\x33\x44\x55\x66", 6) != 0) {
    Stage = "pwritev updates both shared aliases";
    goto cleanup;
  }

  int FileFlags = fcntl(FD, F_GETFL);
  if (FileFlags < 0 || fcntl(FD, F_SETFL, FileFlags | O_APPEND) != 0) {
    Stage = "enable O_APPEND";
    goto cleanup;
  }
  if (pwritev2(FD, NoAppendVectors, 1, 512, RWF_NOAPPEND) != (ssize_t)sizeof(NoAppend)) {
    Stage = "pwritev2 RWF_NOAPPEND";
    goto cleanup;
  }
  if (memcmp(AliasA + 512, NoAppend, sizeof(NoAppend)) != 0 ||
      memcmp(AliasB + 512, NoAppend, sizeof(NoAppend)) != 0) {
    Stage = "RWF_NOAPPEND updates both shared aliases";
    goto cleanup;
  }
  struct stat FileInfo = {0};
  if (fstat(FD, &FileInfo) != 0 || FileInfo.st_size != FILE_SIZE) {
    Stage = "RWF_NOAPPEND preserves file size";
    goto cleanup;
  }

  if (fcntl(FD, F_SETFL, FileFlags & ~O_APPEND) != 0) {
    Stage = "disable O_APPEND";
    goto cleanup;
  }
  if (pwritev2(FD, AppendVectors, 1, 0, RWF_APPEND) != (ssize_t)sizeof(Append)) {
    Stage = "pwritev2 RWF_APPEND";
    goto cleanup;
  }
  if (fstat(FD, &FileInfo) != 0 || FileInfo.st_size != FILE_SIZE + (off_t)sizeof(Append) ||
      pread(FD, Readback, sizeof(Readback), FILE_SIZE) != (ssize_t)sizeof(Readback) ||
      memcmp(Readback, Append, sizeof(Append)) != 0) {
    Stage = "RWF_APPEND writes at EOF";
    goto cleanup;
  }

  UnmappedFD = mkstemp(UnmappedPath);
  if (UnmappedFD < 0) {
    Stage = "mkstemp unmapped file";
    goto cleanup;
  }
  if (unlink(UnmappedPath) != 0) {
    Stage = "unlink unmapped file";
    goto cleanup;
  }
  if (pwritev(UnmappedFD, PlainVectors, 2, 9) != (ssize_t)(sizeof(PlainFirst) + sizeof(PlainSecond))) {
    Stage = "pwritev with no managed aliases";
    goto cleanup;
  }
  if (pread(UnmappedFD, Readback, sizeof(Readback), 9) != (ssize_t)sizeof(Readback) ||
      memcmp(Readback, PlainFirst, sizeof(Readback)) != 0) {
    Stage = "unmapped pwritev keeps original host path";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (AliasA != MAP_FAILED) (void)munmap(AliasA, FILE_SIZE);
    if (AliasB != MAP_FAILED) (void)munmap(AliasB, FILE_SIZE);
    if (FD >= 0) (void)close(FD);
    if (UnmappedFD >= 0) (void)close(UnmappedFD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "shared pwritev alias failure: %s (errno=%d)\n", Stage ? Stage : "unknown", errno);
    return ReturnCode;
  }
#ifdef EXPECT_FEX
  puts("FEX_SHARED_PWRITEV_ALIAS_OK");
#else
  puts("NATIVE_SHARED_PWRITEV_ALIAS_OK");
#endif
  return 7;
}
