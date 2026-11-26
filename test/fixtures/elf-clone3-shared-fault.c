// SPDX-License-Identifier: MIT
#include <errno.h>
#include <linux/sched.h>
#include <signal.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

_Static_assert(SYS_clone3 == 435 && SYS_exit_group == 231, "x86-64 syscall numbers");
_Static_assert(sizeof(struct clone_args) == 88, "clone3 argument layout");

long SharedClone3(const struct clone_args* Args, unsigned long Size, int (*Entry)(void));
__asm__(
  ".text\n"
  ".globl SharedClone3\n"
  ".hidden SharedClone3\n"
  ".type SharedClone3,@function\n"
  "SharedClone3:\n"
  "  mov $435,%eax\n"
  "  syscall\n"
  "  test %rax,%rax\n"
  "  jne 1f\n"
  // The child enters C on its own stack and exits its own process.
  "  call *%rdx\n"
  "  mov %eax,%edi\n"
  "  mov $231,%eax\n"
  "  syscall\n"
  "  ud2\n"
  "1: ret\n"
  ".size SharedClone3, .-SharedClone3\n");

enum { BeforeUD2 = 1, BeforeExit = 2, UnexpectedHandler = 31, OrdinaryExit = 37 };
static _Alignas(4096) unsigned char ChildStack[32768];
static volatile int ChildProgress;

static void CatchIllegalInstruction(int Signal) {
  (void)Signal;
  _exit(UnexpectedHandler);
}

static int TriggerIllegalInstruction(void) {
  ChildProgress = BeforeUD2;
  __asm__ volatile("ud2" : : : "memory");
  return 30;
}

static int FinishNormally(void) {
  ChildProgress = BeforeExit;
  return OrdinaryExit;
}

static long Launch(int (*Entry)(void)) {
  const struct clone_args Args = {
    .flags = CLONE_VM | CLONE_VFORK | CLONE_CLEAR_SIGHAND,
    .exit_signal = SIGCHLD,
    .stack = (uintptr_t)ChildStack,
    .stack_size = sizeof(ChildStack),
  };
  return SharedClone3(&Args, sizeof(Args), Entry);
}

static int Reap(long Child, int* Status) {
  *Status = -1;
  pid_t Reaped;
  do {
    Reaped = wait4((pid_t)Child, Status, 0, 0);
  } while (Reaped == -1 && errno == EINTR);
  return Reaped == Child;
}

int main(void) {
  struct sigaction Action = {.sa_handler = CatchIllegalInstruction};
  if (sigemptyset(&Action.sa_mask) != 0 || sigaction(SIGILL, &Action, 0) != 0) {
    return 1;
  }

  long Child = Launch(TriggerIllegalInstruction);
  if (Child <= 0) {
    return Child == -ENOSYS ? 77 : 2;
  }
  const int Progress = ChildProgress;
  int Status;
  if (!Reap(Child, &Status)) {
    return 3;
  }
  if (!WIFSIGNALED(Status) || WTERMSIG(Status) != SIGILL) {
    return WIFEXITED(Status) && WEXITSTATUS(Status) == UnexpectedHandler ? UnexpectedHandler : 4;
  }
  if (Progress != BeforeUD2) {
    return 5;
  }

  Child = Launch(FinishNormally);
  if (Child <= 0 || !Reap(Child, &Status) || !WIFEXITED(Status) || WEXITSTATUS(Status) != OrdinaryExit) {
    return 6;
  }
  if (ChildProgress != BeforeExit) {
    return 9;
  }

  struct sigaction Current = {0};
  if (sigaction(SIGILL, 0, &Current) != 0 || Current.sa_handler != CatchIllegalInstruction) {
    return 10;
  }

  static const char Success[] = "CLONE3_SHARED_FAULT_OK\n";
  return write(STDOUT_FILENO, Success, sizeof(Success) - 1) == sizeof(Success) - 1 ? 7 : 8;
}
