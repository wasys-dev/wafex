// SPDX-License-Identifier: MIT
#include <errno.h>
#include <linux/sched.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>

_Static_assert(SYS_clone3 == 435 && SYS_exit_group == 231, "x86-64 syscall numbers");
_Static_assert(sizeof(struct clone_args) == 88, "clone3 argument layout");

long SharedClone3(const struct clone_args* Args, unsigned long Size, int (*Entry)(const char*), const char* Path);
__asm__(
  ".text\n"
  ".globl SharedClone3\n"
  ".hidden SharedClone3\n"
  ".type SharedClone3,@function\n"
  "SharedClone3:\n"
  "  mov %rcx,%r8\n"
  "  mov $435,%eax\n"
  "  syscall\n"
  "  test %rax,%rax\n"
  "  jne 1f\n"
  // The child calls its C entry on the newly supplied aligned stack.
  "  mov %r8,%rdi\n"
  "  call *%rdx\n"
  "  mov %eax,%edi\n"
  "  mov $231,%eax\n"
  "  syscall\n"
  "  ud2\n"
  "1: ret\n"
  ".size SharedClone3, .-SharedClone3\n");

struct KernelSigaction {
  uintptr_t Handler;
  uintptr_t Flags;
  uintptr_t Restorer;
  uint64_t Mask;
};
_Static_assert(sizeof(struct KernelSigaction) == 32, "x86-64 rt_sigaction layout");

enum { VerifiedReplacement = 37, ExecEntered = 41, ExecReturned = 42 };
static const char ReplacedArgument[] = "--clone3-sigaction-replaced";
static _Alignas(4096) unsigned char ChildStack[32768];
static volatile int ChildCheckpoint;

static long RawSyscall(long Number, uintptr_t Arg1, uintptr_t Arg2, uintptr_t Arg3, uintptr_t Arg4) {
  register uintptr_t R10 __asm__("r10") = Arg4;
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(Arg1), "S"(Arg2), "d"(Arg3), "r"(R10) : "rcx", "r11", "cc", "memory");
  return Result;
}

static void HandleUSR1(int Signal) {
  (void)Signal;
}

static int CheckHandler(int Signal, uintptr_t Expected) {
  struct KernelSigaction Action = {.Handler = UINTPTR_MAX};
  return RawSyscall(SYS_rt_sigaction, Signal, 0, (uintptr_t)&Action, sizeof(Action.Mask)) == 0 && Action.Handler == Expected;
}

static long SetHandler(int Signal, uintptr_t Handler) {
  const struct KernelSigaction Action = {.Handler = Handler};
  return RawSyscall(SYS_rt_sigaction, Signal, (uintptr_t)&Action, 0, sizeof(Action.Mask));
}

static int ReplaceImage(const char* Path) {
  if (!CheckHandler(SIGUSR1, (uintptr_t)SIG_DFL)) {
    return 11;
  }
  if (!CheckHandler(SIGUSR2, (uintptr_t)SIG_IGN)) {
    return 12;
  }
  // The kernel strips SA_UNSUPPORTED and preserves supported flag bits.
  const struct KernelSigaction Ignore = {.Handler = (uintptr_t)SIG_IGN, .Flags = SA_RESTART | 0x400};
  if (RawSyscall(SYS_rt_sigaction, SIGUSR1, (uintptr_t)&Ignore, 0, sizeof(Ignore.Mask)) != 0) {
    return 13;
  }
  if (SetHandler(SIGUSR2, (uintptr_t)SIG_DFL) != 0) {
    return 14;
  }
  struct KernelSigaction Current;
  if (RawSyscall(SYS_rt_sigaction, SIGUSR1, 0, (uintptr_t)&Current, sizeof(Current.Mask)) != 0 ||
      Current.Handler != (uintptr_t)SIG_IGN || Current.Flags != SA_RESTART) {
    return 15;
  }
  if (!CheckHandler(SIGUSR2, (uintptr_t)SIG_DFL)) {
    return 16;
  }

  const char* Arguments[] = {Path, ReplacedArgument, 0};
  const char* Environment[] = {0};
  ChildCheckpoint = ExecEntered;
  (void)RawSyscall(SYS_execve, (uintptr_t)Path, (uintptr_t)Arguments, (uintptr_t)Environment, 0);
  ChildCheckpoint = ExecReturned;
  return ExecReturned;
}

int main(int ArgCount, char** Args) {
  if (ArgCount == 2 && strcmp(Args[1], ReplacedArgument) == 0) {
    if (!CheckHandler(SIGUSR1, (uintptr_t)SIG_IGN)) {
      return 21;
    }
    if (!CheckHandler(SIGUSR2, (uintptr_t)SIG_DFL)) {
      return 22;
    }
    return VerifiedReplacement;
  }

  struct sigaction Catch = {.sa_handler = HandleUSR1};
  if (sigemptyset(&Catch.sa_mask) != 0 || sigaction(SIGUSR1, &Catch, 0) != 0) {
    return 1;
  }
  if (SetHandler(SIGUSR2, (uintptr_t)SIG_IGN) != 0) {
    return 2;
  }

  const struct clone_args Clone = {
    .flags = CLONE_VM | CLONE_VFORK | CLONE_CLEAR_SIGHAND,
    .exit_signal = SIGCHLD,
    .stack = (uintptr_t)ChildStack,
    .stack_size = sizeof(ChildStack),
  };
  const long Child = SharedClone3(&Clone, sizeof(Clone), ReplaceImage, Args[0]);
  if (Child <= 0) {
    return Child == -ENOSYS ? 77 : 3;
  }
  const int Checkpoint = ChildCheckpoint;

  int Status = -1;
  long Reaped;
  do {
    Reaped = RawSyscall(SYS_wait4, Child, (uintptr_t)&Status, 0, 0);
  } while (Reaped == -EINTR);
  if (Reaped != Child || (Status & 0xff) != 0) {
    return 4;
  }
  if (Status != (VerifiedReplacement << 8)) {
    const int ExitStatus = Status >> 8;
    return ExitStatus >= 11 ? ExitStatus : 5;
  }
  if (Checkpoint != ExecEntered || ChildCheckpoint != ExecEntered) {
    return 6;
  }
  if (!CheckHandler(SIGUSR1, (uintptr_t)HandleUSR1)) {
    return 9;
  }
  if (!CheckHandler(SIGUSR2, (uintptr_t)SIG_IGN)) {
    return 10;
  }

  static const char Success[] = "CLONE3_SHARED_SIGACTION_OK\n";
  return RawSyscall(SYS_write, 1, (uintptr_t)Success, sizeof(Success) - 1, 0) == sizeof(Success) - 1 ? 7 : 8;
}
