// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/sched.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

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
static int ChildExecFD = -1;
static int DuplicateExecFD;

enum {
  AccessDeniedStatus = 29,
  ReplacedStatus = 37,
  ReplacedBadEnvironment = 38,
  EnteredExec = 42,
  ReturnedFromExec = 43,
  ChildReadMaskFailed = 44,
  ChildBlockSignalFailed = 45,
  ChildCheckMaskFailed = 46,
  ChildSetGroupFailed = 47,
  ChildGetUIDFailed = 48,
  ChildGetGIDFailed = 49,
  ChildSetUIDFailed = 50,
  ChildSetGIDFailed = 51,
  ReplacedBadGroup = 52,
  ReplacedBadMask = 53,
  DuplicateSetupFailed = 54,
  DuplicateTargetFD = 110,
};

static const uint64_t UserSignalMask = UINT64_C(1) << (SIGUSR1 - 1);

static long RawSyscall(long Number, uintptr_t Arg1, uintptr_t Arg2, uintptr_t Arg3, uintptr_t Arg4) {
  register uintptr_t R10 __asm__("r10") = Arg4;
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(Arg1), "S"(Arg2), "d"(Arg3), "r"(R10) : "rcx", "r11", "cc", "memory");
  return Result;
}

static long ReadSignalMask(uint64_t* Mask) {
  return RawSyscall(SYS_rt_sigprocmask, SIG_SETMASK, 0, (uintptr_t)Mask, sizeof(*Mask));
}

static int TryNonExecutable(void* Data) {
  const char* Path = Data;
  const char* Arguments[] = {Path, 0};
  const char* Environment[] = {0};
  long Result;
  if (ChildExecFD < 0) {
    Result = RawSyscall(SYS_execve, (uintptr_t)Path, (uintptr_t)Arguments, (uintptr_t)Environment, 0);
  } else {
    fexecve(ChildExecFD, (char* const*)Arguments, (char* const*)Environment);
    Result = -errno;
  }
  ChildObservation = Result;
  return Result == -EACCES ? AccessDeniedStatus : 40;
}

static int DuplicateDescriptorForExec(int Source) {
  int FD = dup(Source);
  if (FD < 0 || fcntl(FD, F_GETFD) != 0 || close(FD) != 0) {
    return -1;
  }
  FD = fcntl(Source, F_DUPFD, 90);
  if (FD < 90 || fcntl(FD, F_GETFD) != 0 || close(FD) != 0) {
    return -1;
  }
  FD = fcntl(Source, F_DUPFD_CLOEXEC, 100);
  if (FD < 100 || fcntl(FD, F_GETFD) != FD_CLOEXEC || close(FD) != 0) {
    return -1;
  }
  if (dup3(Source, Source, O_CLOEXEC) != -1 || errno != EINVAL ||
      dup3(Source, DuplicateTargetFD, O_CLOEXEC) != DuplicateTargetFD ||
      fcntl(DuplicateTargetFD, F_GETFD) != FD_CLOEXEC || close(Source) != 0) {
    return -1;
  }
  return DuplicateTargetFD;
}

