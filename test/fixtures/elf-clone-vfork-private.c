// SPDX-License-Identifier: MIT
// cc -O2 -static-pie -Wl,-z,norelro,--build-id=none elf-clone-vfork-private.c -o elf-clone-vfork-private
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile unsigned private_data = 11;

struct launch {
  uintptr_t bottom;
  uintptr_t top;
  pid_t parent;
  const char *path;
  volatile unsigned data;
};

static int worker(void *argument) {
  struct launch *launch = argument;
  volatile unsigned on_child_stack = 1;
  const uintptr_t local = (uintptr_t)&on_child_stack;
  sigset_t mask;
  if (local < launch->bottom || local >= launch->top || getppid() != launch->parent ||
      gettid() != getpid() || private_data != 11 || launch->data != 23 ||
      sigprocmask(SIG_SETMASK, NULL, &mask) != 0 || sigismember(&mask, SIGUSR1) != 1 ||
      sigismember(&mask, SIGUSR2) != 0)
    return 2;

  private_data = 37;
  launch->data = 49;
  // An inherited-descriptor notification would release the parent here.
  if (syscall(SYS_close_range, 0U, ~0U, 0U) != 0)
    return 3;
  const struct timespec pause = {.tv_nsec = 250000000};
  if (nanosleep(&pause, NULL) != 0)
    return 4;
  const int fd = open(launch->path, O_WRONLY);
  if (fd < 0 || write(fd, "X", 1) != 1 || close(fd) != 0)
    return 5;
  return 73;
}

int main(void) {
  const size_t size = 64 * 1024;
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED)
    return 10;
  char path[] = "/tmp/clone-vfork-private.XXXXXX";
  const int marker = mkstemp(path);
  if (marker < 0 || close(marker) != 0)
    return 11;

  sigset_t mask, previous;
  sigemptyset(&mask);
  sigaddset(&mask, SIGUSR1);
  if (sigprocmask(SIG_SETMASK, &mask, &previous) != 0)
    return 12;

  struct launch launch = {(uintptr_t)stack, (uintptr_t)stack + size, getpid(), path, 23};
  const pid_t child = clone(worker, (void *)launch.top, CLONE_VFORK | SIGCHLD, &launch);
  if (child < 0) {
    perror("clone(CLONE_VFORK)");
    unlink(path);
    return 13;
  }

  char value = 0;
  const int fd = open(path, O_RDONLY);
  const int published = fd >= 0 && read(fd, &value, 1) == 1 && value == 'X';
  if (fd >= 0)
    close(fd);
  int status = 0;
  const pid_t waited = waitpid(child, &status, 0);
  unlink(path);
  if (!published || waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 73) {
    fprintf(stderr, "clone vfork marker %d, child status %d\n", published, status);
    return 14;
  }
  if (private_data != 11 || launch.data != 23 ||
      sigprocmask(SIG_SETMASK, &previous, &mask) != 0 || sigismember(&mask, SIGUSR1) != 1 ||
      sigismember(&mask, SIGUSR2) != 0 || munmap(stack, size) != 0)
    return 15;

  puts("X86_CLONE_VFORK_PRIVATE_WAIT_OK");
  return 0;
}
