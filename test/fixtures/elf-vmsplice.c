// SPDX-License-Identifier: MIT
// Build and run on Linux:
//   cc -O2 -Wall -Wextra -Werror test/fixtures/elf-vmsplice.c -o /tmp/elf-vmsplice
//   /tmp/elf-vmsplice
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

enum { GuestIovMax = 1024 };

static int Fail(int Stage) {
  fprintf(stderr, "vmsplice fixture failure: stage=%d errno=%d\n", Stage, errno);
  return Stage;
}

static int ExpectErrno(int FD, const struct iovec* Iov, unsigned long Count, unsigned int Flags, int Expected,
                       int Stage) {
  errno = 0;
  return vmsplice(FD, Iov, Count, Flags) == -1 && errno == Expected ? 0 : Stage;
}

int main(void) {
  int PipeFDs[2];
  if (pipe2(PipeFDs, O_CLOEXEC) != 0) return Fail(10);
  int FailureStage = 0;

  const struct iovec InvalidIovec = {.iov_base = (void*)(uintptr_t)UINTPTR_MAX, .iov_len = 1};
  if (ExpectErrno(-1, &InvalidIovec, 1, 0x80000000U, EINVAL, 11) != 0) { FailureStage = 11; goto fail_pipe; }
  if (ExpectErrno(-1, &InvalidIovec, 1, 0, EBADF, 12) != 0) { FailureStage = 12; goto fail_pipe; }
  if (ExpectErrno(PipeFDs[1], &InvalidIovec, 1, 0, EFAULT, 13) != 0) { FailureStage = 13; goto fail_pipe; }
  const struct iovec NegativeSingle = {
    .iov_base = (void*)(uintptr_t)UINTPTR_MAX,
    .iov_len = UINT64_C(1) << 63,
  };
  if (ExpectErrno(PipeFDs[1], &NegativeSingle, 1, 0, EINVAL, 16) != 0) { FailureStage = 16; goto fail_pipe; }
  const struct iovec NegativeAfterBadAddress[] = {
    {.iov_base = (void*)(uintptr_t)UINTPTR_MAX, .iov_len = 1},
    {.iov_base = (void*)(uintptr_t)UINTPTR_MAX, .iov_len = UINT64_C(1) << 63},
  };
  if (ExpectErrno(PipeFDs[1], NegativeAfterBadAddress, 2, 0, EINVAL, 17) != 0) {
    FailureStage = 17;
    goto fail_pipe;
  }
  if (ExpectErrno(-1, (const struct iovec*)(uintptr_t)UINTPTR_MAX, GuestIovMax + 1, 0, EBADF, 14) != 0) {
    FailureStage = 14;
    goto fail_pipe;
  }
  if (ExpectErrno(PipeFDs[1], (const struct iovec*)(uintptr_t)UINTPTR_MAX, GuestIovMax + 1, 0, EINVAL, 15) != 0) {
    FailureStage = 15;
    goto fail_pipe;
  }
  const struct iovec EmptyPipeFault = {.iov_base = NULL, .iov_len = 4};
  if (ExpectErrno(PipeFDs[0], &EmptyPipeFault, 1, SPLICE_F_NONBLOCK, EAGAIN, 18) != 0) {
    FailureStage = 18;
    goto fail_pipe;
  }

  // Source-side fault after a valid prefix: vmsplice-to-pipe waits/checks
  // pipe space first, then transfers the accessible prefix.
  char FaultPrefix[] = "good";
  const struct iovec FaultingSource[] = {
    {.iov_base = FaultPrefix, .iov_len = sizeof(FaultPrefix) - 1},
    {.iov_base = NULL, .iov_len = sizeof(FaultPrefix) - 1},
  };
  const ssize_t FaultingSourceResult = vmsplice(PipeFDs[1], FaultingSource, 2, SPLICE_F_NONBLOCK);
  if (FaultingSourceResult != (ssize_t)(sizeof(FaultPrefix) - 1)) {
    errno = 0;
    goto fail_33;
  }
  char FaultingSourceReadback[8] = {};
  if (read(PipeFDs[0], FaultingSourceReadback, sizeof(FaultPrefix) - 1) !=
          (ssize_t)(sizeof(FaultPrefix) - 1) ||
      memcmp(FaultingSourceReadback, FaultPrefix, sizeof(FaultPrefix) - 1) != 0) {
    errno = 0;
    goto fail_34;
  }

  // On pipe-to-user, the kernel may have written a valid prefix before the
  // fault, but it returns EFAULT and leaves the current pipe buffer intact.
  if (write(PipeFDs[1], "keep", 4) != 4) goto fail_35;
  char FaultingDestinationPrefix[2] = {};
  const struct iovec FaultingDestination[] = {
    {.iov_base = FaultingDestinationPrefix, .iov_len = sizeof(FaultingDestinationPrefix)},
    {.iov_base = NULL, .iov_len = 2},
  };
  errno = 0;
  if (vmsplice(PipeFDs[0], FaultingDestination, 2, 0) != -1 || errno != EFAULT ||
      memcmp(FaultingDestinationPrefix, "ke", sizeof(FaultingDestinationPrefix)) != 0) {
    errno = 0;
    goto fail_36;
  }
  char FaultingDestinationPipeReadback[4] = {};
  if (read(PipeFDs[0], FaultingDestinationPipeReadback, sizeof(FaultingDestinationPipeReadback)) != 4 ||
      memcmp(FaultingDestinationPipeReadback, "keep", sizeof(FaultingDestinationPipeReadback)) != 0) {
    errno = 0;
    goto fail_37;
  }

  char First[] = "alpha";
  char Second[] = "beta";
  struct iovec ToPipe[] = {
    {.iov_base = (void*)First, .iov_len = sizeof(First) - 1},
    {.iov_base = (void*)Second, .iov_len = sizeof(Second) - 1},
  };
  const ssize_t ToPipeResult = vmsplice(PipeFDs[1], ToPipe, 2, 0);
  if (ToPipeResult != (ssize_t)(sizeof(First) + sizeof(Second) - 2)) {
    errno = 0;
    goto fail_20;
  }

  char Readback[32] = {};
  const ssize_t ReadResult = read(PipeFDs[0], Readback, sizeof(Readback));
  if (ReadResult != ToPipeResult || memcmp(Readback, "alphabeta", (size_t)ToPipeResult) != 0) {
    errno = 0;
    goto fail_21;
  }

  // Pipe-to-user is also a real vmsplice operation; it copies the available
  // prefix and returns the number of bytes actually transferred.
  if (write(PipeFDs[1], "xyz", 3) != 3) goto fail_22;
  char PartialDestination[16] = {};
  struct iovec FromPipe = {.iov_base = PartialDestination, .iov_len = sizeof(PartialDestination)};
  const ssize_t FromPipeResult = vmsplice(PipeFDs[0], &FromPipe, 1, 0);
  if (FromPipeResult != 3 || memcmp(PartialDestination, "xyz", 3) != 0) {
    errno = 0;
    goto fail_23;
  }

  // Keep a non-gift source alive only through the syscall, as the pinned
  // CONFIG_WASM kernel copies it into pipe-owned pages before returning.
  const size_t PageSize = 4096;
  void* TemporarySource = mmap(NULL, PageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (TemporarySource == MAP_FAILED) goto fail_24;
  for (size_t Index = 0; Index < PageSize; ++Index) ((unsigned char*)TemporarySource)[Index] = (unsigned char)(Index * 13U);
  struct iovec LifetimeIovec = {.iov_base = TemporarySource, .iov_len = PageSize};
  const ssize_t LifetimeResult = vmsplice(PipeFDs[1], &LifetimeIovec, 1, 0);
  if (LifetimeResult != (ssize_t)PageSize) {
    munmap(TemporarySource, PageSize);
    errno = 0;
    goto fail_25;
  }
  if (munmap(TemporarySource, PageSize) != 0) goto fail_26;
  unsigned char LifetimeReadback[4096];
  if (read(PipeFDs[0], LifetimeReadback, PageSize) != (ssize_t)PageSize) goto fail_27;
  for (size_t Index = 0; Index < PageSize; ++Index) {
    if (LifetimeReadback[Index] != (unsigned char)(Index * 13U)) {
      errno = 0;
      goto fail_28;
    }
  }

  // The x86 guest page is 4 KiB. A more strongly aligned buffer also meets
  // the larger host-page alignment used by the Linux/Wasm kernel.
  void* GiftSource = NULL;
  if (posix_memalign(&GiftSource, 65536, 65536) != 0) goto fail_29;
  memset(GiftSource, 0x5a, 65536);
  const int PipeCapacity = fcntl(PipeFDs[1], F_GETPIPE_SZ);
  if (PipeCapacity < (int)PageSize) {
    free(GiftSource);
    errno = 0;
    goto fail_30;
  }
  const size_t GiftLength = PageSize;
  struct iovec GiftIovec = {.iov_base = GiftSource, .iov_len = GiftLength};
  const ssize_t GiftResult = vmsplice(PipeFDs[1], &GiftIovec, 1, SPLICE_F_GIFT);
  if (GiftResult != (ssize_t)GiftLength) {
    free(GiftSource);
    errno = 0;
    goto fail_31;
  }
  unsigned char GiftReadback[4096];
  if (read(PipeFDs[0], GiftReadback, GiftLength) != (ssize_t)GiftLength ||
      memcmp(GiftReadback, GiftSource, GiftLength) != 0) {
    free(GiftSource);
    errno = 0;
    goto fail_32;
  }
  free(GiftSource);

  close(PipeFDs[0]);
  close(PipeFDs[1]);
  puts("VMSPLICE_OK");
  return 7;

fail_20: FailureStage = 20; goto fail_pipe;
fail_21: FailureStage = 21; goto fail_pipe;
fail_22: FailureStage = 22; goto fail_pipe;
fail_23: FailureStage = 23; goto fail_pipe;
fail_24: FailureStage = 24; goto fail_pipe;
fail_25: FailureStage = 25; goto fail_pipe;
fail_26: FailureStage = 26; goto fail_pipe;
fail_27: FailureStage = 27; goto fail_pipe;
fail_28: FailureStage = 28; goto fail_pipe;
fail_29: FailureStage = 29; goto fail_pipe;
fail_30: FailureStage = 30; goto fail_pipe;
fail_31: FailureStage = 31; goto fail_pipe;
fail_32: FailureStage = 32; goto fail_pipe;
fail_33: FailureStage = 33; goto fail_pipe;
fail_34: FailureStage = 34; goto fail_pipe;
fail_35: FailureStage = 35; goto fail_pipe;
fail_36: FailureStage = 36; goto fail_pipe;
fail_37: FailureStage = 37; goto fail_pipe;

fail_pipe:
  close(PipeFDs[0]);
  close(PipeFDs[1]);
  return Fail(FailureStage);
}
