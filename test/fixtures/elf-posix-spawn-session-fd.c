// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static const unsigned char Payload[] = {0x53, 0x00, 0x81, 0x7f, 0x19, 0xa5};

static int child(const char *Number) {
  char *End;
  errno = 0;
  long Value = strtol(Number, &End, 10);
  if (errno || !*Number || *End || Value < 0 || Value > INT_MAX) return 20;
  int FD = (int)Value;
  int Flags = fcntl(FD, F_GETFD);
  if (Flags < 0 || (Flags & FD_CLOEXEC)) return 21;
  if (getsid(0) != getpid()) return 22;
  unsigned char Bytes[sizeof(Payload)];
  size_t Done = 0;
  while (Done != sizeof(Bytes)) {
    ssize_t Result = read(FD, Bytes + Done, sizeof(Bytes) - Done);
    if (Result < 0 && errno == EINTR) continue;
    if (Result <= 0) return 23;
    Done += (size_t)Result;
  }
  if (memcmp(Bytes, Payload, sizeof(Bytes))) return 24;
  unsigned char Tail;
  ssize_t Result;
  do Result = read(FD, &Tail, 1); while (Result < 0 && errno == EINTR);
  if (Result != 0 || close(FD)) return 25;
  return 0;
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--child")) return child(argv[2]);
  if (argc > 2) return 2;
  // The optional argument is the deployed absolute path of this same static ELF.
  const char *Self = argc == 2 ? argv[1] : argv[0];
  pid_t Session = getsid(0);
  char *OriginalCWD = getcwd(NULL, 0);
  if (Session < 0 || !OriginalCWD) return 3;
  int Pipe[2];
  if (pipe2(Pipe, O_CLOEXEC)) return 4;
  ssize_t Written;
  do Written = write(Pipe[1], Payload, sizeof(Payload)); while (Written < 0 && errno == EINTR);
  if (Written != (ssize_t)sizeof(Payload) || close(Pipe[1])) return 5;
  int OriginalFlags = fcntl(Pipe[0], F_GETFD);
  if (OriginalFlags < 0 || !(OriginalFlags & FD_CLOEXEC)) return 6;
  posix_spawnattr_t Attributes;
  posix_spawn_file_actions_t Actions;
  int Error = posix_spawnattr_init(&Attributes);
  if (Error) return 8;
  Error = posix_spawn_file_actions_init(&Actions);
  if (Error) return 9;
  if (posix_spawnattr_setflags(&Attributes, POSIX_SPAWN_SETSID)) return 10;
  // Deliberately identical descriptors: glibc must clear CLOEXEC in the child
  // via F_GETFD/F_SETFD instead of relying on dup2's different-FD semantics.
  if (posix_spawn_file_actions_adddup2(&Actions, Pipe[0], Pipe[0])) return 11;
  char Number[32];
  if (snprintf(Number, sizeof(Number), "%d", Pipe[0]) <= 0) return 12;
  char *ChildArgs[] = {(char *)Self, "--child", Number, NULL};
  pid_t PID;
  Error = posix_spawn(&PID, Self, &Actions, &Attributes, ChildArgs, environ);
  if (posix_spawn_file_actions_destroy(&Actions) || posix_spawnattr_destroy(&Attributes)) return 13;
  if (Error) {
    fprintf(stderr, "posix_spawn session-fd: %s\n", strerror(Error));
    return 14;
  }
  int Status;
  pid_t Waited;
  do Waited = waitpid(PID, &Status, 0); while (Waited < 0 && errno == EINTR);
  if (Waited != PID || !WIFEXITED(Status) || WEXITSTATUS(Status) != 0) {
    fprintf(stderr, "posix_spawn session-fd child: wait=%ld status=%#x\n", (long)Waited, Waited < 0 ? 0 : Status);
    return 15;
  }
  char *CurrentCWD = getcwd(NULL, 0);
  if (!CurrentCWD || strcmp(CurrentCWD, OriginalCWD) || getsid(0) != Session) return 16;
  if (fcntl(Pipe[0], F_GETFD) != OriginalFlags) return 17;
  if (close(Pipe[0])) return 18;
  free(CurrentCWD);
  free(OriginalCWD);
  puts("POSIX_SPAWN_SESSION_FD_OK");
  return 7;
}
