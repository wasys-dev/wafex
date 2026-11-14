// SPDX-License-Identifier: MIT
// Run with two Linux/Wasm Workers and the one-shot receiver prepare fault
// applied only to a private copy of the kernel JavaScript candidate.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef WORKER_PUBLICATION_EXPECT_ABORT
#define WORKER_PUBLICATION_EXPECT_ABORT 0
#endif
#if WORKER_PUBLICATION_EXPECT_ABORT != 0 && WORKER_PUBLICATION_EXPECT_ABORT != 1
#error "WORKER_PUBLICATION_EXPECT_ABORT must be zero or one"
#endif

enum {
  CtorFailedPublication = 1,
  CtorSuccessfulPublication = 2,
};

enum {
  PhaseCheckFirst = 1,
  PhaseWaitForRetry = 2,
  PhaseRunRetry = 3,
};

static _Atomic int ConstructorCalls[3];
static _Atomic int Phase;
static sem_t WorkerReady;
static sem_t WorkerCheckedAbort;
static sem_t WorkerFinished;

// Export this function so both test DSOs can record whether their constructors
// ran in the single shared process memory.
__attribute__((visibility("default"))) void worker_publication_note_ctor(int Kind) {
  if (Kind >= 0 && Kind < (int)(sizeof(ConstructorCalls) / sizeof(ConstructorCalls[0])))
    atomic_fetch_add_explicit(&ConstructorCalls[Kind], 1, memory_order_relaxed);
}

static void Fail(const char *Message) {
  char Buffer[512];
  const int Length = snprintf(Buffer, sizeof(Buffer), "::vm-test::fail: %s\n", Message);
  if (Length > 0) (void)write(STDOUT_FILENO, Buffer, (size_t)Length);
  for (;;) (void)sched_yield();
}

static void CopyDLError(char *Destination, size_t Capacity) {
  const char *Message = dlerror();
  if (!Message) Message = "no dlerror text";
  if (!Capacity) return;
  const size_t Length = strnlen(Message, Capacity - 1);
  memcpy(Destination, Message, Length);
  Destination[Length] = '\0';
}

typedef int (*ReadInt)(void);
typedef int (*WriteInt)(int);

static ReadInt ResolveReadInt(void *Handle, const char *Name) {
  dlerror();
  void *Address = dlsym(Handle, Name);
  if (!Address || dlerror()) return NULL;
  ReadInt Result;
  _Static_assert(sizeof(Result) == sizeof(Address), "function and data pointers must match");
  memcpy(&Result, &Address, sizeof(Result));
  return Result;
}

static WriteInt ResolveWriteInt(void *Handle, const char *Name) {
  dlerror();
  void *Address = dlsym(Handle, Name);
  if (!Address || dlerror()) return NULL;
  WriteInt Result;
  _Static_assert(sizeof(Result) == sizeof(Address), "function and data pointers must match");
  memcpy(&Result, &Address, sizeof(Result));
  return Result;
}

struct WorkerRequest {
  void *BaseHandle;
  _Atomic int FirstCheckPassed;
  _Atomic int RetryCallPassed;
  char Error[192];
};

static void *Worker(void *Opaque) {
  struct WorkerRequest *Request = Opaque;
  void *BaseHandle = dlopen("/plugins/libpublication-base.so", RTLD_NOW | RTLD_LOCAL);
  ReadInt BaseValue = BaseHandle ? ResolveReadInt(BaseHandle, "publication_base_value") : NULL;
  ReadInt BaseCtorCount = BaseHandle ? ResolveReadInt(BaseHandle, "publication_base_ctor_count") : NULL;
  if (!BaseHandle || BaseHandle != Request->BaseHandle || !BaseValue || !BaseCtorCount ||
      BaseValue() != 47 || BaseCtorCount() != 1)
    return (void *)(uintptr_t)1;
  if (sem_post(&WorkerReady) != 0) return (void *)(uintptr_t)2;

  while (atomic_load_explicit(&Phase, memory_order_acquire) < PhaseCheckFirst)
    (void)sched_yield();
  const int BaseStillWorks = BaseValue() == 47 && BaseCtorCount() == 1;
  atomic_store_explicit(&Request->FirstCheckPassed, BaseStillWorks, memory_order_release);
  if (sem_post(&WorkerCheckedAbort) != 0) return (void *)(uintptr_t)3;

  while (atomic_load_explicit(&Phase, memory_order_acquire) < PhaseRunRetry)
    (void)sched_yield();
  void *RetryHandle = dlopen("/plugins/libpublication-retry.so", RTLD_NOW | RTLD_LOCAL);
  if (!RetryHandle) {
    CopyDLError(Request->Error, sizeof(Request->Error));
    (void)sem_post(&WorkerFinished);
    return (void *)(uintptr_t)4;
  }
  ReadInt RetryValue = ResolveReadInt(RetryHandle, "publication_retry_value");
  ReadInt RetryCtorCount = ResolveReadInt(RetryHandle, "publication_retry_ctor_count");
  const int Passed = RetryValue && RetryCtorCount && RetryValue() == 73 && RetryCtorCount() == 1 &&
      atomic_load_explicit(&ConstructorCalls[CtorSuccessfulPublication], memory_order_relaxed) == 1;
  atomic_store_explicit(&Request->RetryCallPassed, Passed, memory_order_release);
  if (!Passed && !Request->Error[0])
    (void)snprintf(Request->Error, sizeof(Request->Error), "published child call or constructor count mismatch");
  if (sem_post(&WorkerFinished) != 0) return (void *)(uintptr_t)5;
  return Passed ? NULL : (void *)(uintptr_t)6;
}

