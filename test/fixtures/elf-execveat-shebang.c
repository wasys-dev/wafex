// SPDX-License-Identifier: MIT
// cc -O2 -static-pie -Wl,-z,norelro,--build-id=none elf-execveat-shebang.c -o elf-execveat-shebang
// Pass a directory containing executable "run". Its shebang interpreter
// should print the first script argument.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv) {
  if (argc != 2)
    return 1;
  const int fd = open(argv[1], O_PATH | O_DIRECTORY | O_CLOEXEC);
  if (fd == -1) {
    perror("open directory");
    return 2;
  }
  char *const arguments[] = {"execveat-shebang", "X86_EXECVEAT_DIRFD_SHEBANG_OK", NULL};
  char *const environment[] = {NULL};
  syscall(SYS_execveat, fd, "run", arguments, environment, 0);
  if (errno != ENOENT) {
    perror("execveat with close-on-exec directory");
    close(fd);
    return 3;
  }
  if (fcntl(fd, F_SETFD, 0) != 0) {
    perror("clear close-on-exec");
    close(fd);
    return 4;
  }
  syscall(SYS_execveat, fd, "run", arguments, environment, 0);
  perror("execveat with inherited directory");
  close(fd);
  return 5;
}
