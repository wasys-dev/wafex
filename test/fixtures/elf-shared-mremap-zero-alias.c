// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-shared-mremap-zero-alias.c -o /tmp/elf-shared-mremap-zero-alias
//   /tmp/elf-shared-mremap-zero-alias
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif

#define PAGE_SIZE 4096U
#define SOURCE_LENGTH PAGE_SIZE
#define NEW_LENGTH (3U * PAGE_SIZE)
#define FILE_LENGTH (PAGE_SIZE + PAGE_SIZE / 2U)

static sigjmp_buf BusJump;
static volatile sig_atomic_t BusSignal;

static void HandleBus(int Signal) {
  BusSignal = Signal;
  siglongjmp(BusJump, 1);
}

static int ExpectBus(const uint8_t* Address) {
  BusSignal = 0;
  if (sigsetjmp(BusJump, 1) == 0) {
    volatile uint8_t BeyondEOF = *(const volatile uint8_t*)Address;
    (void)BeyondEOF;
    return 0;
  }
  return BusSignal == SIGBUS;
}

int main(void) {
  int FD = -1;
  uint8_t* Source = MAP_FAILED;
  uint8_t* Observer = MAP_FAILED;
  uint8_t* Alias = MAP_FAILED;
  struct sigaction Action = {0};
  struct sigaction OldAction = {0};
  int HandlerInstalled = 0;
  const char* Stage = "setup";
  int ReturnCode = 1;
  char Path[] = "/tmp/fex-shared-mremap-zero-XXXXXX";
  uint8_t Initial[FILE_LENGTH];

  for (size_t Index = 0; Index < sizeof(Initial); ++Index) {
    Initial[Index] = (uint8_t)(Index * 17U + 5U);
  }

  FD = mkstemp(Path);
  if (FD < 0) {
    Stage = "mkstemp file";
    goto cleanup;
  }
  if (unlink(Path) != 0) {
    Stage = "unlink file";
    goto cleanup;
  }
  if (pwrite(FD, Initial, sizeof(Initial), 0) != (ssize_t)sizeof(Initial)) {
    Stage = "initialize partial-EOF file";
    goto cleanup;
  }

  Source = mmap(NULL, SOURCE_LENGTH, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Source == MAP_FAILED) {
    Stage = "map short source VMA";
    goto cleanup;
  }
  Observer = mmap(NULL, NEW_LENGTH, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Observer == MAP_FAILED) {
    Stage = "map full observer alias";
    goto cleanup;
  }
  if (Source[37] != Initial[37] || Observer[37] != Initial[37]) {
    Stage = "read original source";
    goto cleanup;
  }

  Source[37] = 0xA5;
  Alias = mremap(Source, 0, NEW_LENGTH, MREMAP_MAYMOVE);
  if (Alias == MAP_FAILED) {
    Stage = "mremap zero-length shared file alias";
    goto cleanup;
  }
  if (Alias == Source || Source[37] != 0xA5 || Alias[37] != 0xA5 || Alias[PAGE_SIZE + 19] != Initial[PAGE_SIZE + 19]) {
    Stage = "preserve source and map beyond its VMA window";
    goto cleanup;
  }

  Alias[PAGE_SIZE + 23] = 0x4C;
  if (Observer[PAGE_SIZE + 23] != 0x4C) {
    Stage = "shared tail page aliases existing mapping";
    goto cleanup;
  }
  if (Alias[PAGE_SIZE + PAGE_SIZE / 2U] != 0) {
    Stage = "zero-fill partial EOF page tail";
    goto cleanup;
  }

  Action.sa_handler = HandleBus;
  if (sigemptyset(&Action.sa_mask) != 0 || sigaction(SIGBUS, &Action, &OldAction) != 0) {
    Stage = "install SIGBUS handler";
    goto cleanup;
  }
  HandlerInstalled = 1;
  if (!ExpectBus(Alias + 2U * PAGE_SIZE)) {
    Stage = "full page beyond EOF must SIGBUS";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (HandlerInstalled) (void)sigaction(SIGBUS, &OldAction, NULL);
    if (Alias != MAP_FAILED && Alias != Source) (void)munmap(Alias, NEW_LENGTH);
    if (Source != MAP_FAILED) (void)munmap(Source, SOURCE_LENGTH);
    if (Observer != MAP_FAILED) (void)munmap(Observer, NEW_LENGTH);
    if (FD >= 0) (void)close(FD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "shared zero-length mremap alias failed: %s (errno=%d)\n", Stage ? Stage : "unknown", errno);
    return ReturnCode;
  }

#ifdef EXPECT_FEX
  puts("FEX_SHARED_MREMAP_ZERO_ALIAS_EXTEND_OK");
#else
  puts("NATIVE_SHARED_MREMAP_ZERO_ALIAS_EXTEND_OK");
#endif
  return 7;
}
