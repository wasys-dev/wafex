// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 -pthread test/fixtures/elf-futex-pi.c -o /tmp/elf-futex-pi
//   /tmp/elf-futex-pi
// A FEX/Wasm run passes --expect-fex and should print FEX_FUTEX_PI_OK.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t* Mutex;
static _Atomic int WorkerReady;
static _Atomic int WorkerAcquired;
static _Atomic int WorkerError;
static _Atomic int TimedWorkerResult = -1;

static int Fail(const char* Stage, int Error) {
  fprintf(stderr, "futex PI failure: %s (error=%d)\n", Stage, Error);
  return 1;
}

static void* Worker(void* Unused) {
  (void)Unused;
  atomic_store_explicit(&WorkerReady, 1, memory_order_release);
  const int Error = pthread_mutex_lock(Mutex);
  if (Error != 0) {
    atomic_store_explicit(&WorkerError, Error, memory_order_release);
    return NULL;
  }
  atomic_store_explicit(&WorkerAcquired, 1, memory_order_release);
  const int UnlockError = pthread_mutex_unlock(Mutex);
  if (UnlockError != 0) {
    atomic_store_explicit(&WorkerError, UnlockError, memory_order_release);
  }
  return NULL;
}

static int LockPIThenFastUnlock(uint32_t* Word) {
  *Word = 0;
  if (syscall(SYS_futex, Word, FUTEX_LOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0) != 0) {
    return Fail("raw PI lock for fast-unlock regression", errno);
  }

  uint32_t Expected = (uint32_t)syscall(SYS_gettid);
  if (!__atomic_compare_exchange_n(Word, &Expected, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
    return Fail("userspace PI fast unlock", (int)Expected);
  }
  return 0;
}

static int ExerciseFastUnlockQueueOperations(void) {
  uint32_t* Words = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Words == MAP_FAILED) {
    return Fail("fast-unlock futex mapping", errno);
  }

  uint32_t OtherWord = 0;
  if (LockPIThenFastUnlock(&Words[0]) != 0) {
    (void)munmap(Words, 4096);
    return 1;
  }
  long Result = syscall(SYS_futex, &Words[0], FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, NULL, 0);
  if (Result != 0) {
    (void)munmap(Words, 4096);
    return Fail("normal wake after PI fast unlock", errno);
  }
  Result = syscall(SYS_futex, &Words[0], FUTEX_WAKE_OP | FUTEX_PRIVATE_FLAG, 0, 0, &OtherWord,
                   FUTEX_OP(FUTEX_OP_SET, 1, FUTEX_OP_CMP_EQ, 0));
  if (Result != 0 || OtherWord != 1) {
    (void)munmap(Words, 4096);
    return Fail("wake-op after PI fast unlock", Result < 0 ? errno : (int)OtherWord);
  }

  if (LockPIThenFastUnlock(&Words[1]) != 0) {
    (void)munmap(Words, 4096);
    return 1;
  }
  Result = syscall(SYS_futex, &Words[1], FUTEX_REQUEUE | FUTEX_PRIVATE_FLAG, 0, 0, &OtherWord, 0);
  if (Result != 0) {
    (void)munmap(Words, 4096);
    return Fail("requeue after PI fast unlock", errno);
  }

  if (munmap(Words, 4096) != 0) {
    return Fail("fast-unlock futex unmap", errno);
  }
  return 0;
}

static void* TimedWorker(void* Unused) {
  (void)Unused;
  struct timespec Deadline;
  if (clock_gettime(CLOCK_REALTIME, &Deadline) != 0) {
    atomic_store_explicit(&TimedWorkerResult, errno, memory_order_release);
    return NULL;
  }
  Deadline.tv_sec += 3;
  atomic_store_explicit(&WorkerReady, 1, memory_order_release);
  const int Error = pthread_mutex_timedlock(Mutex, &Deadline);
  atomic_store_explicit(&TimedWorkerResult, Error, memory_order_release);
  if (Error == 0) {
    (void)pthread_mutex_unlock(Mutex);
  }
  return NULL;
}

