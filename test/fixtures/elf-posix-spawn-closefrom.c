// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { Kept = 90, Cutoff = 100, AboveCutoff = 110 };
static char ChildMode[] = "--verify-spawn-closefrom";

static int ReadByte(int FD, char Expected) {
  char Byte;
  return read(FD, &Byte, 1) == 1 && Byte == Expected;
}

static int CheckChild(void) {
  if (fcntl(Kept, F_GETFD) != 0 || !ReadByte(Kept, 'C')) {
    return 21;
  }
  if (fcntl(Cutoff, F_GETFD) != -1 || errno != EBADF) {
    return 22;
  }
  if (fcntl(AboveCutoff, F_GETFD) != -1 || errno != EBADF) {
    return 23;
  }
  return 0;
}

int main(int ArgCount, char** Args) {
  if (ArgCount == 2 && strcmp(Args[1], ChildMode) == 0) {
    return CheckChild();
  }

  char Self[PATH_MAX];
  if (!realpath(Args[0], Self)) {
    perror("resolve closefrom fixture path");
    return 1;
  }

  int Pipe[2];
  if (pipe2(Pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
    perror("pipe2");
    return 2;
  }
  if (Pipe[0] >= Kept || Pipe[1] >= Kept) {
    fprintf(stderr, "original pipe fds overlap the closefrom test range\n");
    return 2;
  }
  const int FDs[] = {Kept, Cutoff, AboveCutoff};
  for (unsigned Index = 0; Index < sizeof(FDs) / sizeof(FDs[0]); ++Index) {
    if (dup2(Pipe[0], FDs[Index]) != FDs[Index] || fcntl(FDs[Index], F_GETFD) != 0) {
      fprintf(stderr, "could not create inheritable fd %d\n", FDs[Index]);
      return 3;
    }
  }
  close(Pipe[0]);
  if (write(Pipe[1], "C", 1) != 1) {
    perror("seed child pipe");
    return 4;
  }

  posix_spawn_file_actions_t Actions;
  int Error = posix_spawn_file_actions_init(&Actions);
  if (Error != 0) {
    fprintf(stderr, "posix_spawn_file_actions_init returned %d\n", Error);
    return 5;
  }
  Error = posix_spawn_file_actions_addclosefrom_np(&Actions, Cutoff);
  if (Error != 0) {
    fprintf(stderr, "posix_spawn_file_actions_addclosefrom_np returned %d\n", Error);
    posix_spawn_file_actions_destroy(&Actions);
    return 6;
  }
  char* Arguments[] = {Self, ChildMode, NULL};
  char* Environment[] = {NULL};
  pid_t Child;
  Error = posix_spawn(&Child, Self, &Actions, NULL, Arguments, Environment);
  posix_spawn_file_actions_destroy(&Actions);
  if (Error != 0) {
    fprintf(stderr, "posix_spawn returned %d\n", Error);
    return 9;
  }

  int Status = -1;
  pid_t Reaped;
  do {
    Reaped = waitpid(Child, &Status, 0);
  } while (Reaped == -1 && errno == EINTR);
  if (Reaped != Child || !WIFEXITED(Status) || WEXITSTATUS(Status) != 0) {
    fprintf(stderr, "closefrom child failed, wait status %#x\n", (unsigned)Status);
    return Reaped == Child && WIFEXITED(Status) ? WEXITSTATUS(Status) : 10;
  }

  const char ParentBytes[] = "PQR";
  if (write(Pipe[1], ParentBytes, sizeof(ParentBytes) - 1) != sizeof(ParentBytes) - 1) {
    perror("seed parent pipe");
    return 11;
  }
  for (unsigned Index = 0; Index < sizeof(FDs) / sizeof(FDs[0]); ++Index) {
    if (fcntl(FDs[Index], F_GETFD) != 0 || !ReadByte(FDs[Index], ParentBytes[Index])) {
      fprintf(stderr, "parent fd %d did not retain its original pipe\n", FDs[Index]);
      return 12;
    }
    close(FDs[Index]);
  }
  close(Pipe[1]);

  static const char Success[] = "POSIX_SPAWN_CLOSEFROM_OK\n";
  return write(STDOUT_FILENO, Success, sizeof(Success) - 1) == sizeof(Success) - 1 ? 7 : 8;
}
