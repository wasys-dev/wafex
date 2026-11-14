// SPDX-License-Identifier: MIT
// Build with: cc -m32 -mavx -O2 -static -no-pie -Wl,--build-id=none
//   -I/usr/include/x86_64-linux-gnu elf-i386-sigreturn-x87-init.c -o elf-i386-sigreturn-x87-init.elf
// --fp-header clears XSTATE_BV.FP only; --fp-sw clears the software FP mask
// only; --fp-both clears both. The extended frame remains otherwise valid.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

enum {
  XSTATE_MAGIC1 = 0x46505853,
  FP_FEATURE = 1U << 0,
  LEGACY_FPSTATE_SIZE = 624,
  XSTATE_HEADER_OFFSET = 624,
  MIN_XSTATE_SIZE = 512 + 64,
  INITIAL_FCW = 0x077f,
  DEFAULT_FCW = 0x037f,
};

struct SwBytes32 {
  uint32_t magic1;
  uint32_t extended_size;
  uint64_t xfeatures;
  uint32_t xstate_size;
  uint32_t padding[7];
} __attribute__((packed));

struct FXStateImage {
  uint8_t bytes[512];
} __attribute__((aligned(16)));

static struct FXStateImage BeforeState;
static struct FXStateImage AfterState;
static volatile sig_atomic_t HandlerStatus;
static volatile sig_atomic_t HandlerCount;
static volatile sig_atomic_t ClearHeaderFP;
static volatile sig_atomic_t ClearSoftwareFP;
static uint16_t FrameFCW;
static uint16_t FrameFSW;
static uint16_t FrameFTW;

_Static_assert(sizeof(void*) == 4, "fixture must be i386");
_Static_assert(sizeof(struct SwBytes32) == 48, "i386 software bytes ABI");

static uint8_t Read8(const struct FXStateImage* State, unsigned Offset) {
  return State->bytes[Offset];
}

static uint16_t Read16(const struct FXStateImage* State, unsigned Offset) {
  uint16_t Value;
  __builtin_memcpy(&Value, State->bytes + Offset, sizeof(Value));
  return Value;
}

static void SignalHandler(int Signal, siginfo_t* Info, void* OpaqueContext) {
  ++HandlerCount;
  (void)Info;
  if (Signal != SIGUSR1 || OpaqueContext == 0) {
    HandlerStatus = 1;
    return;
  }

  ucontext_t* Context = (ucontext_t*)OpaqueContext;
  uint8_t* FPState = (uint8_t*)Context->uc_mcontext.fpregs;
  if (FPState == 0) {
    HandlerStatus = 2;
    return;
  }

  struct SwBytes32 SW;
  __builtin_memcpy(&SW, FPState + LEGACY_FPSTATE_SIZE - sizeof(SW), sizeof(SW));
  uint64_t XStateBV;
  __builtin_memcpy(&XStateBV, FPState + XSTATE_HEADER_OFFSET, sizeof(XStateBV));
  if (SW.magic1 != XSTATE_MAGIC1 || SW.xstate_size < MIN_XSTATE_SIZE || SW.xstate_size > SW.extended_size ||
      (SW.xfeatures & FP_FEATURE) == 0 || (XStateBV & FP_FEATURE) == 0) {
    HandlerStatus = 3;
    return;
  }

  uint32_t FCW32;
  uint32_t FSW32;
  uint32_t FTW32;
  __builtin_memcpy(&FCW32, FPState, sizeof(FCW32));
  __builtin_memcpy(&FSW32, FPState + 4, sizeof(FSW32));
  __builtin_memcpy(&FTW32, FPState + 8, sizeof(FTW32));
  FrameFCW = (uint16_t)FCW32;
  FrameFSW = (uint16_t)FSW32;
  FrameFTW = (uint16_t)FTW32;
  if (ClearHeaderFP) {
    XStateBV &= ~((uint64_t)FP_FEATURE);
    __builtin_memcpy(FPState + XSTATE_HEADER_OFFSET, &XStateBV, sizeof(XStateBV));
  }
  if (ClearSoftwareFP) {
    SW.xfeatures &= ~((uint64_t)FP_FEATURE);
    __builtin_memcpy(FPState + LEGACY_FPSTATE_SIZE - sizeof(SW), &SW, sizeof(SW));
  }
  HandlerStatus = 0;
}

int main(int Argc, char** Argv) {
  if (Argc != 2) {
    return 2;
  } else if (strcmp(Argv[1], "--fp-header") == 0) {
    ClearHeaderFP = 1;
  } else if (strcmp(Argv[1], "--fp-sw") == 0) {
    ClearSoftwareFP = 1;
  } else if (strcmp(Argv[1], "--fp-both") == 0) {
    ClearHeaderFP = 1;
    ClearSoftwareFP = 1;
  } else {
    return 2;
  }

  struct sigaction Action = {0};
  Action.sa_sigaction = SignalHandler;
  Action.sa_flags = SA_SIGINFO;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGUSR1, &Action, 0) != 0) {
    return 2;
  }

  const long ProcessID = syscall(SYS_getpid);
  const long ThreadID = syscall(SYS_gettid);
  register long SyscallNumber __asm__("eax") = 270; // i386 __NR_tgkill
  const uint16_t NonDefaultFCW = INITIAL_FCW;
  __asm__ volatile("fninit\n\tfldcw %3\n\tfld1\n\tfldz\n\tfcom %%st(1)\n\tfxsave %0\n\tint $0x80\n\tfxsave %1"
                   : "=m"(BeforeState), "=m"(AfterState), "+a"(SyscallNumber)
                   : "m"(NonDefaultFCW), "b"(ProcessID), "c"(ThreadID), "d"((long)SIGUSR1)
                   : "cc", "memory");

  if (SyscallNumber != 0 || HandlerStatus != 0 || HandlerCount != 1) {
    return 3 + HandlerStatus;
  }
  const uint16_t BeforeFSW = Read16(&BeforeState, 2);
  if (Read16(&BeforeState, 0) != INITIAL_FCW || Read8(&BeforeState, 4) == 0 ||
      ((BeforeFSW >> 11) & 7) == 0 || (BeforeFSW & (1U << 8)) == 0 ||
      FrameFCW != INITIAL_FCW || FrameFTW == 0 || ((FrameFSW >> 11) & 7) == 0) {
    return 5;
  }

  if (Read16(&AfterState, 0) != DEFAULT_FCW || Read16(&AfterState, 2) != 0 || Read8(&AfterState, 4) != 0) {
    const int Length = dprintf(STDERR_FILENO, "i386 x87 cw=%04x sw=%04x ftw=%02x\n", Read16(&AfterState, 0),
                               Read16(&AfterState, 2), Read8(&AfterState, 4));
    (void)Length;
    return 6;
  }

  static const char Output[] = "I386_SIGRETURN_X87_INIT_OK\n";
  if (write(STDOUT_FILENO, Output, sizeof(Output) - 1) != (ssize_t)(sizeof(Output) - 1)) {
    return 8;
  }
  return 7;
}
