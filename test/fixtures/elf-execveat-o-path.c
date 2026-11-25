// SPDX-License-Identifier: MIT
// cc -O2 -static-pie -Wl,-z,norelro,--build-id=none elf-execveat-o-path.c -o elf-execveat-o-path
// Pass the path to this ELF as an argument. Add "high-fd" to use fd >= 128,
// "closed-stdin" for the fd 0 case, or "unlinked" with a disposable target.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <unistd.h>

static int check_closed(int descriptor, const char *identity) {
  const int flags = fcntl(descriptor, F_GETFD);
  const int flag_error = flags == -1 ? errno : 0;
  if (flags == -1 && flag_error == EBADF)
    return 1;

  const int status = fcntl(descriptor, F_GETFL);
  const int status_error = status == -1 ? errno : 0;
  struct stat info = {0};
  const int stat_error = fstat(descriptor, &info) == -1 ? errno : 0;
  char proc_path[64];
  snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", descriptor);
  char target[PATH_MAX + 1];
  const ssize_t length = readlink(proc_path, target, PATH_MAX);
  const int link_error = length < 0 ? errno : 0;
  target[length < 0 ? 0 : length] = '\0';
  fprintf(stderr,
          "unexpected fd %d: original=%s flags=%d errno=%d status=%#x errno=%d "
          "current=%ju:%ju mode=%#o stat_errno=%d readlink_errno=%d target=%s\n",
          descriptor, identity, flags, flag_error, (unsigned)status, status_error,
          (uintmax_t)info.st_dev, (uintmax_t)info.st_ino, (unsigned)info.st_mode, stat_error, link_error, target);
  return 0;
}

static int check_leaf(int argc, char **argv) {
  if (argc != 6 || strcmp(argv[2], "retained-argument") != 0)
    return 2;
  const char *name = (const char *)getauxval(AT_EXECFN);
  const int original = atoi(argv[1]);
  char expected[64];
  snprintf(expected, sizeof(expected), "/dev/fd/%d", original);
  if (name == NULL || strcmp(name, expected) != 0)
    return 3;
  if (!check_closed(original, argv[5]))
    return 4;
  if (strcmp(argv[3], "closed-stdin") == 0 && !check_closed(STDIN_FILENO, "closed before exec"))
    return 5;
  const char *value = getenv("X86_OPATH_TEST");
  if (value == NULL || strcmp(value, "original-environment") != 0)
    return 6;
  char executable[PATH_MAX];
  const ssize_t length = readlink("/proc/self/exe", executable, sizeof(executable));
  if (length < 0 || (size_t)length != strlen(argv[4]) || memcmp(executable, argv[4], (size_t)length) != 0)
    return 11;
  puts("X86_OPATH_EMPTY_EXEC_OK");
  return 0;
}

int main(int argc, char **argv) {
  static char child_name[] = "fd-opened";
  static char child_argument[] = "retained-argument";
  static char child_environment[] = "X86_OPATH_TEST=original-environment";
  static char standard[] = "standard";
  static char closed_stdin_mode[] = "closed-stdin";
  if (strcmp(argv[0], child_name) == 0)
    return check_leaf(argc, argv);
  if (argc < 2)
    return 7;
  int closed_stdin = 0, unlinked = 0, high_fd = 0;
  for (int index = 2; index < argc; ++index) {
    if (strcmp(argv[index], closed_stdin_mode) == 0)
      closed_stdin = 1;
    else if (strcmp(argv[index], "unlinked") == 0)
      unlinked = 1;
    else if (strcmp(argv[index], "high-fd") == 0)
      high_fd = 1;
    else
      return 7;
  }

  int fd = open(argv[1], O_PATH | O_CLOEXEC);
  if (fd < 0)
    return 8;
  if (high_fd) {
    const int duplicate = fcntl(fd, F_DUPFD_CLOEXEC, 128);
    if (duplicate < 0) {
      perror("F_DUPFD_CLOEXEC");
      return 13;
    }
    close(fd);
    fd = duplicate;
  }
  struct stat info;
  const int descriptor_flags = fcntl(fd, F_GETFD);
  const int status_flags = fcntl(fd, F_GETFL);
  if (descriptor_flags < 0 || !(descriptor_flags & FD_CLOEXEC) ||
      status_flags < 0 || !(status_flags & O_PATH) || fstat(fd, &info) != 0)
    return 14;
  char executable[PATH_MAX + sizeof(" (deleted)")];
  if (realpath(argv[1], executable) == NULL)
    return 12;
  if (closed_stdin && fd != STDIN_FILENO)
    close(STDIN_FILENO);
  if (unlinked) {
    if (unlink(argv[1]) != 0)
      return 10;
    strcat(executable, " (deleted)");
  }
  char descriptor[32];
  char identity[64];
  snprintf(descriptor, sizeof(descriptor), "%d", fd);
  snprintf(identity, sizeof(identity), "%ju:%ju", (uintmax_t)info.st_dev, (uintmax_t)info.st_ino);
  char *const arguments[] = {child_name, descriptor, child_argument, closed_stdin ? closed_stdin_mode : standard,
                            executable, identity, NULL};
  char *const environment[] = {child_environment, NULL};
  execveat(fd, "", arguments, environment, AT_EMPTY_PATH);
  perror("O_PATH execveat");
  return 9;
}
