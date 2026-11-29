// SPDX-License-Identifier: MIT
// Private binfmt_misc launcher for the Linux/Wasm FEX runtime tests.
// The ordinary launcher remains the default; an empty marker in the initramfs
// selects this kernel-managed interpreter path.
#define main LegacyLinuxFexLauncherMain
#include "../linux-fex-launch.c"
#undef main

static const char BinfmtMarkerPath[] = "/.fex-test-binfmt-misc";
static const char BinfmtMountPath[] = "/proc/sys/fs/binfmt_misc";
static const char BinfmtX86_64RulePath[] = "/proc/sys/fs/binfmt_misc/fex-x86_64";
static const char BinfmtI386RulePath[] = "/proc/sys/fs/binfmt_misc/fex-i386";
#ifdef FEX_TEST_GUEST_PATH
static char* const BinfmtArgv0 = DefaultGuestPath;
#else
static char BinfmtArgv0[] = "binfmt-custom-argv0";
#endif

static bool BinfmtMarkerEnabled(void) {
  struct stat LinkStatus;
  if (lstat(BinfmtMarkerPath, &LinkStatus) != 0) {
    if (errno == ENOENT) {
      return false;
    }
    FailWithErrorAndPark("inspect binfmt_misc marker", errno);
  }
  if (!S_ISREG(LinkStatus.st_mode)) {
    FailAndPark("binfmt_misc marker is not a regular file");
  }

  int MarkerFD = open(BinfmtMarkerPath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (MarkerFD == -1) {
    FailWithErrorAndPark("open binfmt_misc marker", errno);
  }
  struct stat OpenStatus;
  if (fstat(MarkerFD, &OpenStatus) != 0) {
    int Error = errno;
    close(MarkerFD);
    FailWithErrorAndPark("stat binfmt_misc marker", Error);
  }
  int CloseResult = close(MarkerFD);
  int CloseError = errno;
  if (CloseResult != 0) {
    FailWithErrorAndPark("close binfmt_misc marker", CloseError);
  }
  if (!S_ISREG(OpenStatus.st_mode) || OpenStatus.st_size != 0 || OpenStatus.st_dev != LinkStatus.st_dev ||
      OpenStatus.st_ino != LinkStatus.st_ino) {
    FailAndPark("binfmt_misc marker must be an empty regular file");
  }
  return true;
}

static size_t AppendEscapedBytes(char* Buffer, size_t Capacity, size_t Used, const uint8_t* Bytes, size_t Count) {
  for (size_t Index = 0; Index < Count; ++Index) {
    if (Used >= Capacity) {
      FailAndPark("binfmt_misc rule exceeds its buffer");
    }
    int Written = snprintf(Buffer + Used, Capacity - Used, "\\x%02x", (unsigned int)Bytes[Index]);
    if (Written < 0 || (size_t)Written >= Capacity - Used) {
      FailAndPark("could not format binfmt_misc rule");
    }
    Used += (size_t)Written;
  }
  return Used;
}

static void WriteBinfmtRegistration(const char* RegistrationName, const char* RulePath, const uint8_t Magic[20], const uint8_t Mask[20]) {
  static const char PrefixFormat[] = ":%s:M::";
  // Match the installed interpreter's fixed file lifetime across chroot.
  static const char InterpreterAndFlags[] = ":/FEX:OPF\n";
  char Registration[512];
  int PrefixLength = snprintf(Registration, sizeof(Registration), PrefixFormat, RegistrationName);
  if (PrefixLength < 0 || (size_t)PrefixLength >= sizeof(Registration)) {
    FailAndPark("binfmt_misc registration prefix exceeds its buffer");
  }
  size_t Used = (size_t)PrefixLength;
  Used = AppendEscapedBytes(Registration, sizeof(Registration), Used, Magic, 20);
  if (Used >= sizeof(Registration)) {
    FailAndPark("binfmt_misc registration exceeds its buffer");
  }
  Registration[Used++] = ':';
  Used = AppendEscapedBytes(Registration, sizeof(Registration), Used, Mask, 20);
  if (sizeof(InterpreterAndFlags) - 1 > sizeof(Registration) - Used) {
    FailAndPark("binfmt_misc registration exceeds its buffer");
  }
  memcpy(Registration + Used, InterpreterAndFlags, sizeof(InterpreterAndFlags) - 1);
  Used += sizeof(InterpreterAndFlags) - 1;

  int RegisterFD = open("/proc/sys/fs/binfmt_misc/register", O_WRONLY | O_CLOEXEC);
  if (RegisterFD == -1) {
    FailWithErrorAndPark("open binfmt_misc register", errno);
  }
  ssize_t Written;
  do {
    Written = write(RegisterFD, Registration, Used);
  } while (Written == -1 && errno == EINTR);
  if (Written == -1) {
    int Error = errno;
    close(RegisterFD);
    FailWithErrorAndPark("write binfmt_misc register", Error);
  }
  if ((size_t)Written != Used) {
    close(RegisterFD);
    FailAndPark("binfmt_misc registration write was incomplete");
  }
  if (close(RegisterFD) != 0) {
    FailWithErrorAndPark("close binfmt_misc register", errno);
  }

  struct stat RuleStatus;
  if (stat(RulePath, &RuleStatus) != 0) {
    FailWithErrorAndPark("verify binfmt_misc registration", errno);
  }
}

static void WriteBinfmtRegistrations(void) {
  // Match ELF64 little-endian x86-64 ET_EXEC and ET_DYN. The OSABI and padding
  // bytes are masked out. The e_type mask accepts both 2 and 3 only.
  static const uint8_t X86_64Magic[20] = {
    0x7f, 'E', 'L', 'F', 0x02, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x3e, 0x00,
  };
  static const uint8_t X86_64Mask[20] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0xff,
  };
  // Match ELF32 little-endian EM_386 ET_EXEC and ET_DYN with OSABI/padding
  // ignored and the same exact two-value e_type mask as the ELF64 rule.
  static const uint8_t I386Magic[20] = {
    0x7f, 'E', 'L', 'F', 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x03, 0x00,
  };
  static const uint8_t I386Mask[20] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0xff,
  };

  WriteBinfmtRegistration("fex-x86_64", BinfmtX86_64RulePath, X86_64Magic, X86_64Mask);
  WriteBinfmtRegistration("fex-i386", BinfmtI386RulePath, I386Magic, I386Mask);
}

