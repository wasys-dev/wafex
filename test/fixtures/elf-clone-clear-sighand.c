// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <linux/sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define X86_SA_RESTORER 0x04000000UL
#define SIGNAL_BIT(signum) (UINT64_C(1) << ((signum) - 1))

struct x86_sigaction {
  uintptr_t handler;
  uint64_t flags;
  uintptr_t restorer;
  uint64_t mask;
};

static void caught(int signum) {
  (void)signum;
  _exit(91);
}

static void restorer(void) {
  _exit(92);
}

static int actions_equal(const struct x86_sigaction *actual, const struct x86_sigaction *expected) {
  return actual->handler == expected->handler && actual->flags == expected->flags &&
         actual->restorer == expected->restorer && actual->mask == expected->mask;
}

static int check_action(int signum, const struct x86_sigaction *expected) {
  struct x86_sigaction actual = {0};
  if (syscall(SYS_rt_sigaction, signum, NULL, &actual, sizeof(actual.mask)) != 0) {
    perror("query rt_sigaction");
    return 0;
  }
  if (!actions_equal(&actual, expected)) {
    fprintf(stderr, "signal %d: handler=%#lx flags=%#lx restorer=%#lx mask=%#lx\n",
            signum, actual.handler, actual.flags, actual.restorer, actual.mask);
    return 0;
  }
  return 1;
}

static int check_mask(uint64_t expected) {
  uint64_t actual = 0;
  if (syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &actual, sizeof(actual)) != 0) {
    perror("query rt_sigprocmask");
    return 0;
  }
  if (actual != expected) {
    fprintf(stderr, "blocked mask=%#lx, expected=%#lx\n", actual, expected);
    return 0;
  }
  return 1;
}

static int wait_for_child(pid_t child, int expected_signal) {
  int status;
  pid_t result;
  do {
    result = waitpid(child, &status, 0);
  } while (result < 0 && errno == EINTR);
  if (result != child) {
    perror("waitpid");
    return 0;
  }
  if (expected_signal ? !WIFSIGNALED(status) || WTERMSIG(status) != expected_signal
                      : !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    fprintf(stderr, "child status=%#x\n", status);
    return 0;
  }
  return 1;
}

static int check_child(uint64_t flags, const struct x86_sigaction *caught_action,
                       const struct x86_sigaction *ignored_action, uint64_t blocked) {
  const int clear = (flags & CLONE_CLEAR_SIGHAND) != 0;
  const int expected_signal = clear && !(flags & CLONE_VFORK) ? SIGUSR1 : 0;
  struct clone_args args = {.flags = flags, .exit_signal = SIGCHLD};
  long child = syscall(SYS_clone3, &args, sizeof(args));
  if (child == -1) {
    perror("clone3");
    return 0;
  }
  if (child == 0) {
    if (!check_action(SIGUSR1, caught_action) || !check_action(SIGUSR2, ignored_action) ||
        !check_mask(blocked))
      _exit(10);
    if (clear && kill(getpid(), SIGUSR2) != 0)
      _exit(11);
    if (expected_signal) {
      const uint64_t unblocked = SIGNAL_BIT(SIGUSR1);
      if (syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &unblocked, NULL, sizeof(unblocked)) != 0 ||
          kill(getpid(), SIGUSR1) != 0)
        _exit(12);
      _exit(13);
    }
    _exit(0);
  }
  return wait_for_child((pid_t)child, expected_signal);
}

int main(void) {
  const struct x86_sigaction caught_action = {
      .handler = (uintptr_t)caught,
      .flags = SA_RESTART | X86_SA_RESTORER,
      .restorer = (uintptr_t)restorer,
      .mask = SIGNAL_BIT(SIGTERM),
  };
  const struct x86_sigaction ignored_action = {
      .handler = (uintptr_t)SIG_IGN,
      .flags = SA_NODEFER | X86_SA_RESTORER,
      .restorer = (uintptr_t)restorer,
      .mask = SIGNAL_BIT(SIGHUP),
  };
  const struct x86_sigaction cleared_caught = {.handler = (uintptr_t)SIG_DFL};
  const struct x86_sigaction cleared_ignored = {.handler = (uintptr_t)SIG_IGN};
  const uint64_t blocked = SIGNAL_BIT(SIGUSR1) | SIGNAL_BIT(SIGTERM);
  if (syscall(SYS_rt_sigaction, SIGUSR1, &caught_action, NULL, sizeof(caught_action.mask)) != 0 ||
      syscall(SYS_rt_sigaction, SIGUSR2, &ignored_action, NULL, sizeof(ignored_action.mask)) != 0 ||
      syscall(SYS_rt_sigprocmask, SIG_SETMASK, &blocked, NULL, sizeof(blocked)) != 0) {
    perror("setup signal state");
    return 1;
  }
  if (!check_action(SIGUSR1, &caught_action) || !check_action(SIGUSR2, &ignored_action) ||
      !check_mask(blocked)) {
    return 2;
  }
  if (!check_child(0, &caught_action, &ignored_action, blocked)) {
    fprintf(stderr, "plain clone3 inheritance failed\n");
    return 3;
  }
  if (!check_child(CLONE_CLEAR_SIGHAND, &cleared_caught, &cleared_ignored, blocked)) {
    fprintf(stderr, "CLONE_CLEAR_SIGHAND child reset failed\n");
    return 4;
  }
  if (!check_child(CLONE_CLEAR_SIGHAND | CLONE_VFORK, &cleared_caught, &cleared_ignored, blocked)) {
    fprintf(stderr, "private CLONE_CLEAR_SIGHAND | CLONE_VFORK child reset failed\n");
    return 5;
  }
  if (!check_action(SIGUSR1, &caught_action) || !check_action(SIGUSR2, &ignored_action) ||
      !check_mask(blocked)) {
    fprintf(stderr, "parent signal state changed\n");
    return 6;
  }

  const struct clone_args invalid = {
      .flags = CLONE_CLEAR_SIGHAND | CLONE_SIGHAND | CLONE_VM,
      .exit_signal = SIGCHLD,
  };
  errno = 0;
  if (syscall(SYS_clone3, &invalid, sizeof(invalid)) != -1 || errno != EINVAL) {
    fprintf(stderr, "CLONE_CLEAR_SIGHAND | CLONE_SIGHAND: expected EINVAL\n");
    return 7;
  }
  puts("X86_CLONE3_CLEAR_SIGHAND_PRIVATE_OK");
  return 0;
}
