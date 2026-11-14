// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -static-pie -Wl,--build-id=none test/fixtures/elf-shared-mremap-grow.c -o /tmp/elf-shared-mremap-grow
//   /tmp/elf-shared-mremap-grow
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
#include <sys/stat.h>
#include <unistd.h>

#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif

#define PAGE_SIZE 4096U
#define OLD_LENGTH PAGE_SIZE
#define NEW_LENGTH (3U * PAGE_SIZE)
#define FILE_SIZE (PAGE_SIZE + PAGE_SIZE / 2U)

enum RemapMode {
  REMAP_IN_PLACE,
  REMAP_MAYMOVE,
  REMAP_FIXED,
};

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

static int RunCase(enum RemapMode Mode) {
  int FD = -1;
  char Path[] = "/tmp/fex-shared-mremap-XXXXXX";
  uint8_t Initial[FILE_SIZE];
  uint8_t* SourceReservation = MAP_FAILED;
  uint8_t* DestinationReservation = MAP_FAILED;
  uint8_t* Source = MAP_FAILED;
  uint8_t* Result = MAP_FAILED;
  uint8_t* Observer = MAP_FAILED;
  struct sigaction Action = {0};
  struct sigaction OldAction = {0};
  int HandlerInstalled = 0;
  const char* Stage = "setup";
  int ReturnCode = 1;

  for (size_t Index = 0; Index < sizeof(Initial); ++Index) {
    Initial[Index] = (uint8_t)(Index * 13U + 7U);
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

  Observer = mmap(NULL, NEW_LENGTH, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Observer == MAP_FAILED) {
    Stage = "map observer alias";
    goto cleanup;
  }

  SourceReservation = mmap(NULL, NEW_LENGTH, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (SourceReservation == MAP_FAILED) {
    Stage = "reserve source range";
    goto cleanup;
  }
  if (Mode == REMAP_IN_PLACE && munmap(SourceReservation + OLD_LENGTH, NEW_LENGTH - OLD_LENGTH) != 0) {
    Stage = "free adjacent source range";
    goto cleanup;
  }
  Source = mmap(SourceReservation, OLD_LENGTH, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, FD, 0);
  if (Source == MAP_FAILED || Source != SourceReservation) {
    Stage = "map source file page";
    goto cleanup;
  }

  if (Source[37] != Initial[37] || Observer[37] != Initial[37]) {
    Stage = "read source prefix";
    goto cleanup;
  }
  Source[37] = 0xA5;
  Observer[PAGE_SIZE + 19] = 0x4C;

  if (Mode == REMAP_FIXED) {
    DestinationReservation = mmap(NULL, NEW_LENGTH, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (DestinationReservation == MAP_FAILED) {
      Stage = "reserve fixed target";
      goto cleanup;
    }
    if (munmap(DestinationReservation, NEW_LENGTH) != 0) {
      Stage = "free fixed target";
      goto cleanup;
    }
    Result = mremap(Source, OLD_LENGTH, NEW_LENGTH, MREMAP_MAYMOVE | MREMAP_FIXED, DestinationReservation);
  } else if (Mode == REMAP_MAYMOVE) {
    Result = mremap(Source, OLD_LENGTH, NEW_LENGTH, MREMAP_MAYMOVE);
  } else {
    Result = mremap(Source, OLD_LENGTH, NEW_LENGTH, 0);
  }
  if (Result == MAP_FAILED) {
    Stage = "mremap shared file growth";
    goto cleanup;
  }
  if ((Mode == REMAP_IN_PLACE && Result != Source) ||
      (Mode != REMAP_IN_PLACE && Result == Source)) {
    Stage = "mremap target selection";
    goto cleanup;
  }
  if (Result[37] != 0xA5 || Result[PAGE_SIZE + 19] != 0x4C || Observer[PAGE_SIZE + 19] != 0x4C) {
    Stage = "preserve prefix and reuse shared tail page";
    goto cleanup;
  }
  Result[PAGE_SIZE + 21] = 0x29;
  if (Observer[PAGE_SIZE + 21] != 0x29) {
    Stage = "new tail page aliases existing mapping";
    goto cleanup;
  }

  Action.sa_handler = HandleBus;
  if (sigemptyset(&Action.sa_mask) != 0 || sigaction(SIGBUS, &Action, &OldAction) != 0) {
    Stage = "install SIGBUS handler";
    goto cleanup;
  }
  HandlerInstalled = 1;
  if (!ExpectBus(Result + 2U * PAGE_SIZE)) {
    Stage = "full page beyond EOF must SIGBUS";
    goto cleanup;
  }

  ReturnCode = 0;
  Stage = NULL;

cleanup: {
    const int SavedErrno = errno;
    if (HandlerInstalled) (void)sigaction(SIGBUS, &OldAction, NULL);
    if (Result != MAP_FAILED) (void)munmap(Result, NEW_LENGTH);
    if (SourceReservation != MAP_FAILED && Result != SourceReservation) (void)munmap(SourceReservation, NEW_LENGTH);
    if (DestinationReservation != MAP_FAILED && Result != DestinationReservation) (void)munmap(DestinationReservation, NEW_LENGTH);
    if (Observer != MAP_FAILED) (void)munmap(Observer, NEW_LENGTH);
    if (FD >= 0) (void)close(FD);
    errno = SavedErrno;
  }
  if (ReturnCode != 0) {
    fprintf(stderr, "shared mremap case %d failed: %s (errno=%d)\n", Mode, Stage ? Stage : "unknown", errno);
  }
  return ReturnCode;
}

int main(void) {
  for (enum RemapMode Mode = REMAP_IN_PLACE; Mode <= REMAP_FIXED; ++Mode) {
    if (RunCase(Mode) != 0) {
      return 1;
    }
  }
#ifdef EXPECT_FEX
  puts("FEX_SHARED_MREMAP_GROW_OK");
#else
  puts("NATIVE_SHARED_MREMAP_GROW_OK");
#endif
  return 7;
}