static void MountBinfmtMisc(void) {
  if (!MakeDirectory(BinfmtMountPath, 0555)) {
    FailWithErrorAndPark("mkdir binfmt_misc mountpoint", errno);
  }
  if (mount("binfmt_misc", BinfmtMountPath, "binfmt_misc", 0, NULL) != 0) {
    FailWithErrorAndPark("mount binfmt_misc", errno);
  }
  WriteBinfmtRegistrations();
}

static void EnsureBinfmtDevFDLink(void) {
  static const char Target[] = "/proc/self/fd";
  static const char Path[] = "/dev/fd";
  if (symlink(Target, Path) == 0) {
    return;
  }
  int Error = errno;
  if (Error != EEXIST) {
    FailWithErrorAndPark("create /dev/fd alias", Error);
  }

  // Check the target text so children use their own descriptor directory.
  // An inode check here would also accept a link to the launcher's PID.
  char Existing[32];
  const ssize_t Length = readlink(Path, Existing, sizeof(Existing) - 1);
  if (Length == -1) {
    FailWithErrorAndPark("read existing /dev/fd alias", errno);
  }
  Existing[Length] = '\0';
  if (strcmp(Existing, Target) != 0 && strcmp(Existing, "../proc/self/fd") != 0) {
    FailAndPark("existing /dev/fd is not a process-relative alias");
  }
}

