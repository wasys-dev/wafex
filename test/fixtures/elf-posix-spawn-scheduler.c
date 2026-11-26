// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

static int Spawn(const char* Path, short Flags, int Priority, int ExpectedError) {
  posix_spawnattr_t Attr;
  int Error = posix_spawnattr_init(&Attr);
  if (Error) {
    return Error;
  }
  const struct sched_param Param = {.sched_priority = Priority};
  if ((Error = posix_spawnattr_setflags(&Attr, Flags)) != 0 ||
      (Error = posix_spawnattr_setschedpolicy(&Attr, SCHED_OTHER)) != 0 ||
      (Error = posix_spawnattr_setschedparam(&Attr, &Param)) != 0) {
    posix_spawnattr_destroy(&Attr);
    return Error;
  }

  char Other[] = "other";
  char Batch[] = "batch";
  char* Args[] = {(char*)Path, (char*)"--child", Flags & POSIX_SPAWN_SETSCHEDULER ? Other : Batch, NULL};
  char* Env[] = {NULL};
  pid_t Child;
  Error = posix_spawn(&Child, Path, NULL, &Attr, Args, Env);
  posix_spawnattr_destroy(&Attr);
  if (Error) {
    return Error == ExpectedError ? 0 : Error;
  }
  int Status;
  pid_t Reaped;
  do {
    Reaped = waitpid(Child, &Status, 0);
  } while (Reaped < 0 && errno == EINTR);
  return ExpectedError == 0 && Reaped == Child && WIFEXITED(Status) && WEXITSTATUS(Status) == 0 ? 0 : EIO;
}

int main(int Argc, char** Argv) {
  if (Argc == 3 && strcmp(Argv[1], "--child") == 0) {
    struct sched_param Param;
    const int ExpectedPolicy = strcmp(Argv[2], "other") == 0 ? SCHED_OTHER : SCHED_BATCH;
    return sched_getscheduler(0) == ExpectedPolicy &&
           sched_getparam(0, &Param) == 0 && Param.sched_priority == 0 ? 0 : 20;
  }
  const struct sched_param Normal = {.sched_priority = 0};
  if (sched_setscheduler(0, SCHED_BATCH, &Normal) != 0) {
    return 1;
  }

  int Error = Spawn(Argv[0], POSIX_SPAWN_SETSCHEDULER | POSIX_SPAWN_SETSCHEDPARAM, 0, 0);
  if (Error) {
    fprintf(stderr, "posix_spawn scheduling policy returned %d\n", Error);
    return 2;
  }
  Error = Spawn(Argv[0], POSIX_SPAWN_SETSCHEDPARAM, 0, 0);
  if (Error) {
    fprintf(stderr, "posix_spawn scheduling parameter returned %d\n", Error);
    return 3;
  }
  Error = Spawn(Argv[0], POSIX_SPAWN_SETSCHEDULER | POSIX_SPAWN_SETSCHEDPARAM, 1, EINVAL);
  if (Error) {
    fprintf(stderr, "posix_spawn invalid scheduling parameter returned %d\n", Error);
    return 4;
  }
  struct sched_param Current;
  if (sched_getscheduler(0) != SCHED_BATCH || sched_getparam(0, &Current) != 0 || Current.sched_priority != 0) {
    return 5;
  }
  return puts("POSIX_SPAWN_SCHEDULER_OK") == EOF ? 6 : 7;
}
