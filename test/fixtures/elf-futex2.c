// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 test/fixtures/elf-futex2.c -o /tmp/elf-futex2
//   /tmp/elf-futex2
// A FEX/Wasm run passes --expect-fex for the currently supported partial mode.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_futex_wake
#define SYS_futex_wake 454
#endif
#ifndef SYS_futex_wait
#define SYS_futex_wait 455
#endif
#ifndef SYS_futex_requeue
#define SYS_futex_requeue 456
#endif
#ifndef FUTEX2_NUMA
#define FUTEX2_NUMA 0x04
#endif
#ifndef FUTEX2_MPOL
#define FUTEX2_MPOL 0x08
#endif

static uint32_t FutexA __attribute__((aligned(4))) = 0x12345678;
static uint32_t FutexB __attribute__((aligned(4))) = 0x87654321;

static int Fail(const char* Stage) {
  fprintf(stderr, "futex2 failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static long Wait2(const uint32_t* Address, uint64_t Value, uint64_t Mask, uint32_t Flags,
                  const struct timespec* Timeout, clockid_t ClockID) {
  errno = 0;
  return syscall(SYS_futex_wait, (unsigned long)(uintptr_t)Address, Value, Mask, Flags, Timeout, ClockID);
}

static long Wake2(const uint32_t* Address, uint64_t Mask, int32_t Count, uint32_t Flags) {
  errno = 0;
  return syscall(SYS_futex_wake, (unsigned long)(uintptr_t)Address, Mask, Count, Flags);
}

static long Requeue2(const struct futex_waitv* Waiters, uint32_t Flags, int32_t WakeCount, int32_t RequeueCount) {
  errno = 0;
  return syscall(SYS_futex_requeue, Waiters, Flags, WakeCount, RequeueCount);
}

static int IsError(long Result, int Error) {
  return Result == -1 && errno == Error;
}

static struct futex_waitv Entry(uint64_t Value, const uint32_t* Address, uint32_t Flags) {
  return (struct futex_waitv) {
    .val = Value,
    .uaddr = (uint64_t)(uintptr_t)Address,
    .flags = Flags,
    .__reserved = 0,
  };
}

int main(int Argc, char** Argv) {
  const int ExpectFEX = Argc > 1 && strcmp(Argv[1], "--expect-fex") == 0;
  const uint32_t Private32 = FUTEX_32 | FUTEX_PRIVATE_FLAG;

  errno = 0;
  if (Wait2(&FutexA, FutexA ^ 1U, UINT64_MAX, Private32, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("high wait mask rejected before key access");
  }
  errno = 0;
  if (Wait2(&FutexA, UINT64_C(0x100000001), UINT64_C(1), Private32, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("high wait value rejected before key access");
  }
  errno = 0;
  if (Wait2(&FutexA, FutexA ^ 1U, 1, FUTEX_PRIVATE_FLAG | FUTEX2_SIZE_U16, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("unsupported futex width");
  }
  errno = 0;
  if (Wait2(&FutexA, FutexA ^ 1U, 1, Private32 | 0x10, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("unknown futex flag");
  }
  errno = 0;
  if (Wait2((const uint32_t*)(uintptr_t)1, 0, 1, Private32, (const struct timespec*)(uintptr_t)1, -1) != -1 ||
      errno != EINVAL) {
    return Fail("invalid clock precedes timeout and address access");
  }
  errno = 0;
  if (Wait2(&FutexA, FutexA, 0, Private32, (const struct timespec*)(uintptr_t)1, CLOCK_MONOTONIC) != -1 || errno != EFAULT) {
    return Fail("timeout copy precedes zero-mask validation");
  }
  errno = 0;
  if (Wait2(&FutexA, FutexA, 0, Private32, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("zero wait mask");
  }
  errno = 0;
  if (Wait2(&FutexA, FutexA ^ 1U, 1, Private32, NULL, -1) != -1 || errno != EAGAIN) {
    return Fail("clock id ignored without timeout");
  }

  const struct timespec AbsoluteZero = {.tv_sec = 0, .tv_nsec = 0};
  errno = 0;
  if (Wait2(&FutexA, FutexA, 1, Private32, &AbsoluteZero, CLOCK_MONOTONIC) != -1 || errno != ETIMEDOUT) {
    return Fail("absolute zero timeout");
  }

  errno = 0;
  if (Wake2((const uint32_t*)(uintptr_t)UINT64_C(0x0001000000000000), 1, 0, Private32) != -1 || errno != EFAULT) {
    return Fail("strict zero-count wake still validates its key");
  }
  if (Wake2(&FutexA, 1, 0, Private32) != 0) {
    return Fail("strict zero-count wake");
  }

  struct futex_waitv RequeueWaiters[2] = {
    Entry(FutexA, &FutexA, Private32),
    Entry(FutexB, &FutexB, Private32),
  };
  errno = 0;
  if (Requeue2(RequeueWaiters, 1, 0, 0) != -1 || errno != EINVAL) {
    return Fail("requeue outer flags");
  }
  RequeueWaiters[1].flags = FUTEX_32;
  errno = 0;
  const long MismatchedFlagsResult = Requeue2(RequeueWaiters, 0, 0, 0);
  if (ExpectFEX) {
    if (MismatchedFlagsResult != -1 || errno != EINVAL) {
      return Fail("requeue waiter flags must match");
    }
  } else if (MismatchedFlagsResult != 0) {
    // The development host kernel predates the pinned kernel's futex2
    // requeue validation and currently accepts these differing key flags.
    // Keep that observation out of the FEX target expectation.
    return Fail("native host requeue behavior changed");
  }
  RequeueWaiters[1] = Entry(FutexB, &FutexB, Private32);
  RequeueWaiters[0].__reserved = 1;
  errno = 0;
  if (Requeue2(RequeueWaiters, 0, 0, 0) != -1 || errno != EINVAL) {
    return Fail("requeue reserved field");
  }
  RequeueWaiters[0] = Entry(0, (const uint32_t*)(uintptr_t)UINT64_C(0x0001000000000000), Private32);
  RequeueWaiters[1] = Entry(0, (const uint32_t*)(uintptr_t)UINT64_C(0x0001000000000000), Private32);
  errno = 0;
  if (Requeue2(RequeueWaiters, 0, -1, 0) != -1 || errno != EINVAL) {
    return Fail("negative requeue counts precede futex key access");
  }
  RequeueWaiters[0] = Entry(FutexA ^ 1U, &FutexA, Private32);
  RequeueWaiters[1] = Entry(FutexB, &FutexB, Private32);
  errno = 0;
  if (Requeue2(RequeueWaiters, 0, 0, 0) != -1 || errno != EAGAIN) {
    return Fail("requeue source value comparison");
  }
  RequeueWaiters[0] = Entry(FutexA, &FutexA, Private32);
  if (Requeue2(RequeueWaiters, 0, 0, 0) != 0) {
    return Fail("zero-count matching requeue");
  }

  if (ExpectFEX) {
    errno = 0;
    if (Wait2(&FutexA, FutexA, 1, Private32 | FUTEX2_NUMA, NULL, CLOCK_MONOTONIC) != -1 || errno != EOPNOTSUPP) {
      return Fail("NUMA futex boundary");
    }
    errno = 0;
    if (Wake2(&FutexA, 1, 1, Private32 | FUTEX2_MPOL) != -1 || errno != EOPNOTSUPP) {
      return Fail("MPOL futex boundary");
    }
  }

  uint32_t* PrivateMapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (PrivateMapping == MAP_FAILED) {
    return Fail("private VMA mmap");
  }
  *PrivateMapping = 0xabcdef01;
  errno = 0;
  if (Wait2(PrivateMapping, *PrivateMapping, 1, FUTEX_32, &AbsoluteZero, CLOCK_MONOTONIC) != -1 || errno != ETIMEDOUT) {
    return Fail("shared-mode private VMA timeout");
  }
  if (munmap(PrivateMapping, 4096) != 0) {
    return Fail("private VMA munmap");
  }

  puts(ExpectFEX ? "FEX_FUTEX2_OK" : "NATIVE_FUTEX2_OK");
  return 7;
}
