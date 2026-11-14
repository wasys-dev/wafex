// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -Wall -Wextra -Werror -pthread test/fixtures/elf-futex-requeue-pi.c -o /tmp/elf-futex-requeue-pi
//   /tmp/elf-futex-requeue-pi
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

struct FutexPair {
  _Atomic uint32_t Mutex;
  _Atomic uint32_t Condition;
  _Atomic int Ready;
  _Atomic int WaitResult;
  _Atomic int WorkerError;
  int Timed;
};

static struct FutexPair* Pair;

static int Fail(const char* Stage, int Error) {
  fprintf(stderr, "futex requeue PI failure: %s (error=%d)\n", Stage, Error);
  return 1;
}

static void AddMilliseconds(struct timespec* Time, int Milliseconds) {
  Time->tv_sec += Milliseconds / 1000;
  Time->tv_nsec += (long)(Milliseconds % 1000) * 1000000L;
  if (Time->tv_nsec >= 1000000000L) {
    ++Time->tv_sec;
    Time->tv_nsec -= 1000000000L;
  }
}

static void* RequeueWaiter(void* Opaque) {
  struct FutexPair* State = Opaque;
  struct timespec Deadline;
  const struct timespec* DeadlinePointer = NULL;
  if (State->Timed) {
    if (clock_gettime(CLOCK_MONOTONIC, &Deadline) != 0) {
      atomic_store_explicit(&State->WorkerError, errno, memory_order_release);
      return NULL;
    }
    AddMilliseconds(&Deadline, 150);
    DeadlinePointer = &Deadline;
  }

  atomic_store_explicit(&State->Ready, 1, memory_order_release);
  const long Result = syscall(SYS_futex, &State->Condition,
                              FUTEX_WAIT_REQUEUE_PI | FUTEX_PRIVATE_FLAG, 0, DeadlinePointer,
                              &State->Mutex, 0);
  const int WaitError = Result == -1 ? errno : 0;
  atomic_store_explicit(&State->WaitResult, Result == 0 ? 0 : WaitError, memory_order_release);
  if (Result != 0) {
    return NULL;
  }

  const long UnlockResult = syscall(SYS_futex, &State->Mutex,
                                    FUTEX_UNLOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0);
  if (UnlockResult == -1) {
    atomic_store_explicit(&State->WorkerError, errno, memory_order_release);
  }
  return NULL;
}

static long CompareRequeue(struct FutexPair* State, uint32_t CompareValue) {
  return syscall(SYS_futex, &State->Condition,
                 FUTEX_CMP_REQUEUE_PI | FUTEX_PRIVATE_FLAG, 1, (unsigned long)1,
                 &State->Mutex, CompareValue);
}

static int ExerciseEmptyAndMismatch(void) {
  atomic_store_explicit(&Pair->Mutex, 0, memory_order_relaxed);
  atomic_store_explicit(&Pair->Condition, 0, memory_order_relaxed);
  long Result = CompareRequeue(Pair, 0);
  if (Result != 0 || atomic_load_explicit(&Pair->Mutex, memory_order_acquire) != 0) {
    return Fail("empty CMP_REQUEUE_PI", Result < 0 ? errno : (int)Result);
  }

  atomic_store_explicit(&Pair->Condition, 1, memory_order_release);
  Result = CompareRequeue(Pair, 0);
  atomic_store_explicit(&Pair->Condition, 0, memory_order_release);
  if (Result != -1 || errno != EAGAIN) {
    return Fail("CMP_REQUEUE_PI comparison mismatch", Result == -1 ? errno : (int)Result);
  }
  return 0;
}

static int ExerciseTimeoutCleanup(void) {
  atomic_store_explicit(&Pair->Mutex, 0, memory_order_relaxed);
  atomic_store_explicit(&Pair->Condition, 0, memory_order_relaxed);
  atomic_store_explicit(&Pair->Ready, 0, memory_order_relaxed);
  atomic_store_explicit(&Pair->WaitResult, -1, memory_order_relaxed);
  atomic_store_explicit(&Pair->WorkerError, 0, memory_order_relaxed);
  Pair->Timed = 1;

  const long LockResult = syscall(SYS_futex, &Pair->Mutex,
                                  FUTEX_LOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0);
  if (LockResult == -1) {
    return Fail("timeout owner lock", errno);
  }
  pthread_t Thread;
  int Error = pthread_create(&Thread, NULL, RequeueWaiter, Pair);
  if (Error != 0) {
    (void)syscall(SYS_futex, &Pair->Mutex, FUTEX_UNLOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0);
    return Fail("timeout pthread_create", Error);
  }
  Error = pthread_join(Thread, NULL);
  if (Error != 0) {
    return Fail("timeout pthread_join", Error);
  }
  const int WaitResult = atomic_load_explicit(&Pair->WaitResult, memory_order_acquire);
  if (WaitResult != ETIMEDOUT) {
    return Fail("absolute WAIT_REQUEUE_PI timeout", WaitResult);
  }
  const int WorkerError = atomic_load_explicit(&Pair->WorkerError, memory_order_acquire);
  if (WorkerError != 0) {
    return Fail("timeout worker cleanup", WorkerError);
  }
  const long UnlockResult = syscall(SYS_futex, &Pair->Mutex,
                                    FUTEX_UNLOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0);
  if (UnlockResult == -1) {
    return Fail("timeout owner unlock", errno);
  }

  const long WakeResult = syscall(SYS_futex, &Pair->Condition,
                                  FUTEX_WAKE | FUTEX_PRIVATE_FLAG, 1, 0, NULL, 0);
  if (WakeResult != 0) {
    return Fail("normal wake after timeout cleanup", WakeResult == -1 ? errno : (int)WakeResult);
  }
  return 0;
}

