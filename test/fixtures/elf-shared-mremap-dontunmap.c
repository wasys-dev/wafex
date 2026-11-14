// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-shared-mremap-dontunmap.c -o /tmp/elf-shared-mremap-dontunmap
//   /tmp/elf-shared-mremap-dontunmap
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

#define PAGE_SIZE 4096U

static int CheckSharedFile(void) {
  int FD = -1;
  uint8_t* Source = MAP_FAILED;
  uint8_t* Observer = MAP_FAILED;
  uint8_t* Alias = MAP_FAILED;
  int ReturnCode = 1;
  const char* Stage = "setup";
  char Path[] = "/tmp/fex-shared-dontunmap-XXXXXX";
  uint8_t Initial[PAGE_SIZE];

  for (size_t Index = 0; Index < sizeof(Initial); ++Index) {
    Initial[Index] = (uint8_t)(Index * 19U + 11U);
  }

  FD = mkstemp(Path);
  if (FD < 0) {
    Stage = "mkstemp";
    goto cleanup;
  }
  if (unlink(Path) != 0) {
    Stage = "unlink";
    goto cleanup;
  }
  if (pwrite(FD, Initial, sizeof(Initial), 0) != (ssize_t)sizeof(Initial)) {
    Stage = "initialize file";
    goto cleanup;
  }

  Source = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Source == MAP_FAILED) {
    Stage = "map source file";
    goto cleanup;
  }
  Observer = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Observer == MAP_FAILED) {
    Stage = "map observer file alias";
    goto cleanup;
  }

  Alias = mremap(Source, PAGE_SIZE, PAGE_SIZE, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
  if (Alias == MAP_FAILED) {
    Stage = "mremap shared file with DONTUNMAP";
    goto cleanup;
  }
  if (Alias == Source || Source[37] != Initial[37] || Alias[37] != Initial[37]) {
    Stage = "retain shared file source and alias";
    goto cleanup;
  }
  Source[43] = 0xA3;
  if (Alias[43] != 0xA3 || Observer[43] != 0xA3) {
    Stage = "old shared file source fault-back";
    goto cleanup;
  }
  Alias[44] = 0xB4;
  if (Source[44] != 0xB4 || Observer[44] != 0xB4) {
    Stage = "shared file destination alias";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (Alias != MAP_FAILED && Alias != Source) (void)munmap(Alias, PAGE_SIZE);
    if (Source != MAP_FAILED) (void)munmap(Source, PAGE_SIZE);
    if (Observer != MAP_FAILED) (void)munmap(Observer, PAGE_SIZE);
    if (FD >= 0) (void)close(FD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "shared file DONTUNMAP failed: %s (errno=%d)\n", Stage ? Stage : "unknown", errno);
  }
  return ReturnCode;
}

static int CheckSharedAnonymous(void) {
  uint8_t* Source = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (Source == MAP_FAILED) {
    perror("map shared anonymous source");
    return 1;
  }

  Source[29] = 0x39;
  uint8_t* Alias = mremap(Source, PAGE_SIZE, PAGE_SIZE, MREMAP_MAYMOVE | MREMAP_DONTUNMAP);
  if (Alias == MAP_FAILED) {
    perror("mremap shared anonymous with DONTUNMAP");
    (void)munmap(Source, PAGE_SIZE);
    return 1;
  }
  if (Alias == Source || Source[29] != 0x39 || Alias[29] != 0x39) {
    (void)munmap(Alias, PAGE_SIZE);
    (void)munmap(Source, PAGE_SIZE);
    return 1;
  }

  Source[30] = 0x4A;
  if (Alias[30] != 0x4A) {
    (void)munmap(Alias, PAGE_SIZE);
    (void)munmap(Source, PAGE_SIZE);
    return 1;
  }
  Alias[31] = 0x5B;
  if (Source[31] != 0x5B) {
    (void)munmap(Alias, PAGE_SIZE);
    (void)munmap(Source, PAGE_SIZE);
    return 1;
  }

  if (munmap(Alias, PAGE_SIZE) != 0 || munmap(Source, PAGE_SIZE) != 0) {
    return 1;
  }
  return 0;
}

int main(void) {
  if (CheckSharedFile() != 0 || CheckSharedAnonymous() != 0) {
    return 1;
  }
#ifdef EXPECT_FEX
  puts("FEX_SHARED_MREMAP_DONTUNMAP_OK");
#else
  puts("NATIVE_SHARED_MREMAP_DONTUNMAP_OK");
#endif
  return 7;
}