static int RunBinfmtGuest(char* GuestPath, const struct GuestArguments* GuestArguments,
                          const struct ExpectedOutput* ExpectedOutput, unsigned int ExpectedExit) {
  if (GuestArguments->Count > SIZE_MAX - 1 || GuestArguments->Count + 1 > SIZE_MAX / sizeof(char*)) {
    FailAndPark("guest argument vector exceeds the launcher size limit");
  }
  char** ChildArgv = calloc(GuestArguments->Count + 2, sizeof(char*));
  if (ChildArgv == NULL) {
    FailWithErrorAndPark("allocate binfmt guest argument vector", ENOMEM);
  }
  ChildArgv[0] = BinfmtArgv0;
  for (size_t Index = 0; Index < GuestArguments->Count; ++Index) {
    ChildArgv[Index + 1] = GuestArguments->Values[Index];
  }

  int PipeFD[2];
  if (pipe2(PipeFD, O_CLOEXEC) != 0) {
    int Error = errno;
    free(ChildArgv);
    FailWithErrorAndPark("pipe2 for binfmt guest", Error);
  }
  int ReadFlags = fcntl(PipeFD[0], F_GETFL);
  if (ReadFlags == -1 || fcntl(PipeFD[0], F_SETFL, ReadFlags | O_NONBLOCK) == -1) {
    int Error = errno;
    close(PipeFD[0]);
    close(PipeFD[1]);
    free(ChildArgv);
    FailWithErrorAndPark("set binfmt stdout pipe nonblocking", Error);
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
    SpawnError = posix_spawn(&Child, GuestPath, &Actions, NULL, ChildArgv, environ);
  }
  free(ChildArgv);
  if (ActionsInitialized) {
    int DestroyError = posix_spawn_file_actions_destroy(&Actions);
    if (DestroyError != 0) {
      fprintf(stderr, "binfmt launcher warning: destroy spawn actions failed: %s (error=%d)\n", strerror(DestroyError), DestroyError);
    }
  }
  close(PipeFD[1]);
  if (SpawnError != 0) {
    close(PipeFD[0]);
    FailWithErrorAndPark("posix_spawn x86 ELF through binfmt_misc", SpawnError);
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
      FailWithErrorAndPark("read binfmt guest stdout", ReadError);
    }
    if (PollError != 0) {
      FailWithErrorAndPark("poll binfmt guest stdout", PollError);
    }
    FailWithErrorAndPark("waitpid binfmt guest", WaitError);
  }
  if (ReadError != 0) {
    FailWithErrorAndPark("read binfmt guest stdout", ReadError);
  }
  if (!WIFEXITED(ChildStatus) || WEXITSTATUS(ChildStatus) != ExpectedExit) {
    if (WIFSIGNALED(ChildStatus)) {
      fprintf(stderr, "binfmt guest was killed by signal %d\n", WTERMSIG(ChildStatus));
    } else if (WIFEXITED(ChildStatus)) {
      fprintf(stderr, "binfmt guest exited with status %d; expected %u\n", WEXITSTATUS(ChildStatus), ExpectedExit);
    } else {
      fprintf(stderr, "binfmt guest did not exit normally (wait status=0x%x)\n", ChildStatus);
    }
    PrintCapturedOutput(Output);
    FailAndPark("binfmt guest did not return the expected exit status");
  }
  if (!OutputMatches(Output, ExpectedOutput)) {
    PrintCapturedOutput(Output);
    FailAndPark("binfmt guest stdout did not match the expected bytes");
  }
  return 0;
}

int main(int Argc, char** Argv) {
  if (!BinfmtMarkerEnabled()) {
    return LegacyLinuxFexLauncherMain(Argc, Argv);
  }

  if (Argc != 1) {
    FailAndPark("binfmt launcher does not accept init arguments");
  }
  char* GuestPath = DefaultGuestPath;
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
                                  &GuestArgumentsTooLarge, "/FEX", GuestPath)) {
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
  if (getenv("DISPLAY") == NULL) {
    (void)setenv("DISPLAY", ":0", 0);
  }
  if (getenv("WAYLAND_DISPLAY") == NULL) {
    (void)setenv("WAYLAND_DISPLAY", "wayland-0", 0);
  }
  if (getenv("XDG_RUNTIME_DIR") == NULL) {
    (void)setenv("XDG_RUNTIME_DIR", "/tmp", 0);
  }
  if (!GuestArgumentsFit(&GuestArguments, BinfmtArgv0, GuestPath)) {
    FailAndPark("guest argv and environment exceed ARG_MAX");
  }

  if (!MakeDirectory("/proc", 0555)) {
    FailWithErrorAndPark("mkdir /proc", errno);
  }
  if (mount("proc", "/proc", "proc", 0, NULL) != 0 && errno != EBUSY) {
    FailWithErrorAndPark("mount /proc", errno);
  }
  MountSysFS();
  MountBinfmtMisc();
  if (!MakeDirectory("/dev", 0755)) {
    FailWithErrorAndPark("mkdir /dev", errno);
  }
  if (mount("devtmpfs", "/dev", "devtmpfs", 0, "mode=0755") != 0 && errno != EBUSY) {
    FailWithErrorAndPark("mount devtmpfs at /dev", errno);
  }
  if (!MakeDirectory("/dev/pts", 0755)) {
    FailWithErrorAndPark("mkdir /dev/pts", errno);
  }
  if (mount("devpts", "/dev/pts", "devpts", 0, "mode=0620,ptmxmode=0666") != 0 && errno != EBUSY) {
    FailWithErrorAndPark("mount devpts at /dev/pts", errno);
  }
  EnsureDevPTSLink();
  EnsureBinfmtDevFDLink();
  MountDataExt4IfRequested();
  if (!MakeDirectory("/tmp", 01777)) {
    FailWithErrorAndPark("mkdir /tmp", errno);
  }
  ConfigureLoopback();

  if (RunBinfmtGuest(GuestPath, &GuestArguments, ExpectedOutput, ExpectedExit) != 0) {
    FailAndPark("binfmt guest runner returned an unexpected status");
  }
  FreeGuestArguments(&GuestArguments);
  puts("Linux binfmt_misc: x86 interpreter execution verified");
  puts("::vm-test::pass");
  fflush(stdout);
  Park();
}