static int ExerciseAddressReuseWhilePIWaits(void) {
  void* OldMapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (OldMapping == MAP_FAILED) {
    return Fail("PI address-reuse mapping", errno);
  }
  Mutex = OldMapping;

  pthread_mutexattr_t Attr;
  int Error = pthread_mutexattr_init(&Attr);
  if (Error != 0) {
    (void)munmap(OldMapping, 4096);
    return Fail("reuse pthread_mutexattr_init", Error);
  }
  Error = pthread_mutexattr_setprotocol(&Attr, PTHREAD_PRIO_INHERIT);
  if (Error != 0) {
    (void)pthread_mutexattr_destroy(&Attr);
    (void)munmap(OldMapping, 4096);
    return Fail("reuse pthread_mutexattr_setprotocol", Error);
  }
  Error = pthread_mutex_init(Mutex, &Attr);
  (void)pthread_mutexattr_destroy(&Attr);
  if (Error != 0) {
    (void)munmap(OldMapping, 4096);
    return Fail("reuse pthread_mutex_init", Error);
  }
  Error = pthread_mutex_lock(Mutex);
  if (Error != 0) {
    (void)pthread_mutex_destroy(Mutex);
    (void)munmap(OldMapping, 4096);
    return Fail("reuse owner lock", Error);
  }

  atomic_store_explicit(&WorkerReady, 0, memory_order_relaxed);
  atomic_store_explicit(&TimedWorkerResult, -1, memory_order_relaxed);
  pthread_t Thread;
  Error = pthread_create(&Thread, NULL, TimedWorker, NULL);
  if (Error != 0) {
    (void)pthread_mutex_unlock(Mutex);
    (void)pthread_mutex_destroy(Mutex);
    (void)munmap(OldMapping, 4096);
    return Fail("address-reuse pthread_create", Error);
  }
  while (!atomic_load_explicit(&WorkerReady, memory_order_acquire)) {
    sched_yield();
  }
  const struct timespec Delay = {.tv_sec = 0, .tv_nsec = 20000000};
  while (nanosleep(&Delay, NULL) != 0 && errno == EINTR) {
  }
  if (atomic_load_explicit(&TimedWorkerResult, memory_order_acquire) != -1) {
    (void)pthread_join(Thread, NULL);
    (void)munmap(OldMapping, 4096);
    return Fail("PI waiter did not remain active", atomic_load_explicit(&TimedWorkerResult, memory_order_relaxed));
  }
  if ((__atomic_load_n((uint32_t*)Mutex, __ATOMIC_ACQUIRE) & FUTEX_WAITERS) == 0) {
    (void)pthread_join(Thread, NULL);
    (void)munmap(OldMapping, 4096);
    return Fail("PI waiter did not reach host queue", 0);
  }

  if (munmap(OldMapping, 4096) != 0) {
    (void)pthread_join(Thread, NULL);
    return Fail("old PI mapping unmap", errno);
  }
  void* NewMapping = mmap(OldMapping, 4096, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (NewMapping == MAP_FAILED || NewMapping != OldMapping) {
    (void)pthread_join(Thread, NULL);
    return Fail("reuse PI guest address", errno);
  }
  Mutex = NewMapping;

  uint32_t OtherWord = 0;
  const long Result = syscall(SYS_futex, Mutex, FUTEX_WAKE_OP | FUTEX_PRIVATE_FLAG, 0, 0, &OtherWord,
                              FUTEX_OP(FUTEX_OP_SET, 1, FUTEX_OP_CMP_EQ, 0));
  if (Result != 0 || OtherWord != 1) {
    (void)pthread_join(Thread, NULL);
    (void)munmap(NewMapping, 4096);
    return Fail("new backing at reused PI address", Result < 0 ? errno : (int)OtherWord);
  }

  Error = pthread_join(Thread, NULL);
  if (Error != 0) {
    (void)munmap(NewMapping, 4096);
    return Fail("address-reuse pthread_join", Error);
  }
  if (atomic_load_explicit(&TimedWorkerResult, memory_order_acquire) != ETIMEDOUT) {
    (void)munmap(NewMapping, 4096);
    return Fail("old PI waiter timed out after address reuse",
                atomic_load_explicit(&TimedWorkerResult, memory_order_relaxed));
  }
  if (munmap(NewMapping, 4096) != 0) {
    return Fail("new PI mapping unmap", errno);
  }
  return 0;
}

int main(int Argc, char** Argv) {
  const int ExpectFEX = Argc > 1 && strcmp(Argv[1], "--expect-fex") == 0;
  void* Mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Mapping == MAP_FAILED) {
    return Fail("private anonymous mutex mapping", errno);
  }
  Mutex = Mapping;

  pthread_mutexattr_t Attr;
  int Error = pthread_mutexattr_init(&Attr);
  if (Error != 0) {
    return Fail("pthread_mutexattr_init", Error);
  }
  Error = pthread_mutexattr_setprotocol(&Attr, PTHREAD_PRIO_INHERIT);
  if (Error != 0) {
    return Fail("pthread_mutexattr_setprotocol", Error);
  }
  Error = pthread_mutex_init(Mutex, &Attr);
  if (Error != 0) {
    return Fail("pthread_mutex_init", Error);
  }
  Error = pthread_mutexattr_destroy(&Attr);
  if (Error != 0) {
    return Fail("pthread_mutexattr_destroy", Error);
  }

  Error = pthread_mutex_lock(Mutex);
  if (Error != 0) {
    return Fail("initial lock", Error);
  }
  Error = pthread_mutex_trylock(Mutex);
  if (Error != EBUSY) {
    (void)pthread_mutex_unlock(Mutex);
    return Fail("trylock of owned PI mutex must report EBUSY", Error);
  }
  Error = pthread_mutex_unlock(Mutex);
  if (Error != 0) {
    return Fail("initial unlock", Error);
  }
  if (ExerciseFastUnlockQueueOperations() != 0) {
    return 1;
  }

  Error = pthread_mutex_lock(Mutex);
  if (Error != 0) {
    return Fail("handoff owner lock", Error);
  }
  pthread_t Thread;
  Error = pthread_create(&Thread, NULL, Worker, NULL);
  if (Error != 0) {
    (void)pthread_mutex_unlock(Mutex);
    return Fail("pthread_create", Error);
  }

  while (!atomic_load_explicit(&WorkerReady, memory_order_acquire)) {
    sched_yield();
  }
  const struct timespec Delay = {.tv_sec = 0, .tv_nsec = 20000000};
  while (nanosleep(&Delay, NULL) != 0 && errno == EINTR) {
  }
  if (atomic_load_explicit(&WorkerAcquired, memory_order_acquire)) {
    (void)pthread_mutex_unlock(Mutex);
    (void)pthread_join(Thread, NULL);
    return Fail("worker passed PI mutex before owner unlock", 0);
  }

  Error = pthread_mutex_unlock(Mutex);
  if (Error != 0) {
    (void)pthread_join(Thread, NULL);
    return Fail("handoff owner unlock", Error);
  }
  Error = pthread_join(Thread, NULL);
  if (Error != 0) {
    return Fail("pthread_join", Error);
  }
  Error = atomic_load_explicit(&WorkerError, memory_order_acquire);
  if (Error != 0) {
    return Fail("worker PI lock/unlock", Error);
  }
  if (!atomic_load_explicit(&WorkerAcquired, memory_order_acquire)) {
    return Fail("worker did not acquire after handoff", 0);
  }
  Error = pthread_mutex_destroy(Mutex);
  if (Error != 0) {
    return Fail("pthread_mutex_destroy", Error);
  }
  if (munmap(Mapping, 4096) != 0) {
    return Fail("private anonymous mutex unmap", errno);
  }
  if (ExpectFEX && ExerciseAddressReuseWhilePIWaits() != 0) {
    return 1;
  }

  puts(ExpectFEX ? "FEX_FUTEX_PI_OK" : "NATIVE_FUTEX_PI_OK");
  return 7;
}