static int ReplaceImage(void* Data) {
  uint64_t InitialMask, ChildMask;
  if (ReadSignalMask(&InitialMask) != 0) {
    return ChildReadMaskFailed;
  }
  if (RawSyscall(SYS_rt_sigprocmask, SIG_BLOCK, (uintptr_t)&UserSignalMask, 0, sizeof(UserSignalMask)) != 0) {
    return ChildBlockSignalFailed;
  }
  if (ReadSignalMask(&ChildMask) != 0 || ChildMask != (InitialMask | UserSignalMask)) {
    return ChildCheckMaskFailed;
  }
  if (RawSyscall(SYS_setpgid, 0, 0, 0, 0) != 0) {
    return ChildSetGroupFailed;
  }
  const long UID = RawSyscall(SYS_getuid, 0, 0, 0, 0);
  if (UID < 0) {
    return ChildGetUIDFailed;
  }
  const long GID = RawSyscall(SYS_getgid, 0, 0, 0, 0);
  if (GID < 0) {
    return ChildGetGIDFailed;
  }
  if (RawSyscall(SYS_setresuid, UINTPTR_MAX, (uintptr_t)UID, UINTPTR_MAX, 0) != 0) {
    return ChildSetUIDFailed;
  }
  if (RawSyscall(SYS_setresgid, UINTPTR_MAX, (uintptr_t)GID, UINTPTR_MAX, 0) != 0) {
    return ChildSetGIDFailed;
  }

  const char* Path = Data;
  const char* Arguments[] = {Path, ReplacedArgument, 0};
  const char* Environment[] = {ReplacedEnvironment, 0};
  ChildObservation = EnteredExec;
  if (ChildExecFD < 0) {
    ChildObservation = RawSyscall(SYS_execve, (uintptr_t)Path, (uintptr_t)Arguments, (uintptr_t)Environment, 0);
  } else {
    const int FD = DuplicateExecFD ? DuplicateDescriptorForExec(ChildExecFD) : ChildExecFD;
    if (FD < 0) {
      ChildObservation = -errno;
      return DuplicateSetupFailed;
    }
    fexecve(FD, (char* const*)Arguments, (char* const*)Environment);
    ChildObservation = -errno;
  }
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

static int WaitForExit(long Child) {
  int Status = -1;
  long Result;
  do {
    Result = RawSyscall(SYS_wait4, Child, (uintptr_t)&Status, 0, 0);
  } while (Result == -EINTR);
  return Result == Child && (Status & 0xff) == 0 ? Status >> 8 : -1;
}

static int OpenExecDescriptor(const char* Path, int Flags) {
  const int FD = open(Path, Flags | O_CLOEXEC);
  if (FD >= 0 && Flags == O_RDONLY && lseek(FD, 37, SEEK_SET) != 37) {
    close(FD);
    return -1;
  }
  return FD;
}

static int CloseUnchangedExecDescriptor(int Flags) {
  const int Unchanged = fcntl(ChildExecFD, F_GETFD) == FD_CLOEXEC &&
    (Flags != O_RDONLY || lseek(ChildExecFD, 0, SEEK_CUR) == 37);
  return close(ChildExecFD) == 0 && Unchanged;
}

int main(int ArgCount, char** Args, char** Environment) {
  if (ArgCount == 2 && strcmp(Args[1], ReplacedArgument) == 0) {
    if (!Environment[0] || strcmp(Environment[0], ReplacedEnvironment) != 0 || Environment[1]) {
      return ReplacedBadEnvironment;
    }
    const long PID = RawSyscall(SYS_getpid, 0, 0, 0, 0);
    if (PID <= 0 || RawSyscall(SYS_getpgid, 0, 0, 0, 0) != PID) {
      return ReplacedBadGroup;
    }
    uint64_t Mask;
    if (ReadSignalMask(&Mask) != 0 || !(Mask & UserSignalMask)) {
      return ReplacedBadMask;
    }
    return ReplacedStatus;
  }

  uint64_t ParentMask, CurrentMask;
  DuplicateExecFD = ArgCount > 3 && strcmp(Args[3], "--dup-fd") == 0;
  const int ReadFD = DuplicateExecFD || (ArgCount > 3 && strcmp(Args[3], "--read-fd") == 0);
  const int UseFD = ReadFD || (ArgCount > 3 && strcmp(Args[3], "--fd") == 0);
  const int ExecOpenFlags = ReadFD ? O_RDONLY : O_PATH;
  if (ReadSignalMask(&ParentMask) != 0) {
    return 9;
  }
  const long ParentGroup = RawSyscall(SYS_getpgid, 0, 0, 0, 0);
  if (ParentGroup < 0) {
    return 10;
  }

  char DefaultPath[] = "/blocked-exec.elf";
  char* NonExecutable = ArgCount > 1 ? Args[1] : DefaultPath;
  if (TryNonExecutable(NonExecutable) != AccessDeniedStatus || ChildObservation != -EACCES) {
    return 15;
  }
  if (ArgCount > 2) {
    char* Link = Args[2];
    char* LinkArgs[] = {Link, 0};
    char* LinkEnv[] = {0};
    if (execveat(AT_FDCWD, Link, LinkArgs, LinkEnv, AT_SYMLINK_NOFOLLOW) != -1 || errno != ELOOP) {
      return 16;
    }
  }
  if (UseFD && (ChildExecFD = OpenExecDescriptor(NonExecutable, ExecOpenFlags)) < 0) {
    return 17;
  }
  ChildObservation = 0;
  long Child = Launch(TryNonExecutable, NonExecutable);
  if (Child < 0) {
    return Child == -ENOSYS ? 77 : 1;
  }
  const long AccessObservation = ChildObservation;
  if (WaitForExit(Child) != AccessDeniedStatus) {
    return 2;
  }
  if (AccessObservation != -EACCES) {
    return 3;
  }
  if (UseFD && (!CloseUnchangedExecDescriptor(ExecOpenFlags) ||
                (ChildExecFD = OpenExecDescriptor(Args[0], ExecOpenFlags)) < 0)) {
    return 18;
  }
  if (ReadSignalMask(&CurrentMask) != 0 || CurrentMask != ParentMask) {
    return 11;
  }
  if (RawSyscall(SYS_getpgid, 0, 0, 0, 0) != ParentGroup) {
    return 12;
  }

  ChildObservation = 0;
  if (DuplicateExecFD && (fcntl(DuplicateTargetFD, F_GETFD) != -1 || errno != EBADF)) {
    return 20;
  }
  Child = Launch(ReplaceImage, Args[0]);
  if (Child < 0) {
    return 4;
  }
  const long ExecObservation = ChildObservation;
  const int Status = WaitForExit(Child);
  if (Status != ReplacedStatus) {
    // Keep a child setup failure distinguishable from exec or wait failure.
    return Status == ReplacedBadEnvironment || (Status >= ReturnedFromExec && Status <= DuplicateSetupFailed) ? Status : 5;
  }
  if (ExecObservation != EnteredExec || ChildObservation != EnteredExec) {
    return 6;
  }
  if (UseFD && !CloseUnchangedExecDescriptor(ExecOpenFlags)) {
    return 19;
  }
  if (DuplicateExecFD && (fcntl(DuplicateTargetFD, F_GETFD) != -1 || errno != EBADF)) {
    return 21;
  }
  if (ReadSignalMask(&CurrentMask) != 0 || CurrentMask != ParentMask) {
    return 13;
  }
  if (RawSyscall(SYS_getpgid, 0, 0, 0, 0) != ParentGroup) {
    return 14;
  }

  static const char Success[] = "CLONE3_SHARED_EXEC_OK\n";
  return RawSyscall(SYS_write, 1, (uintptr_t)Success, sizeof(Success) - 1, 0) == sizeof(Success) - 1 ? 7 : 8;
}
