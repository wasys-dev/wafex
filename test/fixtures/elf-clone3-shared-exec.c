// SPDX-License-Identifier: MIT
#include <errno.h>
#include <linux/sched.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>

_Static_assert(SYS_clone3 == 435 && SYS_exit_group == 231, "x86-64 syscall numbers");
_Static_assert(sizeof(struct clone_args) == 88, "clone3 argument layout");

long SharedClone3(const struct clone_args* Args, unsigned long Size, int (*Entry)(void*), void* Data);
__asm__(
  ".text\n"
  ".globl SharedClone3\n"
  ".hidden SharedClone3\n"
  ".type SharedClone3,@function\n"
  "SharedClone3:\n"
  "  mov %rcx,%r8\n" // Save Data across syscall.
  "  mov $435,%eax\n"
  "  syscall\n"
  "  test %rax,%rax\n"
  "  jne 1f\n"
  // The child has a new stack and must not return to the old C call frame.
  "  mov %r8,%rdi\n"
  "  call *%rdx\n"
  "  mov %eax,%edi\n"
  "  mov $231,%eax\n"
  "  syscall\n"
  "  ud2\n"
  "1: ret\n"
  ".size SharedClone3, .-SharedClone3\n");

static const char ReplacedArgument[] = "--clone3-shared-replaced";
static const char ReplacedEnvironment[] = "CLONE3_SHARED_EXEC=verified";
static _Alignas(4096) unsigned char ChildStack[32768];
static volatile long ChildObservation;

enum { AccessDeniedStatus = 29, ReplacedStatus = 37, EnteredExec = 42, ReturnedFromExec = 43 };

static long RawSyscall(long Number, uintptr_t Arg1, uintptr_t Arg2, uintptr_t Arg3, uintptr_t Arg4) {
  register uintptr_t R10 __asm__("r10") = Arg4;
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(Arg1), "S"(Arg2), "d"(Arg3), "r"(R10) : "rcx", "r11", "cc", "memory");
  return Result;
}

static int TryNonExecutable(void* Data) {
  const char* Path = Data;
  const char* Arguments[] = {Path, 0};
  const char* Environment[] = {0};
  const long Result = RawSyscall(SYS_execve, (uintptr_t)Path, (uintptr_t)Arguments, (uintptr_t)Environment, 0);
  ChildObservation = Result;
  return Result == -EACCES ? AccessDeniedStatus : 40;
}

static int ReplaceImage(void* Data) {
  const char* Path = Data;
  const char* Arguments[] = {Path, ReplacedArgument, 0};
  const char* Environment[] = {ReplacedEnvironment, 0};
  ChildObservation = EnteredExec;
  (void)RawSyscall(SYS_execve, (uintptr_t)Path, (uintptr_t)Arguments, (uintptr_t)Environment, 0);
  ChildObservation = ReturnedFromExec;
  return ReturnedFromExec;
}

static long Launch(int (*Entry)(void*), char* Path) {
  const struct clone_args Args = {
    .flags = CLONE_VM | CLONE_VFORK | CLONE_CLEAR_SIGHAND,
    .exit_signal = SIGCHLD,
    .stack = (uintptr_t)ChildStack,
    .stack_size = sizeof(ChildStack),
  };
  return SharedClone3(&Args, sizeof(Args), Entry, Path);
}

static int Reap(long Child, int ExpectedStatus) {
  int Status = -1;
  long Result;
  do {
    Result = RawSyscall(SYS_wait4, Child, (uintptr_t)&Status, 0, 0);
  } while (Result == -EINTR);
  return Result == Child && Status == (ExpectedStatus << 8);
}

int main(int ArgCount, char** Args, char** Environment) {
  if (ArgCount == 2 && strcmp(Args[1], ReplacedArgument) == 0) {
    return Environment[0] && strcmp(Environment[0], ReplacedEnvironment) == 0 && !Environment[1] ? ReplacedStatus : 38;
  }

  char DefaultPath[] = "/blocked-exec.elf";
  long Child = Launch(TryNonExecutable, ArgCount > 1 ? Args[1] : DefaultPath);
  if (Child < 0) {
    return Child == -ENOSYS ? 77 : 1;
  }
  const long AccessObservation = ChildObservation;
  if (!Reap(Child, AccessDeniedStatus)) {
    return 2;
  }
  if (AccessObservation != -EACCES) {
    return 3;
  }

  ChildObservation = 0;
  Child = Launch(ReplaceImage, Args[0]);
  if (Child < 0) {
    return 4;
  }
  const long ExecObservation = ChildObservation;
  if (!Reap(Child, ReplacedStatus)) {
    return 5;
  }
  if (ExecObservation != EnteredExec || ChildObservation != EnteredExec) {
    return 6;
  }

  static const char Success[] = "CLONE3_SHARED_EXEC_OK\n";
  return RawSyscall(SYS_write, 1, (uintptr_t)Success, sizeof(Success) - 1, 0) == sizeof(Success) - 1 ? 7 : 8;
}
