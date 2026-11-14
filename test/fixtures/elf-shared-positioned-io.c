// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-shared-positioned-io.c -o /tmp/elf-shared-positioned-io
//   /tmp/elf-shared-positioned-io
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

#define PAGE_SIZE 4096U
#define FILE_SIZE (2U * PAGE_SIZE)

int main(void) {
  int FD = -1;
  char Path[] = "/tmp/fex-shared-positioned-io-XXXXXX";
  uint8_t* AliasA = MAP_FAILED;
  uint8_t* AliasB = MAP_FAILED;
  const char* Stage = "setup";
  uint8_t Initial[16] = {0};
  uint8_t Input[8] = {0x31, 0x42, 0x53, 0x64, 0x75, 0x86, 0x97, 0xa8};
  uint8_t Output[8] = {0};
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
  if (ftruncate(FD, FILE_SIZE) != 0) {
    Stage = "ftruncate initial file";
    goto cleanup;
  }
  for (size_t Index = 0; Index < sizeof(Initial); ++Index) {
    Initial[Index] = (uint8_t)(0x80U + Index);
  }
  if (pwrite(FD, Initial, sizeof(Initial), 0) != (ssize_t)sizeof(Initial)) {
    Stage = "initialize file contents";
    goto cleanup;
  }
  if (lseek(FD, 0, SEEK_SET) != 0) {
    Stage = "set shared file offset";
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
  if (memcmp(AliasA, Initial, sizeof(Initial)) != 0 || memcmp(AliasB, Initial, sizeof(Initial)) != 0) {
    Stage = "initial mapped contents";
    goto cleanup;
  }

  // mmap writes are dirty in the address-space cache before msync. Positioned
  // reads must merge those bytes over the host file's earlier pread result.
  AliasA[100] = 0xa1;
  if (AliasB[100] != 0xa1 || pread(FD, Output, 1, 100) != 1 || Output[0] != 0xa1) {
    Stage = "pread observes shared mapping write";
    goto cleanup;
  }

  // A positioned host write updates only already-initialized cache pages, so
  // both guest aliases observe it immediately without msync or remapping.
  if (pwrite(FD, Input, 2, 100) != 2 || AliasA[100] != Input[0] || AliasB[101] != Input[1]) {
    Stage = "pwrite updates mapped aliases";
    goto cleanup;
  }

  // Exercise an I/O range crossing a guest-page boundary.
  if (pwrite(FD, Input, 4, PAGE_SIZE - 2) != 4 ||
      memcmp(AliasA + PAGE_SIZE - 2, Input, 4) != 0 ||
      memcmp(AliasB + PAGE_SIZE - 2, Input, 4) != 0) {
    Stage = "cross-page pwrite aliases";
    goto cleanup;
  }
  memset(Output, 0, sizeof(Output));
  if (pread(FD, Output, 4, PAGE_SIZE - 2) != 4 || memcmp(Output, Input, 4) != 0) {
    Stage = "cross-page pread";
    goto cleanup;
  }

  // An explicit two-byte write at EOF updates only the valid tail of the last
  // initialized guest page; a longer read must still report the real short EOF.
  if (pwrite(FD, Input, 2, FILE_SIZE - 2) != 2 ||
      AliasA[FILE_SIZE - 2] != Input[0] || AliasA[FILE_SIZE - 1] != Input[1] ||
      AliasB[FILE_SIZE - 2] != Input[0] || AliasB[FILE_SIZE - 1] != Input[1]) {
    Stage = "short pwrite at EOF";
    goto cleanup;
  }
  memset(Output, 0, sizeof(Output));
  if (pread(FD, Output, sizeof(Output), FILE_SIZE - 2) != 2 || Output[0] != Input[0] || Output[1] != Input[1]) {
    Stage = "short pread at EOF";
    goto cleanup;
  }

  off_t CurrentOffset = lseek(FD, 0, SEEK_CUR);
  if (CurrentOffset != 0) {
    Stage = "pread/pwrite changed open-file offset";
    goto cleanup;
  }

  if (msync(AliasA, FILE_SIZE, MS_SYNC) != 0) {
    Stage = "msync aliases";
    goto cleanup;
  }
  memset(Output, 0, sizeof(Output));
  if (pread(FD, Output, 4, PAGE_SIZE - 2) != 4 || memcmp(Output, Input, 4) != 0) {
    Stage = "verify writeback";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (AliasA != MAP_FAILED) (void)munmap(AliasA, FILE_SIZE);
    if (AliasB != MAP_FAILED) (void)munmap(AliasB, FILE_SIZE);
    if (FD >= 0) (void)close(FD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "shared positioned IO failure: %s (errno=%d)\n", Stage ? Stage : "unknown", errno);
    return ReturnCode;
  }
#ifdef EXPECT_FEX
  puts("FEX_SHARED_POSITIONED_IO_OK");
#else
  puts("NATIVE_SHARED_POSITIONED_IO_OK");
#endif
  return 7;
}
