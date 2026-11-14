// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-shared-madvise-dontneed.c -o /tmp/elf-shared-madvise-dontneed
//   /tmp/elf-shared-madvise-dontneed
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGE_SIZE 4096U
#define MAP_LENGTH (2U * PAGE_SIZE)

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

static int CheckSharedFile(void) {
  int FD = -1;
  uint8_t* Source = MAP_FAILED;
  uint8_t* Observer = MAP_FAILED;
  struct sigaction Action = {0};
  struct sigaction OldAction = {0};
  int HandlerInstalled = 0;
  int ReturnCode = 1;
  const char* Stage = "setup";
  char Path[] = "/tmp/fex-shared-dontneed-XXXXXX";
  uint8_t Initial[PAGE_SIZE];

  for (size_t Index = 0; Index < sizeof(Initial); ++Index) {
    Initial[Index] = (uint8_t)(Index * 23U + 9U);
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
    Stage = "initialize partial file";
    goto cleanup;
  }

  Source = mmap(NULL, MAP_LENGTH, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Source == MAP_FAILED) {
    Stage = "map source";
    goto cleanup;
  }
  Observer = mmap(NULL, MAP_LENGTH, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Observer == MAP_FAILED) {
    Stage = "map observer";
    goto cleanup;
  }
  if (Source[31] != Initial[31] || Observer[31] != Initial[31]) {
    Stage = "read initial shared data";
    goto cleanup;
  }

  Source[47] = 0xA5;
  if (Observer[47] != 0xA5) {
    Stage = "write initial shared dirty page";
    goto cleanup;
  }
  if (madvise(Source, MAP_LENGTH, MADV_DONTNEED) != 0) {
    Stage = "MADV_DONTNEED shared file range";
    goto cleanup;
  }
  if (Source[47] != 0xA5 || Observer[47] != 0xA5) {
    Stage = "preserve dirty shared file data";
    goto cleanup;
  }

  Action.sa_handler = HandleBus;
  if (sigemptyset(&Action.sa_mask) != 0 || sigaction(SIGBUS, &Action, &OldAction) != 0) {
    Stage = "install SIGBUS handler";
    goto cleanup;
  }
  HandlerInstalled = 1;
  if (!ExpectBus(Source + PAGE_SIZE)) {
    Stage = "preserve full-page EOF BusError";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (HandlerInstalled) (void)sigaction(SIGBUS, &OldAction, NULL);
    if (Source != MAP_FAILED) (void)munmap(Source, MAP_LENGTH);
    if (Observer != MAP_FAILED) (void)munmap(Observer, MAP_LENGTH);
    if (FD >= 0) (void)close(FD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "shared-file MADV_DONTNEED failed: %s (errno=%d)\n", Stage ? Stage : "unknown", errno);
  }
  return ReturnCode;
}

static int CheckSharedAnonymous(void) {
  uint8_t* Mapping = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (Mapping == MAP_FAILED) {
    perror("map shared anonymous" );
    return 1;
  }
  Mapping[29] = 0x39;
  if (madvise(Mapping, PAGE_SIZE, MADV_DONTNEED) != 0) {
    perror("MADV_DONTNEED shared anonymous");
    (void)munmap(Mapping, PAGE_SIZE);
    return 1;
  }
  if (Mapping[29] != 0x39) {
    (void)munmap(Mapping, PAGE_SIZE);
    return 1;
  }
  Mapping[30] = 0x4A;
  if (Mapping[30] != 0x4A || munmap(Mapping, PAGE_SIZE) != 0) {
    return 1;
  }
  return 0;
}

int main(void) {
  if (CheckSharedFile() != 0 || CheckSharedAnonymous() != 0) {
    return 1;
  }
#ifdef EXPECT_FEX
  puts("FEX_SHARED_MADVISE_DONTNEED_OK");
#else
  puts("NATIVE_SHARED_MADVISE_DONTNEED_OK");
#endif
  return 7;
}