static void WaitSemaphore(sem_t *Semaphore, const char *Name) {
  while (sem_wait(Semaphore) != 0) {
    if (errno == EINTR) continue;
    char Buffer[192];
    (void)snprintf(Buffer, sizeof(Buffer), "sem_wait failed: %s", Name);
    Fail(Buffer);
  }
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  if (sem_init(&WorkerReady, 0, 0) != 0 || sem_init(&WorkerCheckedAbort, 0, 0) != 0 ||
      sem_init(&WorkerFinished, 0, 0) != 0)
    Fail("semaphore initialization failed");

  void *BaseHandle = dlopen("/plugins/libpublication-base.so", RTLD_NOW | RTLD_LOCAL);
  ReadInt BaseValue = BaseHandle ? ResolveReadInt(BaseHandle, "publication_base_value") : NULL;
  WriteInt BaseWrite = BaseHandle ? ResolveWriteInt(BaseHandle, "publication_base_write") : NULL;
  ReadInt BaseCtorCount = BaseHandle ? ResolveReadInt(BaseHandle, "publication_base_ctor_count") : NULL;
  if (!BaseHandle || !BaseValue || !BaseWrite || !BaseCtorCount || BaseValue() != 41 ||
      BaseCtorCount() != 1 || BaseWrite(47) != 47 || BaseValue() != 47)
    Fail("baseline DSO did not initialize and remain callable");

  struct WorkerRequest Request = { .BaseHandle = BaseHandle };
  pthread_t Thread;
  const int CreateError = pthread_create(&Thread, NULL, Worker, &Request);
  if (CreateError != 0) Fail("pthread_create failed");
  WaitSemaphore(&WorkerReady, "worker ready");

  dlerror();
  void *FirstHandle = dlopen("/plugins/libpublication-fail.so", RTLD_NOW | RTLD_LOCAL);
#if WORKER_PUBLICATION_EXPECT_ABORT
  char FirstError[192] = {0};
  if (!FirstHandle) CopyDLError(FirstError, sizeof(FirstError));
  if (FirstHandle || !FirstError[0] || !strstr(FirstError, "rolled back"))
    Fail("injected receiver prepare failure did not return NULL with rollback dlerror");
  if (atomic_load_explicit(&ConstructorCalls[CtorFailedPublication], memory_order_relaxed) != 0)
    Fail("rejected DSO constructor ran before publication completed");
#else
  ReadInt FirstValue = FirstHandle ? ResolveReadInt(FirstHandle, "publication_failed_value") : NULL;
  if (!FirstHandle || !FirstValue || FirstValue() != 13 ||
      atomic_load_explicit(&ConstructorCalls[CtorFailedPublication], memory_order_relaxed) != 1)
    Fail("normal first DSO publication did not initialize and remain callable");
#endif
  if (BaseValue() != 47 || BaseCtorCount() != 1)
    Fail("baseline DSO stopped working after the first publication attempt");

  atomic_store_explicit(&Phase, PhaseCheckFirst, memory_order_release);
  WaitSemaphore(&WorkerCheckedAbort, "worker first-publication check");
  if (!atomic_load_explicit(&Request.FirstCheckPassed, memory_order_acquire))
    Fail("child baseline DSO stopped working after the first publication attempt");

  atomic_store_explicit(&Phase, PhaseWaitForRetry, memory_order_release);
  // Keep the receiver Worker executing its normal poll/yield path while the
  // parent publishes a second, valid local group.
  void *RetryHandle = dlopen("/plugins/libpublication-retry.so", RTLD_NOW | RTLD_LOCAL);
  if (!RetryHandle) {
    char Error[192];
    CopyDLError(Error, sizeof(Error));
    Fail(Error);
  }
  ReadInt RetryValue = ResolveReadInt(RetryHandle, "publication_retry_value");
  ReadInt RetryCtorCount = ResolveReadInt(RetryHandle, "publication_retry_ctor_count");
  if (!RetryValue || !RetryCtorCount || RetryValue() != 73 || RetryCtorCount() != 1 ||
      atomic_load_explicit(&ConstructorCalls[CtorSuccessfulPublication], memory_order_relaxed) != 1)
    Fail("retry DSO did not publish and initialize exactly once in the parent");

  atomic_store_explicit(&Phase, PhaseRunRetry, memory_order_release);
  WaitSemaphore(&WorkerFinished, "worker retry call");
  void *ThreadResult = (void *)(uintptr_t)UINTPTR_MAX;
  const int JoinError = pthread_join(Thread, &ThreadResult);
  if (JoinError != 0 || ThreadResult != NULL ||
      !atomic_load_explicit(&Request.RetryCallPassed, memory_order_acquire)) {
    if (Request.Error[0]) Fail(Request.Error);
    Fail("child failed to reopen, resolve, and call the second published DSO");
  }
#if WORKER_PUBLICATION_EXPECT_ABORT
  if (atomic_load_explicit(&ConstructorCalls[CtorFailedPublication], memory_order_relaxed) != 0 ||
#else
  if (atomic_load_explicit(&ConstructorCalls[CtorFailedPublication], memory_order_relaxed) != 1 ||
#endif
      atomic_load_explicit(&ConstructorCalls[CtorSuccessfulPublication], memory_order_relaxed) != 1 ||
      BaseValue() != 47 || BaseCtorCount() != 1)
    Fail("first-publication/retry left unexpected constructor or baseline state");

  if (sem_destroy(&WorkerReady) != 0 || sem_destroy(&WorkerCheckedAbort) != 0 ||
      sem_destroy(&WorkerFinished) != 0)
    Fail("semaphore cleanup failed");
  puts("WORKER_PUBLICATION_ROLLBACK_OK");
  puts("::vm-test::pass");
  for (;;) (void)sched_yield();
}
