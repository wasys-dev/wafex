// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

#ifdef FEX_TEST_GUEST_PATH
static char DefaultGuestPath[] = FEX_TEST_GUEST_PATH;
#else
static char DefaultGuestPath[] = "/x86-write-exit.elf";
#endif

static const char ExpectedGuestOutput[] = "FEX_WASM_STATIC_PIE_WRITE_OK\n";
#define OUTPUT_CAPACITY (1024U * 1024U)
static const size_t OutputCapacity = OUTPUT_CAPACITY;
static const char ExpectedOutputPath[] = "/.fex-test-expected-output";
static const char ExpectedExitPath[] = "/.fex-test-expected-exit";
static const char GuestArgumentsPath[] = "/.fex-test-arguments";
static const char DataExt4MarkerPath[] = "/.fex-test-data-ext4";

struct CapturedOutput {
  char Bytes[OUTPUT_CAPACITY];
  size_t Length;
  bool Overflow;
};

struct ExpectedOutput {
  char Bytes[OUTPUT_CAPACITY];
  size_t Length;
};

// The launcher runs once, so keeping the bounded output buffers in static
// storage avoids consuming its limited process stack.
static struct CapturedOutput CapturedOutputStorage;
static struct ExpectedOutput ExpectedOutputStorage;

struct GuestArguments {
  char* Storage;
  size_t StorageLength;
  char** Values;
  size_t Count;
};

enum DrainResult {
  DRAIN_READY,
  DRAIN_EOF,
  DRAIN_ERROR,
};

static _Noreturn void Park(void) {
  fflush(stdout);
  fflush(stderr);
  for (;;) {
    pause();
  }
}

static _Noreturn void FailAndPark(const char* Message) {
  fprintf(stderr, "FEX Linux guest launcher failure: %s\n", Message);
  printf("::vm-test::fail: %s\n", Message);
  fflush(stdout);
  Park();
}

static _Noreturn void FailWithErrorAndPark(const char* Operation, int Error) {
  fprintf(stderr, "FEX Linux guest launcher failure: %s: %s (error=%d)\n", Operation, strerror(Error), Error);
  printf("::vm-test::fail: %s: %s (error=%d)\n", Operation, strerror(Error), Error);
  fflush(stdout);
  Park();
}

static _Noreturn void FailExpectedOutputTooLarge(void) {
  fprintf(stderr, "FEX Linux guest launcher failure: expected stdout config exceeds %zu bytes\n", OutputCapacity);
  printf("::vm-test::fail: expected stdout config exceeds %zu bytes\n", OutputCapacity);
  fflush(stdout);
  Park();
}

static bool MakeDirectory(const char* Path, mode_t Mode) {
  return mkdir(Path, Mode) == 0 || errno == EEXIST;
}

static void MountSysFS(void) {
  // Expose the standard sysfs tree to initramfs programs and the guest runtime.
  if (!MakeDirectory("/sys", 0555)) {
    FailWithErrorAndPark("mkdir /sys", errno);
  }
  if (mount("sysfs", "/sys", "sysfs", 0, NULL) != 0 && errno != EBUSY) {
    FailWithErrorAndPark("mount sysfs at /sys", errno);
  }
}

