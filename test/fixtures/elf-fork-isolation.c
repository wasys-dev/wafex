// SPDX-License-Identifier: MIT
// Native reference:
// cc -O2 -static-pie -Wl,--build-id=none elf-fork-isolation.c -o elf-fork-isolation
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile unsigned parent_data = 0x1234;
static _Thread_local volatile unsigned parent_tls = 0x5678;

static int descended(pid_t parent) {
  if (gettid() != getpid() || getppid() != parent || parent_data != 0x1234 || parent_tls != 0x5678)
    return 11;
  parent_data = 0xdead;
  parent_tls = 0xbeef;

  pid_t self = getpid();
  pid_t nested = fork();
  if (nested < 0)
    return 12;
  if (nested == 0)
    _exit(gettid() == getpid() && getppid() == self && parent_data == 0xdead && parent_tls == 0xbeef ? 19 : 13);

  int status = 0;
  if (waitpid(nested, &status, 0) != nested || !WIFEXITED(status) || WEXITSTATUS(status) != 19)
    return 14;
  return 23;
}

int main(void) {
  pid_t self = getpid();
  for (int run = 0; run < 2; ++run) {
    pid_t child = fork();
    if (child < 0) {
      dprintf(STDERR_FILENO, "main fork failed: errno=%d\n", errno);
      return 2;
    }
    if (child == 0)
      _exit(descended(self));

    int status = 0;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 23) {
      dprintf(STDERR_FILENO, "child status differs: status=%d\n", status);
      return 3;
    }
    if (parent_data != 0x1234 || parent_tls != 0x5678)
      return 4;
  }
  puts("X86_FORK_NESTED_PRIVATE_DATA_OK");
  return 0;
}
