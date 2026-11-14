// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 test/fixtures/elf-private-futex.c -o /tmp/elf-private-futex
//   /tmp/elf-private-futex
// A FEX/Wasm run passes --expect-fex to check runtime-specific boundaries.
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

static uint32_t FutexWord __attribute__((aligned(4))) = 0x12345678;

static int Fail(const char* Stage) {
  fprintf(stderr, "private-futex failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static long FutexCall(uintptr_t Address, int Operation, uint32_t Value, const struct timespec* Timeout,
                      uint32_t Bitset) {
  errno = 0;
  return syscall(SYS_futex, Address, Operation, Value, Timeout, 0, Bitset);
}

static long FutexRequeueCall(uintptr_t Source, int Operation, uint32_t WakeCount, uint32_t RequeueCount,
                             uintptr_t Destination, uint32_t CompareValue) {
  errno = 0;
  return syscall(SYS_futex, (unsigned long)Source, (unsigned long)Operation, (unsigned long)WakeCount,
                 (unsigned long)RequeueCount, (unsigned long)Destination, (unsigned long)CompareValue);
}

static int IsError(long Result, int Error) {
  return Result == -1 && errno == Error;
}

static int CheckWakeWithoutWaiter(uintptr_t Address, int ExpectFEX) {
  const long Result = FutexCall(Address, FUTEX_WAKE_PRIVATE, 1, NULL, 0);
  if (ExpectFEX) {
    return Result == 0;
  }
  // Linux kernels may fault in or reject an unmapped address while deriving
  // the futex key; both are valid native reference outcomes for this probe.
  return Result == 0 || IsError(Result, EFAULT);
}

int main(int Argc, char** Argv) {
  const int ExpectFEX = Argc > 1 && strcmp(Argv[1], "--expect-fex") == 0;

  errno = 0;
  if (FutexCall((uintptr_t)&FutexWord, FUTEX_WAIT_PRIVATE, 0, NULL, 0) != -1 || errno != EAGAIN) {
    return Fail("mismatched wait value");
  }

  const struct timespec ZeroTimeout = {.tv_sec = 0, .tv_nsec = 0};
  errno = 0;
  if (FutexCall((uintptr_t)&FutexWord, FUTEX_WAIT_PRIVATE, FutexWord, &ZeroTimeout, 0) != -1 || errno != ETIMEDOUT) {
    return Fail("zero relative timeout");
  }

  const struct timespec ShortTimeout = {.tv_sec = 0, .tv_nsec = 2000000};
  errno = 0;
  if (FutexCall((uintptr_t)&FutexWord, FUTEX_WAIT_PRIVATE, FutexWord, &ShortTimeout, 0) != -1 || errno != ETIMEDOUT) {
    return Fail("short private wait timeout");
  }

  errno = 0;
  if (FutexCall((uintptr_t)&FutexWord, FUTEX_WAIT_BITSET_PRIVATE, FutexWord, NULL, 0) != -1 || errno != EINVAL) {
    return Fail("zero wait bitset");
  }

  uint32_t* PrivateMapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (PrivateMapping == MAP_FAILED) {
    return Fail("private anonymous mmap");
  }
  *PrivateMapping = 0xabcdef01;
  errno = 0;
  if (FutexCall((uintptr_t)PrivateMapping, FUTEX_WAIT, 0, NULL, 0) != -1 || errno != EAGAIN) {
    return Fail("shared-mode wait value mismatch on private VMA");
  }
  errno = 0;
  if (FutexCall((uintptr_t)PrivateMapping, FUTEX_WAIT, *PrivateMapping, &ZeroTimeout, 0) != -1 || errno != ETIMEDOUT) {
    return Fail("shared-mode private-VMA timeout");
  }
  if (FutexCall((uintptr_t)PrivateMapping, FUTEX_WAKE, 1, NULL, 0) != 0) {
    return Fail("shared-mode wake on private VMA");
  }
  if (FutexRequeueCall((uintptr_t)PrivateMapping, FUTEX_REQUEUE, 0, 1, (uintptr_t)(PrivateMapping + 1), 0) != 0) {
    return Fail("shared-mode requeue on private VMA");
  }
  errno = 0;
  if (FutexRequeueCall((uintptr_t)PrivateMapping, FUTEX_CMP_REQUEUE, 0, 1, (uintptr_t)(PrivateMapping + 1),
                       *PrivateMapping + 1) != -1 || errno != EAGAIN) {
    return Fail("shared-mode cmp-requeue mismatch");
  }
  errno = 0;
  if (FutexRequeueCall((uintptr_t)PrivateMapping, FUTEX_CMP_REQUEUE, 0, 1, UINT64_C(0x0000800000000000),
                       *PrivateMapping + 1) != -1 || errno != EFAULT) {
    return Fail("requeue destination validation before comparison");
  }
  errno = 0;
  if (FutexRequeueCall(UINT64_C(0x0000800000000000), FUTEX_REQUEUE, UINT32_MAX, 0,
                       (uintptr_t)(PrivateMapping + 1), 0) != -1 || errno != EINVAL) {
    return Fail("negative requeue wake count before address lookup");
  }

  uint32_t* SharedMapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (SharedMapping == MAP_FAILED) {
    if (!ExpectFEX || (errno != EINVAL && errno != EOPNOTSUPP)) {
      return Fail("shared anonymous mmap");
    }
    fprintf(stderr, "shared-backing allocation unavailable; backing-key checks unverified\n");
  } else {
    *SharedMapping = 0xabcdef01;
    if (ExpectFEX) {
      errno = 0;
      if (FutexCall((uintptr_t)SharedMapping, FUTEX_WAIT, *SharedMapping, &ZeroTimeout, 0) != -1 || errno != EOPNOTSUPP) {
        return Fail("shared VMA wait boundary");
      }
      errno = 0;
      if (FutexCall((uintptr_t)SharedMapping, FUTEX_WAKE, 1, NULL, 0) != -1 || errno != EOPNOTSUPP) {
        return Fail("shared VMA wake boundary");
      }
      if (FutexRequeueCall((uintptr_t)PrivateMapping, FUTEX_REQUEUE, 0, 1, (uintptr_t)SharedMapping, 0) != -1 ||
          errno != EOPNOTSUPP) {
        return Fail("shared VMA requeue destination boundary");
      }
    } else {
      errno = 0;
      if (FutexCall((uintptr_t)SharedMapping, FUTEX_WAIT, *SharedMapping, &ZeroTimeout, 0) != -1 || errno != ETIMEDOUT) {
        return Fail("native shared VMA timeout");
      }
      if (FutexCall((uintptr_t)SharedMapping, FUTEX_WAKE, 1, NULL, 0) != 0) {
        return Fail("native shared VMA wake");
      }
      if (FutexRequeueCall((uintptr_t)PrivateMapping, FUTEX_REQUEUE, 0, 1, (uintptr_t)SharedMapping, 0) != 0) {
        return Fail("native shared VMA requeue");
      }
    }
    if (munmap(SharedMapping, 4096) != 0) {
      return Fail("shared anonymous munmap");
    }
  }
  if (munmap(PrivateMapping, 4096) != 0) {
    return Fail("private anonymous munmap");
  }

  errno = 0;
  if (FutexCall((uintptr_t)&FutexWord, FUTEX_WAKE_PRIVATE | FUTEX_CLOCK_REALTIME, 0, NULL, 0) != -1 || errno != ENOSYS) {
    return Fail("invalid realtime command");
  }

  if (!CheckWakeWithoutWaiter((uintptr_t)&FutexWord, ExpectFEX)) {
    return Fail("private wake without waiter");
  }

  void* Mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Mapping == MAP_FAILED) {
    return Fail("mmap");
  }
  const uintptr_t UnmappedAddress = (uintptr_t)Mapping;
  if (munmap(Mapping, 4096) != 0) {
    return Fail("munmap");
  }
  if (!CheckWakeWithoutWaiter(UnmappedAddress, ExpectFEX)) {
    return Fail("wake on unmapped numeric address");
  }
  if (!CheckWakeWithoutWaiter(0, ExpectFEX)) {
    return Fail("wake at null address");
  }

  // The current x86-64 FEX guest boundary is TASK_MAX_64BIT == 2^48.
  const uintptr_t AboveTaskMax = UINT64_C(0x0001000000000000);
  errno = 0;
  if (FutexCall(AboveTaskMax, FUTEX_WAKE_PRIVATE, 1, NULL, 0) != -1 || errno != EFAULT) {
    return Fail("address above current x86-64 TASK_MAX");
  }

  if (ExpectFEX) {
    errno = 0;
    if (FutexCall((uintptr_t)&FutexWord, FUTEX_WAIT, FutexWord, &ZeroTimeout, 0) != -1 || errno != ETIMEDOUT) {
      return Fail("shared-mode static-data VMA timeout");
    }
  }

  puts(ExpectFEX ? "FEX_PRIVATE_FUTEX_OK" : "NATIVE_PRIVATE_FUTEX_OK");
  return 7;
}
