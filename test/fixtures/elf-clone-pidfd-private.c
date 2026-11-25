// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/sched.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
  FD_SENTINEL = -71,
  TID_SENTINEL = -72,
  CLONE3_STATUS = 41,
  LEGACY_STATUS = 42,
};

static volatile int child_pidfd = FD_SENTINEL;
static volatile int parent_tid = TID_SENTINEL;

static int wait_by_pidfd(int pidfd, pid_t child, int exit_status) {
  if (pidfd < 0 || fcntl(pidfd, F_GETFD) != FD_CLOEXEC) {
    fprintf(stderr, "invalid pidfd or missing FD_CLOEXEC: %d\n", pidfd);
    return 0;
  }
  struct pollfd pfd = {.fd = pidfd, .events = POLLIN};
  if (poll(&pfd, 1, 5000) != 1 || !(pfd.revents & POLLIN)) {
    fprintf(stderr, "pidfd poll did not report exit, revents=%#x\n", pfd.revents);
    return 0;
  }
  siginfo_t info = {0};
  if (waitid(P_PIDFD, (id_t)pidfd, &info, WEXITED) != 0) {
    perror("waitid(P_PIDFD)");
    return 0;
  }
  if (info.si_pid != child || info.si_code != CLD_EXITED || info.si_status != exit_status) {
    fprintf(stderr, "pidfd wait pid=%d code=%d status=%d\n", info.si_pid, info.si_code, info.si_status);
    return 0;
  }
  return close(pidfd) == 0;
}

static int check_clone3(void) {
  const struct clone_args args = {
      .flags = CLONE_PIDFD | CLONE_PARENT_SETTID,
      .pidfd = (uintptr_t)&child_pidfd,
      .parent_tid = (uintptr_t)&parent_tid,
      .exit_signal = SIGCHLD,
  };
  long result = syscall(SYS_clone3, &args, sizeof(args));
  if (result < 0) {
    perror("clone3(CLONE_PIDFD | CLONE_PARENT_SETTID)");
    return 0;
  }
  if (result == 0) {
    _exit(child_pidfd == FD_SENTINEL && parent_tid == TID_SENTINEL ? CLONE3_STATUS : 90);
  }
  if (parent_tid != (pid_t)result) {
    fprintf(stderr, "clone3 parent_tid=%d, PID=%ld\n", parent_tid, result);
    return 0;
  }
  return wait_by_pidfd(child_pidfd, (pid_t)result, CLONE3_STATUS);
}

static int legacy_child(void *arg) {
  (void)arg;
  return child_pidfd == FD_SENTINEL ? LEGACY_STATUS : 91;
}

static int check_legacy(void) {
  const size_t size = 65536;
  char *stack = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED) {
    perror("mmap legacy child stack");
    return 0;
  }
  child_pidfd = FD_SENTINEL;
  errno = 0;
  int bad_result = clone(legacy_child, stack + size, CLONE_PIDFD | CLONE_PARENT_SETTID | SIGCHLD, NULL, &child_pidfd);
  if (bad_result != -1 || errno != EINVAL || child_pidfd != FD_SENTINEL) {
    fprintf(stderr, "legacy clone accepted incompatible output flags: ret=%d errno=%d\n", bad_result, errno);
    return 0;
  }
  int child = clone(legacy_child, stack + size, CLONE_PIDFD | SIGCHLD, NULL, &child_pidfd);
  if (child < 0) {
    perror("legacy clone(CLONE_PIDFD)");
    return 0;
  }
  return wait_by_pidfd(child_pidfd, child, LEGACY_STATUS) && munmap(stack, size) == 0;
}

static int clone3_error(const struct clone_args *args, int expected) {
  errno = 0;
  long child = syscall(SYS_clone3, args, sizeof(*args));
  if (child == 0) {
    _exit(92);
  }
  if (child != -1 || errno != expected) {
    fprintf(stderr, "clone3 pidfd=%#llx flags=%#llx: ret=%ld errno=%d expected=%d\n",
            (unsigned long long)args->pidfd, (unsigned long long)args->flags, child, errno, expected);
    return 0;
  }
  return 1;
}

static int check_invalid(void) {
  struct clone_args args = {.flags = CLONE_PIDFD, .exit_signal = SIGCHLD};
  if (!clone3_error(&args, EFAULT)) {
    return 0;
  }
  args.pidfd = (uintptr_t)&child_pidfd;
  args.parent_tid = args.pidfd;
  args.flags |= CLONE_PARENT_SETTID;
  if (!clone3_error(&args, EINVAL)) {
    return 0;
  }

  errno = 0;
  if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD) {
    fprintf(stderr, "failed clone unexpectedly left a child\n");
    return 0;
  }
  return 1;
}

int main(void) {
  if (!check_clone3() || !check_legacy() || !check_invalid()) {
    return 1;
  }
  puts("X86_CLONE_PIDFD_PRIVATE_OK");
  return 0;
}
