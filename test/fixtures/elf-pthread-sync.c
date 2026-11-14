// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -std=c11 -O2 -static-pie -pthread -Wl,--build-id=none test/fixtures/elf-pthread-sync.c -o /tmp/elf-pthread-sync
//   /tmp/elf-pthread-sync
// A successful FEX run prints PTHREAD_SYNC_OK and exits with status 7.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static pthread_mutex_t Mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t Condition = PTHREAD_COND_INITIALIZER;
static _Thread_local int ThreadLocalValue = 0x13579;
static int Stage;
static int SharedValue;
static pid_t ParentTID;
static pid_t ChildTID;

static void* Worker(void* Argument) {
  const int Expected = (int)(uintptr_t)Argument;
  if (ThreadLocalValue != 0x13579) {
    return (void*)(uintptr_t)1;
  }
  ThreadLocalValue = 0x2468a;

  if (pthread_mutex_lock(&Mutex) != 0) {
    return (void*)(uintptr_t)2;
  }
  ChildTID = (pid_t)syscall(SYS_gettid);
  while (Stage == 0) {
    const int Result = pthread_cond_wait(&Condition, &Mutex);
    if (Result != 0) {
      Stage = -Result;
      pthread_cond_broadcast(&Condition);
      pthread_mutex_unlock(&Mutex);
      return (void*)(uintptr_t)3;
    }
  }

  if (Stage != 1 || SharedValue != Expected || ChildTID <= 0 || ChildTID == ParentTID) {
    Stage = -1;
  } else {
    SharedValue += 0x1234;
    Stage = 2;
  }
  pthread_cond_broadcast(&Condition);
  pthread_mutex_unlock(&Mutex);

  if (ThreadLocalValue != 0x2468a) {
    return (void*)(uintptr_t)4;
  }
  return (void*)(uintptr_t)0x5a17;
}

int main(void) {
  ThreadLocalValue = 0xabcde;
  ParentTID = (pid_t)syscall(SYS_gettid);

  pthread_t Thread;
  const int CreateResult = pthread_create(&Thread, NULL, Worker, (void*)(uintptr_t)0x4321);
  if (CreateResult != 0) {
    fprintf(stderr, "pthread_create failed: %d\n", CreateResult);
    return 1;
  }

  if (pthread_mutex_lock(&Mutex) != 0) {
    return 2;
  }
  SharedValue = 0x4321;
  Stage = 1;
  pthread_cond_broadcast(&Condition);
  while (Stage == 1) {
    const int Result = pthread_cond_wait(&Condition, &Mutex);
    if (Result != 0) {
      pthread_mutex_unlock(&Mutex);
      return 3;
    }
  }
  const int FinalValue = SharedValue;
  const int FinalStage = Stage;
  pthread_mutex_unlock(&Mutex);

  if (FinalStage != 2 || FinalValue != 0x4321 + 0x1234 || ChildTID <= 0 || ChildTID == ParentTID || ThreadLocalValue != 0xabcde) {
    return 4;
  }

  void* ReturnValue = NULL;
  const int JoinResult = pthread_join(Thread, &ReturnValue);
  if (JoinResult != 0 || ReturnValue != (void*)(uintptr_t)0x5a17) {
    fprintf(stderr, "pthread_join failed: result=%d value=%p\n", JoinResult, ReturnValue);
    return 5;
  }

  if (pthread_cond_destroy(&Condition) != 0 || pthread_mutex_destroy(&Mutex) != 0) {
    return 6;
  }

  static const char Success[] = "PTHREAD_SYNC_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != (ssize_t)(sizeof(Success) - 1)) {
    return 8;
  }
  return 7;
}
