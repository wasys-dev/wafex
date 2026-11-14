// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-shared-pwrite-alias.c -o /tmp/elf-shared-pwrite-alias
//   /tmp/elf-shared-pwrite-alias
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE_SIZE 4096U

int main(void) {
  int FD = -1;
  char Path[] = "/tmp/fex-shared-pwrite-alias-XXXXXX";
  uint8_t* AliasA = MAP_FAILED;
  uint8_t* AliasB = MAP_FAILED;
  uint8_t Initial[PAGE_SIZE] = {0};
  const uint8_t Update[4] = {0x21, 0x43, 0x65, 0x87};
  const char* Stage = "setup";
  int ReturnCode = 1;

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

  AliasA = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (AliasA == MAP_FAILED) {
    Stage = "map alias A";
    goto cleanup;
  }
  AliasB = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (AliasB == MAP_FAILED) {
    Stage = "map alias B";
    goto cleanup;
  }

  if (pwrite(FD, Update, sizeof(Update), 128) != (ssize_t)sizeof(Update)) {
    Stage = "pwrite shared file";
    goto cleanup;
  }
  if (AliasA[128] != Update[0] || AliasA[129] != Update[1] || AliasA[130] != Update[2] || AliasA[131] != Update[3] ||
      AliasB[128] != Update[0] || AliasB[129] != Update[1] || AliasB[130] != Update[2] || AliasB[131] != Update[3]) {
    Stage = "pwrite updates both initialized aliases";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (AliasA != MAP_FAILED) (void)munmap(AliasA, PAGE_SIZE);
    if (AliasB != MAP_FAILED) (void)munmap(AliasB, PAGE_SIZE);
    if (FD >= 0) (void)close(FD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "shared pwrite alias failure: %s (errno=%d)\n", Stage ? Stage : "unknown", errno);
    return ReturnCode;
  }
#ifdef EXPECT_FEX
  puts("FEX_SHARED_PWRITE_ALIAS_OK");
#else
  puts("NATIVE_SHARED_PWRITE_ALIAS_OK");
#endif
  return 7;
}
