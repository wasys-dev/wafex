// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 test/fixtures/elf-futex-waitv.c -o /tmp/elf-futex-waitv
//   /tmp/elf-futex-waitv
// A FEX/Wasm run passes --expect-fex for the currently supported boundary.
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

#ifndef FUTEX_WAITV_MAX
#define FUTEX_WAITV_MAX 128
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
  fprintf(stderr, "futex-waitv failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static long Waitv(const struct futex_waitv* Waiters, uint32_t Count, uint32_t Flags,
                  const struct timespec* Timeout, clockid_t ClockID) {
  errno = 0;
  return syscall(SYS_futex_waitv, Waiters, Count, Flags, Timeout, ClockID);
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
  struct futex_waitv Waiters[2] = {
    Entry(FutexA, &FutexA, Private32),
    Entry(FutexB, &FutexB, Private32),
  };

  errno = 0;
  if (Waitv(NULL, 0, 1, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("outer flags precede count and array checks");
  }
  errno = 0;
  if (Waitv(NULL, 0, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("zero waiter count");
  }
  errno = 0;
  if (Waitv(Waiters, FUTEX_WAITV_MAX + 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("waiter count limit");
  }
  Waiters[0] = Entry(FutexA ^ 1U, &FutexA, Private32);
  errno = 0;
  if (Waitv(Waiters, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EAGAIN) {
    return Fail("no-timeout value mismatch");
  }

  // The first word matches and the second does not. Parsing both records and
  // comparing all words must return EAGAIN without leaving an enqueued entry.
  Waiters[0] = Entry(FutexA, &FutexA, Private32);
  Waiters[1] = Entry(FutexB ^ 1U, &FutexB, Private32);
  errno = 0;
  if (Waitv(Waiters, 2, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EAGAIN) {
    return Fail("later value mismatch in multiwait");
  }

  Waiters[0] = Entry(FutexA, &FutexA, Private32);
  const struct timespec AbsoluteZero = {.tv_sec = 0, .tv_nsec = 0};
  errno = 0;
  if (Waitv(Waiters, 1, 0, &AbsoluteZero, CLOCK_MONOTONIC) != -1 || errno != ETIMEDOUT) {
    return Fail("absolute zero timeout");
  }

  errno = 0;
  if (Waitv(Waiters, 1, 0, (const struct timespec*)(uintptr_t)1, -1) != -1 || errno != EINVAL) {
    return Fail("invalid clock precedes timeout copy");
  }
  const struct timespec InvalidTimeout = {.tv_sec = 0, .tv_nsec = 1000000000};
  errno = 0;
  if (Waitv(Waiters, 1, 0, &InvalidTimeout, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("invalid absolute timespec");
  }

  errno = 0;
  if (Waitv((const struct futex_waitv*)(uintptr_t)UINT64_MAX, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EFAULT) {
    return Fail("invalid waiter array address");
  }

  Waiters[0] = Entry(FutexA, &FutexA, Private32);
  Waiters[0].__reserved = 1;
  errno = 0;
  if (Waitv(Waiters, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("reserved field validation");
  }
  Waiters[0] = Entry(FutexA, &FutexA, FUTEX_PRIVATE_FLAG | FUTEX2_SIZE_U16);
  errno = 0;
  if (Waitv(Waiters, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("unsupported futex width");
  }
  Waiters[0] = Entry(UINT64_C(0x100000001), &FutexA, Private32);
  errno = 0;
  if (Waitv(Waiters, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("32-bit value upper bits");
  }
  Waiters[0] = Entry(FutexA, &FutexA, Private32 | 0x10);
  errno = 0;
  if (Waitv(Waiters, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EINVAL) {
    return Fail("unknown entry flag");
  }

  Waiters[0] = Entry(0, (const uint32_t*)(uintptr_t)UINT64_C(0x0001000000000000), Private32);
  errno = 0;
  if (Waitv(Waiters, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EFAULT) {
    return Fail("guest futex address above TASK_MAX");
  }

  // Linux requires FUTEX_32 and accepts these valid flag bits, but this
  // address-only queue does not implement NUMA/MPOL futex metadata.
  if (ExpectFEX) {
    Waiters[0] = Entry(FutexA, &FutexA, Private32 | FUTEX2_NUMA);
    errno = 0;
    if (Waitv(Waiters, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EOPNOTSUPP) {
      return Fail("NUMA futex mode boundary");
    }
    Waiters[0] = Entry(FutexA, &FutexA, Private32 | FUTEX2_MPOL);
    errno = 0;
    if (Waitv(Waiters, 1, 0, NULL, CLOCK_MONOTONIC) != -1 || errno != EOPNOTSUPP) {
      return Fail("MPOL futex mode boundary");
    }
  }

  uint32_t* PrivateMapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (PrivateMapping == MAP_FAILED) {
    return Fail("private VMA mmap");
  }
  *PrivateMapping = 0xabcdef01;
  Waiters[0] = Entry(*PrivateMapping, PrivateMapping, FUTEX_32);
  errno = 0;
  if (Waitv(Waiters, 1, 0, &AbsoluteZero, CLOCK_MONOTONIC) != -1 || errno != ETIMEDOUT) {
    return Fail("shared-mode private-VMA timeout");
  }
  if (munmap(PrivateMapping, 4096) != 0) {
    return Fail("private VMA munmap");
  }

  uint32_t* SharedMapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (SharedMapping == MAP_FAILED) {
    if (!ExpectFEX || (errno != EINVAL && errno != EOPNOTSUPP)) {
      return Fail("shared VMA mmap");
    }
    fprintf(stderr, "shared-backing allocation unavailable; waitv backing-key checks unverified\n");
  } else {
    *SharedMapping = 0xabcdef01;
    Waiters[0] = Entry(*SharedMapping, SharedMapping, FUTEX_32);
    errno = 0;
    const long SharedResult = Waitv(Waiters, 1, 0, &AbsoluteZero, CLOCK_MONOTONIC);
    if (ExpectFEX) {
      if (SharedResult != -1 || errno != EOPNOTSUPP) {
        return Fail("shared backing waitv boundary");
      }
    } else if (SharedResult != -1 || errno != ETIMEDOUT) {
      return Fail("native shared backing timeout");
    }
    if (munmap(SharedMapping, 4096) != 0) {
      return Fail("shared VMA munmap");
    }
  }

  puts(ExpectFEX ? "FEX_FUTEX_WAITV_OK" : "NATIVE_FUTEX_WAITV_OK");
  return 7;
}
