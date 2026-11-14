// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 -pthread test/fixtures/elf-futex-shared-file-alias.c -o /tmp/elf-futex-shared-file-alias
//   /tmp/elf-futex-shared-file-alias
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif

enum { GuestPageSize = 4096 };

struct WaitContext {
  uint32_t* Address;
  int Error;
};

static int Fail(const char* Stage) {
  fprintf(stderr, "shared-file futex alias failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static long FutexCall(uint32_t* Address, int Operation, uint32_t Value, const struct timespec* Timeout) {
  return syscall(SYS_futex, (long)(uintptr_t)Address, (long)Operation, (long)Value,
                 (long)(uintptr_t)Timeout, 0L, 0L);
}

static void* WaitForSharedWord(void* Opaque) {
  struct WaitContext* Context = Opaque;
  const struct timespec Timeout = {.tv_sec = 0, .tv_nsec = 100000000};
  for (;;) {
    const long Result = FutexCall(Context->Address, FUTEX_WAIT, 0, &Timeout);
    if (Result == 0) {
      if (__atomic_load_n(Context->Address, __ATOMIC_ACQUIRE) != 0) {
        return NULL;
      }
      // A spurious wake does not finish this test; re-enter the same logical
      // wait until the main thread publishes the value.
      continue;
    }
    if (errno == EINTR) {
      continue;
    }
    if ((errno == EAGAIN || errno == ETIMEDOUT) && __atomic_load_n(Context->Address, __ATOMIC_ACQUIRE) != 0) {
      return NULL;
    }
    if (errno == ETIMEDOUT) {
      continue;
    }
    Context->Error = errno != 0 ? errno : EIO;
    return NULL;
  }
}

int main(void) {
  int FD = memfd_create("fex-futex-shared-file-alias", MFD_CLOEXEC);
  if (FD < 0) {
    return Fail("memfd_create");
  }
  if (ftruncate(FD, GuestPageSize) != 0) {
    close(FD);
    return Fail("ftruncate");
  }

  uint32_t* Source = mmap(NULL, GuestPageSize, PROT_READ | PROT_WRITE, MAP_SHARED, FD, 0);
  if (Source == MAP_FAILED) {
    close(FD);
    return Fail("source MAP_SHARED");
  }
  __atomic_store_n(Source, 0, __ATOMIC_RELEASE);

  uint32_t* Alias = mremap(Source, 0, GuestPageSize, MREMAP_MAYMOVE);
  if (Alias == MAP_FAILED) {
    const int Error = errno;
    munmap(Source, GuestPageSize);
    close(FD);
    errno = Error;
    return Fail("zero-length shared-file alias");
  }
  if (Alias == Source) {
    munmap(Alias, GuestPageSize);
    munmap(Source, GuestPageSize);
    close(FD);
    return Fail("alias address equals source");
  }
  // Both mappings must remain usable after the original guest descriptor is
  // closed; the backing owns its stable file reference.
  close(FD);

  struct WaitContext Context = {.Address = Alias, .Error = 0};
  pthread_t WaitThread;
  const int ThreadError = pthread_create(&WaitThread, NULL, WaitForSharedWord, &Context);
  if (ThreadError != 0) {
    munmap(Alias, GuestPageSize);
    munmap(Source, GuestPageSize);
    errno = ThreadError;
    return Fail("pthread_create");
  }

  // Keep the futex value unchanged while probing for the queued waiter. This
  // makes a zero wake result retryable without losing the eventual wake.
  struct timespec Delay = {.tv_sec = 0, .tv_nsec = 1000000};
  long WakeResult = 0;
  for (unsigned Attempt = 0; Attempt < 5000; ++Attempt) {
    WakeResult = FutexCall(Source, FUTEX_WAKE, 1, NULL);
    if (WakeResult == 1) {
      __atomic_store_n(Source, 1, __ATOMIC_RELEASE);
      break;
    }
    if (WakeResult < 0) {
      break;
    }
    nanosleep(&Delay, NULL);
  }
  if (WakeResult != 1) {
    // Let a worker with an unsupported or unimplemented key path observe the
    // changed value after its bounded wait, then report the missing wake.
    WakeResult = FutexCall(Source, FUTEX_WAKE, 1, NULL);
    if (WakeResult == 1) {
      __atomic_store_n(Source, 1, __ATOMIC_RELEASE);
    } else {
      __atomic_store_n(Source, 1, __ATOMIC_RELEASE);
      (void)FutexCall(Alias, FUTEX_WAKE, 1, NULL);
    }
  }

  void* ThreadResult = NULL;
  const int JoinError = pthread_join(WaitThread, &ThreadResult);
  if (JoinError != 0) {
    errno = JoinError;
    munmap(Alias, GuestPageSize);
    munmap(Source, GuestPageSize);
    return Fail("pthread_join");
  }
  if (WakeResult != 1 || Context.Error != 0 || ThreadResult != NULL ||
      __atomic_load_n(Alias, __ATOMIC_ACQUIRE) != 1) {
    munmap(Alias, GuestPageSize);
    munmap(Source, GuestPageSize);
    errno = Context.Error;
    return Fail("shared-file alias wait/wake");
  }
  if (munmap(Alias, GuestPageSize) != 0 || munmap(Source, GuestPageSize) != 0) {
    return Fail("munmap");
  }

#ifdef EXPECT_FEX
  puts("FEX_SHARED_FILE_FUTEX_ALIAS_OK");
#else
  puts("NATIVE_SHARED_FILE_FUTEX_ALIAS_OK");
#endif
  return 7;
}