static void MountDataExt4IfRequested(void) {
  struct stat MarkerStatus;
  if (lstat(DataExt4MarkerPath, &MarkerStatus) != 0) {
    if (errno == ENOENT) {
      return;
    }
    FailWithErrorAndPark("inspect ext4 data marker", errno);
  }
  if (!S_ISREG(MarkerStatus.st_mode)) {
    FailAndPark("ext4 data marker is not a regular file");
  }

  int MarkerFD = open(DataExt4MarkerPath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (MarkerFD == -1) {
    FailWithErrorAndPark("open ext4 data marker", errno);
  }
  struct stat OpenMarkerStatus;
  if (fstat(MarkerFD, &OpenMarkerStatus) != 0) {
    int Error = errno;
    close(MarkerFD);
    FailWithErrorAndPark("stat ext4 data marker", Error);
  }
  if (!S_ISREG(OpenMarkerStatus.st_mode) || OpenMarkerStatus.st_size != 0) {
    close(MarkerFD);
    FailAndPark("ext4 data marker must be an empty regular file");
  }

  char Byte;
  ssize_t ReadSize;
  do {
    ReadSize = read(MarkerFD, &Byte, sizeof(Byte));
  } while (ReadSize == -1 && errno == EINTR);
  if (ReadSize != 0) {
    int Error = ReadSize < 0 ? errno : EINVAL;
    close(MarkerFD);
    if (ReadSize < 0) {
      FailWithErrorAndPark("read ext4 data marker", Error);
    }
    FailAndPark("ext4 data marker must be empty");
  }
  if (close(MarkerFD) != 0) {
    FailWithErrorAndPark("close ext4 data marker", errno);
  }

  if (!MakeDirectory("/mnt", 0755) || !MakeDirectory("/mnt/data", 0755)) {
    FailWithErrorAndPark("create ext4 data mountpoint", errno);
  }
  struct stat MountpointStatus;
  if (lstat("/mnt/data", &MountpointStatus) != 0) {
    FailWithErrorAndPark("inspect ext4 data mountpoint", errno);
  }
  if (!S_ISDIR(MountpointStatus.st_mode)) {
    FailAndPark("ext4 data mountpoint is not a directory");
  }
  if (mount("/dev/vda", "/mnt/data", "ext4", 0, "errors=remount-ro") != 0) {
    FailWithErrorAndPark("mount ext4 data device at /mnt/data", errno);
  }
}

static void EnsureDevPTSLink(void) {
  struct stat Status;
  if (lstat("/dev/ptmx", &Status) != 0) {
    int Error = errno;
    if (Error != ENOENT) {
      FailWithErrorAndPark("inspect /dev/ptmx", Error);
    }
    if (symlink("pts/ptmx", "/dev/ptmx") != 0) {
      FailWithErrorAndPark("create /dev/ptmx symlink", errno);
    }
    if (lstat("/dev/ptmx", &Status) != 0) {
      FailWithErrorAndPark("verify /dev/ptmx symlink", errno);
    }
  }

  if (S_ISCHR(Status.st_mode)) {
    return;
  }
  if (S_ISLNK(Status.st_mode)) {
    char Target[32];
    ssize_t Length = readlink("/dev/ptmx", Target, sizeof(Target));
    if (Length < 0) {
      FailWithErrorAndPark("read /dev/ptmx symlink", errno);
    }
    const char RelativeTarget[] = "pts/ptmx";
    const char AbsoluteTarget[] = "/dev/pts/ptmx";
    if (((size_t)Length == sizeof(RelativeTarget) - 1 && memcmp(Target, RelativeTarget, sizeof(RelativeTarget) - 1) == 0) ||
        ((size_t)Length == sizeof(AbsoluteTarget) - 1 && memcmp(Target, AbsoluteTarget, sizeof(AbsoluteTarget) - 1) == 0)) {
      return;
    }
  }
  FailAndPark("/dev/ptmx is neither a character device nor a devpts symlink");
}

static void VerifyDevSymlink(const char* Path, const char* Target) {
  struct stat Status;
  if (lstat(Path, &Status) != 0) {
    FailWithErrorAndPark("inspect standard /dev symlink", errno);
  }
  if (!S_ISLNK(Status.st_mode)) {
    FailAndPark("standard /dev path exists but is not its expected symlink");
  }

  char ActualTarget[64];
  ssize_t Length = readlink(Path, ActualTarget, sizeof(ActualTarget));
  if (Length < 0) {
    FailWithErrorAndPark("read standard /dev symlink", errno);
  }
  size_t ExpectedLength = strlen(Target);
  if ((size_t)Length != ExpectedLength || memcmp(ActualTarget, Target, ExpectedLength) != 0) {
    FailAndPark("standard /dev symlink has an unexpected target");
  }
}

static void EnsureDevSymlink(const char* Path, const char* Target) {
  struct stat Status;
  if (lstat(Path, &Status) == 0) {
    VerifyDevSymlink(Path, Target);
    return;
  }

  int Error = errno;
  if (Error != ENOENT) {
    FailWithErrorAndPark("inspect standard /dev symlink", Error);
  }
  if (symlink(Target, Path) != 0) {
    Error = errno;
    if (Error != EEXIST) {
      FailWithErrorAndPark("create standard /dev symlink", Error);
    }
    // If another init step created the path concurrently, accept only the
    // exact expected link. Never replace an existing node.
  }
  VerifyDevSymlink(Path, Target);
}

static void EnsureDevStandardLinks(void) {
  EnsureDevSymlink("/dev/fd", "/proc/self/fd");
  EnsureDevSymlink("/dev/stdin", "/proc/self/fd/0");
  EnsureDevSymlink("/dev/stdout", "/proc/self/fd/1");
  EnsureDevSymlink("/dev/stderr", "/proc/self/fd/2");
}

static void ConfigureLoopback(void) {
  int FD = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (FD == -1) {
    FailWithErrorAndPark("open loopback control socket", errno);
  }

  struct ifreq Request;
  memset(&Request, 0, sizeof(Request));
  memcpy(Request.ifr_name, "lo", sizeof("lo"));
  struct sockaddr_in Address;
  memset(&Address, 0, sizeof(Address));
  Address.sin_family = AF_INET;
  Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  memcpy(&Request.ifr_addr, &Address, sizeof(Address));
  if (ioctl(FD, SIOCSIFADDR, &Request) != 0) {
    int Error = errno;
    close(FD);
    FailWithErrorAndPark("set lo IPv4 address", Error);
  }

  memset(&Request, 0, sizeof(Request));
  memcpy(Request.ifr_name, "lo", sizeof("lo"));
  memset(&Address, 0, sizeof(Address));
  Address.sin_family = AF_INET;
  Address.sin_addr.s_addr = htonl(0xff000000U);
  memcpy(&Request.ifr_netmask, &Address, sizeof(Address));
  if (ioctl(FD, SIOCSIFNETMASK, &Request) != 0) {
    int Error = errno;
    close(FD);
    FailWithErrorAndPark("set lo IPv4 netmask", Error);
  }

  memset(&Request, 0, sizeof(Request));
  memcpy(Request.ifr_name, "lo", sizeof("lo"));
  if (ioctl(FD, SIOCGIFFLAGS, &Request) != 0) {
    int Error = errno;
    close(FD);
    FailWithErrorAndPark("read lo interface flags", Error);
  }
  Request.ifr_flags |= IFF_UP;
  if (ioctl(FD, SIOCSIFFLAGS, &Request) != 0) {
    int Error = errno;
    close(FD);
    FailWithErrorAndPark("bring lo up", Error);
  }

  if (close(FD) != 0) {
    FailWithErrorAndPark("close loopback control socket", errno);
  }
}

static void CaptureBytes(struct CapturedOutput* Output, const char* Bytes, size_t Length) {
  size_t Available = OutputCapacity - Output->Length;
  size_t CopyLength = Length < Available ? Length : Available;
  if (CopyLength != 0) {
    memcpy(Output->Bytes + Output->Length, Bytes, CopyLength);
    Output->Length += CopyLength;
  }
  if (CopyLength != Length) {
    Output->Overflow = true;
  }
}

static bool LoadExpectedOutput(struct ExpectedOutput* Expected, int* Error, bool* TooLarge) {
  int FD = open(ExpectedOutputPath, O_RDONLY | O_CLOEXEC);
  if (FD == -1) {
    if (errno != ENOENT) {
      *Error = errno;
      return false;
    }
    Expected->Length = sizeof(ExpectedGuestOutput) - 1;
    memcpy(Expected->Bytes, ExpectedGuestOutput, Expected->Length);
    return true;
  }

  char Buffer[512];
  Expected->Length = 0;
  for (;;) {
    size_t Remaining = OutputCapacity - Expected->Length;
    size_t Request = sizeof(Buffer);
    if (Request > Remaining + 1) {
      Request = Remaining + 1;
    }
    ssize_t ReadSize = read(FD, Buffer, Request);
    if (ReadSize > 0) {
      if ((size_t)ReadSize > Remaining) {
        *TooLarge = true;
        close(FD);
        return false;
      }
      memcpy(Expected->Bytes + Expected->Length, Buffer, (size_t)ReadSize);
      Expected->Length += (size_t)ReadSize;
      continue;
    }
    if (ReadSize == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    *Error = errno;
    close(FD);
    return false;
  }

  if (close(FD) != 0) {
    *Error = errno;
    return false;
  }
  return true;
}

static bool LoadExpectedExit(unsigned int* Expected, int* Error, bool* Invalid) {
  int FD = open(ExpectedExitPath, O_RDONLY | O_CLOEXEC);
  if (FD == -1) {
    if (errno != ENOENT) {
      *Error = errno;
      return false;
    }
    *Expected = 7;
    return true;
  }

  char Buffer[5];
  size_t Length = 0;
  for (;;) {
    ssize_t ReadSize = read(FD, Buffer + Length, sizeof(Buffer) - Length);
    if (ReadSize > 0) {
      Length += (size_t)ReadSize;
      if (Length == sizeof(Buffer)) {
        *Invalid = true;
        close(FD);
        return false;
      }
      continue;
    }
    if (ReadSize == 0) {
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    *Error = errno;
    close(FD);
    return false;
  }

  if (close(FD) != 0) {
    *Error = errno;
    return false;
  }

  if (Length != 0 && Buffer[Length - 1] == '\n') {
    --Length;
  }
  if (Length == 0 || Length > 3) {
    *Invalid = true;
    return false;
  }

  unsigned int Value = 0;
  for (size_t Index = 0; Index < Length; ++Index) {
    unsigned char Byte = (unsigned char)Buffer[Index];
    if (Byte < '0' || Byte > '9') {
      *Invalid = true;
      return false;
    }
    Value = Value * 10 + (unsigned int)(Byte - '0');
  }
  if (Value > 255) {
    *Invalid = true;
    return false;
  }
  *Expected = Value;
  return true;
}

static size_t GetArgumentLimit(void) {
#ifdef _SC_ARG_MAX
  long RuntimeLimit = sysconf(_SC_ARG_MAX);
  if (RuntimeLimit > 0) {
    return (size_t)RuntimeLimit;
  }
#endif
  // sysconf may report an indeterminate value; prefer the ABI constant and
  // fall back to the POSIX minimum only when the SDK exposes neither.
#ifdef ARG_MAX
  return (size_t)ARG_MAX;
#elif defined(_POSIX_ARG_MAX)
  return (size_t)_POSIX_ARG_MAX;
#else
  return 4096;
#endif
}

static bool AddSize(size_t* Total, size_t Value) {
  if (Value > SIZE_MAX - *Total) {
    return false;
  }
  *Total += Value;
  return true;
}

static bool GuestArgumentsFit(const struct GuestArguments* Arguments, char* InterpreterPath, char* GuestPath) {
  const size_t ArgumentLimit = GetArgumentLimit();
  if (Arguments->Count > SIZE_MAX - 3) {
    return false;
  }

  size_t TotalBytes = 0;
  size_t EnvironmentCount = 0;
  if (!AddSize(&TotalBytes, Arguments->StorageLength) ||
      !AddSize(&TotalBytes, strlen(InterpreterPath) + 1) ||
      !AddSize(&TotalBytes, strlen(GuestPath) + 1)) {
    return false;
  }

  for (char** Environment = environ; *Environment != NULL; ++Environment) {
    if (EnvironmentCount == SIZE_MAX || !AddSize(&TotalBytes, strlen(*Environment) + 1)) {
      return false;
    }
    ++EnvironmentCount;
  }
  if (EnvironmentCount == SIZE_MAX) {
    return false;
  }

  const size_t ArgumentPointerCount = Arguments->Count + 3; // FEX, guest path, arguments, terminator.
  const size_t EnvironmentPointerCount = EnvironmentCount + 1;
  if (ArgumentPointerCount > SIZE_MAX / sizeof(char*) || EnvironmentPointerCount > SIZE_MAX / sizeof(char*) ||
      !AddSize(&TotalBytes, ArgumentPointerCount * sizeof(char*)) ||
      !AddSize(&TotalBytes, EnvironmentPointerCount * sizeof(char*))) {
    return false;
  }
  return TotalBytes <= ArgumentLimit;
}

static bool LoadGuestArgumentsFromPath(const char* Path, struct GuestArguments* Arguments, int* Error, bool* Invalid,
                                      bool* TooLarge, char* InterpreterPath, char* GuestPath) {
  memset(Arguments, 0, sizeof(*Arguments));
  int FD = open(Path, O_RDONLY | O_CLOEXEC);
  if (FD == -1) {
    if (errno == ENOENT) {
      return true;
    }
    *Error = errno;
    return false;
  }

  struct stat FileStatus;
  if (fstat(FD, &FileStatus) != 0) {
    *Error = errno;
    close(FD);
    return false;
  }
  if (!S_ISREG(FileStatus.st_mode) || FileStatus.st_size < 0) {
    *Invalid = true;
    close(FD);
    return false;
  }

  const size_t ArgumentLimit = GetArgumentLimit();
  if ((uintmax_t)FileStatus.st_size > (uintmax_t)ArgumentLimit ||
      (uintmax_t)FileStatus.st_size > (uintmax_t)SIZE_MAX) {
    *TooLarge = true;
    close(FD);
    return false;
  }
  const size_t FileLength = (size_t)FileStatus.st_size;
  if (FileLength == 0) {
    if (close(FD) != 0) {
      *Error = errno;
      return false;
    }
    return true;
  }

  char* Storage = malloc(FileLength);
  if (Storage == NULL) {
    *Error = ENOMEM;
    close(FD);
    return false;
  }

  size_t ReadLength = 0;
  while (ReadLength < FileLength) {
    size_t Request = FileLength - ReadLength;
    if (Request > 4096) {
      Request = 4096;
    }
    ssize_t ReadSize = read(FD, Storage + ReadLength, Request);
    if (ReadSize > 0) {
      ReadLength += (size_t)ReadSize;
      continue;
    }
    if (ReadSize == 0) {
      *Invalid = true;
      free(Storage);
      close(FD);
      return false;
    }
    if (errno == EINTR) {
      continue;
    }
    *Error = errno;
    free(Storage);
    close(FD);
    return false;
  }

  char ExtraByte;
  ssize_t ExtraRead;
  do {
    ExtraRead = read(FD, &ExtraByte, 1);
  } while (ExtraRead == -1 && errno == EINTR);
  if (ExtraRead == -1) {
    *Error = errno;
    free(Storage);
    close(FD);
    return false;
  }
  if (ExtraRead != 0) {
    *TooLarge = true;
    free(Storage);
    close(FD);
    return false;
  }
  if (close(FD) != 0) {
    *Error = errno;
    free(Storage);
    return false;
  }

  if (Storage[FileLength - 1] != '\0') {
    *Invalid = true;
    free(Storage);
    return false;
  }

  size_t ArgumentCount = 0;
  for (size_t Index = 0; Index < FileLength; ++Index) {
    if (Storage[Index] == '\0') {
      ++ArgumentCount;
    }
  }
  Arguments->Storage = Storage;
  Arguments->StorageLength = FileLength;
  Arguments->Count = ArgumentCount;
  if (!GuestArgumentsFit(Arguments, InterpreterPath, GuestPath)) {
    *TooLarge = true;
    free(Storage);
    memset(Arguments, 0, sizeof(*Arguments));
    return false;
  }

  if (ArgumentCount != 0) {
    if (ArgumentCount > (SIZE_MAX / sizeof(char*)) - 1) {
      *TooLarge = true;
      free(Storage);
      memset(Arguments, 0, sizeof(*Arguments));
      return false;
    }
    Arguments->Values = malloc((ArgumentCount + 1) * sizeof(char*));
    if (Arguments->Values == NULL) {
      *Error = ENOMEM;
      free(Storage);
      memset(Arguments, 0, sizeof(*Arguments));
      return false;
    }

    size_t ValueIndex = 0;
    size_t ValueStart = 0;
    for (size_t Index = 0; Index < FileLength; ++Index) {
      if (Storage[Index] == '\0') {
        Arguments->Values[ValueIndex++] = Storage + ValueStart;
        ValueStart = Index + 1;
      }
    }
    Arguments->Values[ValueIndex] = NULL;
  }
  return true;
}

static void FreeGuestArguments(struct GuestArguments* Arguments) {
  free(Arguments->Values);
  free(Arguments->Storage);
  memset(Arguments, 0, sizeof(*Arguments));
}

static enum DrainResult DrainOutput(int FD, struct CapturedOutput* Output, int* Error) {
  char Buffer[512];
  for (;;) {
    ssize_t ReadSize = read(FD, Buffer, sizeof(Buffer));
    if (ReadSize > 0) {
      CaptureBytes(Output, Buffer, (size_t)ReadSize);
      continue;
    }
    if (ReadSize == 0) {
      return DRAIN_EOF;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return DRAIN_READY;
    }
    *Error = errno;
    return DRAIN_ERROR;
  }
}

static void PrintCapturedOutput(const struct CapturedOutput* Output) {
  fputs("captured stdout: \"", stderr);
  for (size_t Index = 0; Index < Output->Length; ++Index) {
    unsigned char Byte = (unsigned char)Output->Bytes[Index];
    if (Byte >= 0x20 && Byte <= 0x7e && Byte != '\\' && Byte != '"') {
      fputc((int)Byte, stderr);
    } else if (Byte == '\\' || Byte == '"') {
      fputc('\\', stderr);
      fputc((int)Byte, stderr);
    } else {
      fprintf(stderr, "\\x%02x", Byte);
    }
  }
  fprintf(stderr, "\" (%zu bytes%s)\n", Output->Length, Output->Overflow ? ", truncated" : "");
}

static bool OutputMatches(const struct CapturedOutput* Output, const struct ExpectedOutput* Expected) {
  return !Output->Overflow && Output->Length == Expected->Length && memcmp(Output->Bytes, Expected->Bytes, Expected->Length) == 0;
}

static bool WaitForGuest(pid_t Child, int ReadFD, struct CapturedOutput* Output, int* ChildStatus, int* ReadError, int* PollError,
                         int* WaitError) {
  bool PipeEOF = false;
  bool ChildExited = false;

  while (!ChildExited) {
    if (!PipeEOF) {
      enum DrainResult Result = DrainOutput(ReadFD, Output, ReadError);
      if (Result == DRAIN_EOF) {
        PipeEOF = true;
      } else if (Result == DRAIN_ERROR) {
        return false;
      }
    }

    pid_t WaitResult;
    do {
      WaitResult = waitpid(Child, ChildStatus, WNOHANG);
    } while (WaitResult == -1 && errno == EINTR);

    if (WaitResult == Child) {
      ChildExited = true;
      break;
    }
    if (WaitResult == -1) {
      *WaitError = errno;
      return false;
    }

    struct pollfd PollFD = {
      .fd = PipeEOF ? -1 : ReadFD,
      .events = POLLIN,
      .revents = 0,
    };
    int PollResult = poll(&PollFD, PollFD.fd == -1 ? 0 : 1, 1000);
    if (PollResult == -1) {
      if (errno == EINTR) {
        continue;
      }
      *PollError = errno;
      return false;
    }
  }

  // Once the interpreter exits, capture any bytes that were already queued.
  // FEXServer may still hold the inherited stdout descriptor, so EOF is not a
  // completion condition and is intentionally not awaited.
  if (!PipeEOF) {
    enum DrainResult Result = DrainOutput(ReadFD, Output, ReadError);
    if (Result == DRAIN_ERROR) {
      return false;
    }
  }
  return true;
}

static int RunGuest(char* InterpreterPath, char* GuestPath, const struct GuestArguments* GuestArguments,
                    const struct ExpectedOutput* ExpectedOutput, unsigned int ExpectedExit) {
  if (GuestArguments->Count > SIZE_MAX - 3 || GuestArguments->Count + 3 > SIZE_MAX / sizeof(char*)) {
    FailAndPark("guest argument vector exceeds the launcher size limit");
  }
  const size_t ChildArgumentCount = GuestArguments->Count + 2;
  char** ChildArgv = calloc(ChildArgumentCount + 1, sizeof(char*));
  if (ChildArgv == NULL) {
    FailWithErrorAndPark("allocate guest argument vector", ENOMEM);
  }
  ChildArgv[0] = InterpreterPath;
  ChildArgv[1] = GuestPath;
  for (size_t Index = 0; Index < GuestArguments->Count; ++Index) {
    ChildArgv[Index + 2] = GuestArguments->Values[Index];
  }

  int PipeFD[2];
  if (pipe2(PipeFD, O_CLOEXEC) != 0) {
    int Error = errno;
    free(ChildArgv);
    FailWithErrorAndPark("pipe2", Error);
  }

  int ReadFlags = fcntl(PipeFD[0], F_GETFL);
  if (ReadFlags == -1 || fcntl(PipeFD[0], F_SETFL, ReadFlags | O_NONBLOCK) == -1) {
    int Error = errno;
    close(PipeFD[0]);
    close(PipeFD[1]);
    free(ChildArgv);
    FailWithErrorAndPark("set stdout pipe nonblocking", Error);
  }

  posix_spawn_file_actions_t Actions;
  int SpawnError = posix_spawn_file_actions_init(&Actions);
  bool ActionsInitialized = SpawnError == 0;
  if (SpawnError == 0) {
    SpawnError = posix_spawn_file_actions_adddup2(&Actions, PipeFD[1], STDOUT_FILENO);
  }
  if (SpawnError == 0) {
    SpawnError = posix_spawn_file_actions_addclose(&Actions, PipeFD[0]);
  }
  if (SpawnError == 0 && PipeFD[1] != STDOUT_FILENO) {
    SpawnError = posix_spawn_file_actions_addclose(&Actions, PipeFD[1]);
  }

  pid_t Child = -1;
  if (SpawnError == 0) {
    SpawnError = posix_spawn(&Child, InterpreterPath, &Actions, NULL, ChildArgv, environ);
  }
  free(ChildArgv);
  if (ActionsInitialized) {
    int DestroyError = posix_spawn_file_actions_destroy(&Actions);
    if (DestroyError != 0) {
      fprintf(stderr, "FEX static PIE launcher warning: destroy spawn actions failed: %s (error=%d)\n", strerror(DestroyError), DestroyError);
    }
  }
  close(PipeFD[1]);
  if (SpawnError != 0) {
    close(PipeFD[0]);
    FailWithErrorAndPark("posix_spawn FEX", SpawnError);
  }

  struct CapturedOutput* Output = &CapturedOutputStorage;
  memset(Output, 0, sizeof(*Output));
  int ChildStatus = 0;
  int ReadError = 0;
  int PollError = 0;
  int WaitError = 0;
  bool Waited = WaitForGuest(Child, PipeFD[0], Output, &ChildStatus, &ReadError, &PollError, &WaitError);
  close(PipeFD[0]);

  if (!Waited) {
    if (ReadError != 0) {
      FailWithErrorAndPark("read FEX stdout", ReadError);
    }
    if (PollError != 0) {
      FailWithErrorAndPark("poll FEX stdout", PollError);
    }
    FailWithErrorAndPark("waitpid FEX", WaitError);
  }
  if (ReadError != 0) {
    FailWithErrorAndPark("read FEX stdout", ReadError);
  }
  bool StatusMatches = WIFEXITED(ChildStatus) && WEXITSTATUS(ChildStatus) == ExpectedExit;
  if (!StatusMatches) {
    if (WIFSIGNALED(ChildStatus)) {
      fprintf(stderr, "FEX child was killed by signal %d\n", WTERMSIG(ChildStatus));
    } else if (WIFEXITED(ChildStatus)) {
      fprintf(stderr, "FEX child exited with status %d; expected %u\n", WEXITSTATUS(ChildStatus), ExpectedExit);
    } else {
      fprintf(stderr, "FEX child did not exit normally (wait status=0x%x)\n", ChildStatus);
    }
    PrintCapturedOutput(Output);
    FailAndPark("guest did not return the expected exit status");
  }
  if (!OutputMatches(Output, ExpectedOutput)) {
    PrintCapturedOutput(Output);
    FailAndPark("guest stdout did not match the expected bytes");
  }
  return 0;
}

int main(int Argc, char** Argv) {
  char* InterpreterPath = "/FEX";
  char* GuestPath = DefaultGuestPath;
  if (Argc == 3) {
    InterpreterPath = Argv[1];
    GuestPath = Argv[2];
  } else if (Argc != 1) {
    fprintf(stderr, "usage: %s [FEX guest-ELF]\n", Argv[0]);
    FailAndPark("invalid launcher arguments");
  }

  struct ExpectedOutput* ExpectedOutput = &ExpectedOutputStorage;
  memset(ExpectedOutput, 0, sizeof(*ExpectedOutput));
  unsigned int ExpectedExit = 7;
  int ConfigError = 0;
  bool OutputTooLarge = false;
  if (!LoadExpectedOutput(ExpectedOutput, &ConfigError, &OutputTooLarge)) {
    if (ConfigError != 0) {
      FailWithErrorAndPark("read expected stdout config", ConfigError);
    }
    if (OutputTooLarge) {
      FailExpectedOutputTooLarge();
    }
    FailAndPark("could not load expected stdout config");
  }
  bool InvalidExpectedExit = false;
  if (!LoadExpectedExit(&ExpectedExit, &ConfigError, &InvalidExpectedExit)) {
    if (ConfigError != 0) {
      FailWithErrorAndPark("read expected exit config", ConfigError);
    }
    if (InvalidExpectedExit) {
      FailAndPark("expected exit config must contain decimal 0 through 255");
    }
    FailAndPark("could not load expected exit config");
  }

  struct GuestArguments GuestArguments = {0};
  int GuestArgumentsError = 0;
  bool InvalidGuestArguments = false;
  bool GuestArgumentsTooLarge = false;
  if (!LoadGuestArgumentsFromPath(GuestArgumentsPath, &GuestArguments, &GuestArgumentsError, &InvalidGuestArguments,
                                  &GuestArgumentsTooLarge, InterpreterPath, GuestPath)) {
    if (GuestArgumentsError != 0) {
      FailWithErrorAndPark("read guest argument sidecar", GuestArgumentsError);
    }
    if (GuestArgumentsTooLarge) {
      FailAndPark("guest arguments exceed the launcher ARG_MAX budget");
    }
    if (InvalidGuestArguments) {
      FailAndPark("guest argument sidecar must be a regular file with NUL-terminated arguments");
    }
    FailAndPark("could not load guest arguments");
  }
  if (!GuestArgumentsFit(&GuestArguments, InterpreterPath, GuestPath)) {
    FailAndPark("guest argv and environment exceed ARG_MAX");
  }

  if (!MakeDirectory("/proc", 0555)) {
    int Error = errno;
    FailWithErrorAndPark("mkdir /proc", Error);
  }
  if (mount("proc", "/proc", "proc", 0, NULL) != 0 && errno != EBUSY) {
    int Error = errno;
    FailWithErrorAndPark("mount /proc", Error);
  }
  MountSysFS();
  if (!MakeDirectory("/dev", 0755)) {
    int Error = errno;
    FailWithErrorAndPark("mkdir /dev", Error);
  }
  if (mount("devtmpfs", "/dev", "devtmpfs", 0, "mode=0755") != 0 && errno != EBUSY) {
    int Error = errno;
    FailWithErrorAndPark("mount devtmpfs at /dev", Error);
  }
  if (!MakeDirectory("/dev/pts", 0755)) {
    int Error = errno;
    FailWithErrorAndPark("mkdir /dev/pts", Error);
  }
  if (mount("devpts", "/dev/pts", "devpts", 0, "mode=0620,ptmxmode=0666") != 0 && errno != EBUSY) {
    int Error = errno;
    FailWithErrorAndPark("mount devpts at /dev/pts", Error);
  }
  EnsureDevPTSLink();
  EnsureDevStandardLinks();
  MountDataExt4IfRequested();
  if (!MakeDirectory("/tmp", 01777)) {
    int Error = errno;
    FailWithErrorAndPark("mkdir /tmp", Error);
  }
  ConfigureLoopback();

  if (RunGuest(InterpreterPath, GuestPath, &GuestArguments, ExpectedOutput, ExpectedExit) != 0) {
    FailAndPark("internal child runner returned an unexpected status");
  }
  FreeGuestArguments(&GuestArguments);

  if (ExpectedExit == 7) {
    puts("FEX static PIE: exact guest output and exit status 7 verified");
  } else {
    printf("FEX guest: exact output and exit status %u verified\n", ExpectedExit);
  }
  puts("::vm-test::pass");
  fflush(stdout);
  Park();
}
