// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char ChildMode[] = "--verify-spawn-cwd";

static bool MatchesCWD(const char* Expected) {
  char Path[PATH_MAX];
  if (!getcwd(Path, sizeof(Path))) {
    perror("getcwd");
    return false;
  }
  if (strcmp(Path, Expected) != 0) {
    fprintf(stderr, "getcwd returned %s, expected %s\n", Path, Expected);
    return false;
  }
  return true;
}

static bool CheckSpawn(char* Executable, char* Directory, int DirectoryFD, int ExpectedError) {
  posix_spawn_file_actions_t Actions;
  int Error = posix_spawn_file_actions_init(&Actions);
  if (Error != 0) {
    fprintf(stderr, "posix_spawn_file_actions_init returned %d\n", Error);
    return false;
  }
  Error = DirectoryFD < 0 ? posix_spawn_file_actions_addchdir_np(&Actions, Directory)
                          : posix_spawn_file_actions_addfchdir_np(&Actions, DirectoryFD);
  if (Error != 0) {
    fprintf(stderr, "adding spawn cwd action for %s returned %d\n", Directory, Error);
    posix_spawn_file_actions_destroy(&Actions);
    return false;
  }

  char* Arguments[] = {Executable, ChildMode, Directory, NULL};
  char* Environment[] = {NULL};
  pid_t Child;
  Error = posix_spawn(&Child, Executable, &Actions, NULL, Arguments, Environment);
  posix_spawn_file_actions_destroy(&Actions);

  int Status = -1;
  if (Error == 0) {
    pid_t Reaped;
    do {
      Reaped = waitpid(Child, &Status, 0);
    } while (Reaped == -1 && errno == EINTR);
    if (Reaped != Child || !WIFEXITED(Status) || WEXITSTATUS(Status) != 0) {
      fprintf(stderr, "spawn cwd child for %s failed, wait status %#x\n", Directory, (unsigned)Status);
      return false;
    }
  }
  if (Error != ExpectedError) {
    fprintf(stderr, "posix_spawn cwd action for %s returned %d, expected %d\n", Directory, Error, ExpectedError);
    return false;
  }
  return true;
}

int main(int ArgCount, char** Args) {
  if (ArgCount == 3 && strcmp(Args[1], ChildMode) == 0) {
    return MatchesCWD(Args[2]) ? 0 : 20;
  }

  char Self[PATH_MAX], Original[PATH_MAX];
  if (!realpath(Args[0], Self) || !getcwd(Original, sizeof(Original))) {
    perror("resolve fixture path and cwd");
    return 1;
  }

  char Workspace[] = "/tmp/fex-posix-spawn-cwd.XXXXXX";
  if (!mkdtemp(Workspace)) {
    perror("mkdtemp");
    return 2;
  }
  char ByName[sizeof(Workspace) + sizeof("/by-name") - 1];
  char ByFD[sizeof(Workspace) + sizeof("/by-fd") - 1];
  char Missing[sizeof(Workspace) + sizeof("/missing") - 1];
  char Link[sizeof(Workspace) + sizeof("/by-name/child") - 1];
  snprintf(ByName, sizeof(ByName), "%s/by-name", Workspace);
  snprintf(ByFD, sizeof(ByFD), "%s/by-fd", Workspace);
  snprintf(Missing, sizeof(Missing), "%s/missing", Workspace);
  snprintf(Link, sizeof(Link), "%s/by-name/child", Workspace);

  int Result = 3;
  if (mkdir(ByName, 0700) != 0 || mkdir(ByFD, 0700) != 0 || symlink(Self, Link) != 0) {
    perror("prepare spawn directories and executable link");
    goto Cleanup;
  }

  char ExpectedByName[PATH_MAX], ExpectedByFD[PATH_MAX];
  if (!realpath(ByName, ExpectedByName) || !realpath(ByFD, ExpectedByFD)) {
    perror("resolve spawn directories");
    goto Cleanup;
  }
  // This symlink exists in the selected directory. Spawn must apply the cwd
  // action before resolving the relative executable.
  char RelativeExecutable[] = "./child";
  Result = 4;
  if (!CheckSpawn(RelativeExecutable, ExpectedByName, -1, 0) || !MatchesCWD(Original)) {
    goto Cleanup;
  }

  Result = 5;
  const int FD = open(ByFD, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (FD < 0) {
    perror("open spawn directory");
    goto Cleanup;
  }
  const bool PassedFD = CheckSpawn(Self, ExpectedByFD, FD, 0);
  close(FD);
  if (!PassedFD || !MatchesCWD(Original)) {
    goto Cleanup;
  }

  Result = CheckSpawn(Self, Missing, -1, ENOENT) && MatchesCWD(Original) ? 0 : 6;

Cleanup:
  unlink(Link);
  rmdir(ByName);
  rmdir(ByFD);
  rmdir(Workspace);
  if (Result != 0) {
    return Result;
  }
  static const char Success[] = "POSIX_SPAWN_CWD_OK\n";
  return write(STDOUT_FILENO, Success, sizeof(Success) - 1) == sizeof(Success) - 1 ? 7 : 8;
}