static int ExerciseHandoff(void) {
  atomic_store_explicit(&Pair->Mutex, 0, memory_order_relaxed);
  atomic_store_explicit(&Pair->Condition, 0, memory_order_relaxed);
  atomic_store_explicit(&Pair->Ready, 0, memory_order_relaxed);
  atomic_store_explicit(&Pair->WaitResult, -1, memory_order_relaxed);
  atomic_store_explicit(&Pair->WorkerError, 0, memory_order_relaxed);
  Pair->Timed = 0;

  const long LockResult = syscall(SYS_futex, &Pair->Mutex,
                                  FUTEX_LOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0);
  if (LockResult == -1) {
    return Fail("handoff owner lock", errno);
  }
  pthread_t Thread;
  int Error = pthread_create(&Thread, NULL, RequeueWaiter, Pair);
  if (Error != 0) {
    (void)syscall(SYS_futex, &Pair->Mutex, FUTEX_UNLOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0);
    return Fail("handoff pthread_create", Error);
  }
  while (!atomic_load_explicit(&Pair->Ready, memory_order_acquire)) {
    sched_yield();
  }

  struct timespec Deadline;
  if (clock_gettime(CLOCK_MONOTONIC, &Deadline) != 0) {
    return Fail("handoff monotonic clock", errno);
  }
  AddMilliseconds(&Deadline, 3000);
  long RequeueResult = 0;
  for (;;) {
    RequeueResult = CompareRequeue(Pair, 0);
    if (RequeueResult == 1) {
      break;
    }
    if (RequeueResult < 0) {
      (void)pthread_join(Thread, NULL);
      return Fail("CMP_REQUEUE_PI handoff", errno);
    }
    struct timespec Now;
    if (clock_gettime(CLOCK_MONOTONIC, &Now) != 0) {
      (void)pthread_join(Thread, NULL);
      return Fail("handoff deadline clock", errno);
    }
    if (Now.tv_sec > Deadline.tv_sec ||
        (Now.tv_sec == Deadline.tv_sec && Now.tv_nsec >= Deadline.tv_nsec)) {
      (void)pthread_join(Thread, NULL);
      return Fail("CMP_REQUEUE_PI did not see waiter", 0);
    }
    const struct timespec Pause = {.tv_sec = 0, .tv_nsec = 1000000L};
    (void)nanosleep(&Pause, NULL);
  }

  const long UnlockResult = syscall(SYS_futex, &Pair->Mutex,
                                    FUTEX_UNLOCK_PI | FUTEX_PRIVATE_FLAG, 0, NULL, NULL, 0);
  if (UnlockResult == -1) {
    (void)pthread_join(Thread, NULL);
    return Fail("handoff owner unlock", errno);
  }
  Error = pthread_join(Thread, NULL);
  if (Error != 0) {
    return Fail("handoff pthread_join", Error);
  }
  const int WaitResult = atomic_load_explicit(&Pair->WaitResult, memory_order_acquire);
  if (WaitResult != 0) {
    return Fail("WAIT_REQUEUE_PI acquire", WaitResult);
  }
  const int WorkerError = atomic_load_explicit(&Pair->WorkerError, memory_order_acquire);
  if (WorkerError != 0) {
    return Fail("handoff worker unlock", WorkerError);
  }
  if (atomic_load_explicit(&Pair->Mutex, memory_order_acquire) != 0) {
    return Fail("handoff final owner word", (int)atomic_load_explicit(&Pair->Mutex, memory_order_relaxed));
  }
  return 0;
}

int main(void) {
  Pair = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Pair == MAP_FAILED) {
    return Fail("private anonymous pair mapping", errno);
  }

  if (ExerciseEmptyAndMismatch() != 0 || ExerciseTimeoutCleanup() != 0 || ExerciseHandoff() != 0) {
    (void)munmap(Pair, 4096);
    return 1;
  }
  if (munmap(Pair, 4096) != 0) {
    return Fail("pair unmap", errno);
  }
  puts("NATIVE_FUTEX_REQUEUE_PI_OK");
  return 7;
}
