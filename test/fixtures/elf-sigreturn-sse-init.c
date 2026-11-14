// SPDX-License-Identifier: MIT
// Build with: cc -mavx -O2 -static -no-pie -Wl,--build-id=none
//   elf-sigreturn-sse-init.c -o elf-sigreturn-sse-init.elf
// Pass --sse to clear only XSTATE_BV.SSE, --sse-ymm to clear both header bits,
// or --sw-sse to remove SSE from the software feature mask. This distinguishes
// XMM init-state (both masks) from MXCSR restore behavior (software mask).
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
  XSTATE_MAGIC2 = 0x46505845,
  SSE_FEATURE = 1U << 1,
  YMM_FEATURE = 1U << 2,
  REQUIRED_FEATURES = SSE_FEATURE | YMM_FEATURE,
  XSTATE_HEADER_OFFSET = 512,
  MIN_XSTATE_SIZE = 512 + 64 + 256,
  INITIAL_MXCSR = 0x1fa0,
  DEFAULT_MXCSR = 0x1f80,
};

struct SwBytes64 {
  uint32_t magic1;
  uint32_t extended_size;
  uint64_t xfeatures;
  uint32_t xstate_size;
  uint32_t padding[7];
} __attribute__((packed));

static const uint8_t InitialYMM[32] __attribute__((aligned(32))) = {
  0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
  0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
  0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
  0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
};

static uint8_t RestoredYMM[32] __attribute__((aligned(32)));
static uint32_t RestoredMXCSR;
static volatile sig_atomic_t HandlerStatus;
static volatile sig_atomic_t HandlerCount;
static volatile sig_atomic_t ClearYMM;
static volatile sig_atomic_t ClearSoftwareSSE;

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

  struct SwBytes64 SW;
  __builtin_memcpy(&SW, FPState + 464, sizeof(SW));
  if (SW.magic1 != XSTATE_MAGIC1 || (SW.xfeatures & REQUIRED_FEATURES) != REQUIRED_FEATURES ||
      SW.xstate_size < MIN_XSTATE_SIZE || SW.xstate_size > SW.extended_size ||
      SW.extended_size < SW.xstate_size + sizeof(uint32_t)) {
    HandlerStatus = 3;
    return;
  }

  uint32_t Magic2 = 0;
  __builtin_memcpy(&Magic2, FPState + SW.xstate_size, sizeof(Magic2));
  if (Magic2 != XSTATE_MAGIC2) {
    HandlerStatus = 4;
    return;
  }

  uint64_t XStateBV = 0;
  __builtin_memcpy(&XStateBV, FPState + XSTATE_HEADER_OFFSET, sizeof(XStateBV));
  if ((XStateBV & REQUIRED_FEATURES) != REQUIRED_FEATURES) {
    HandlerStatus = 5;
    return;
  }

  if (!ClearSoftwareSSE) {
    XStateBV &= ~((uint64_t)SSE_FEATURE);
  }
  if (ClearYMM) {
    XStateBV &= ~((uint64_t)YMM_FEATURE);
  }
  __builtin_memcpy(FPState + XSTATE_HEADER_OFFSET, &XStateBV, sizeof(XStateBV));
  if (ClearSoftwareSSE) {
    SW.xfeatures &= ~((uint64_t)SSE_FEATURE);
    __builtin_memcpy(FPState + 464, &SW, sizeof(SW));
  }
  HandlerStatus = 0;
}

int main(int Argc, char** Argv) {
  if (Argc == 2 && strcmp(Argv[1], "--sse-ymm") == 0) {
    ClearYMM = 1;
  } else if (Argc == 2 && strcmp(Argv[1], "--sw-sse") == 0) {
    ClearSoftwareSSE = 1;
  } else if (Argc != 2 || strcmp(Argv[1], "--sse") != 0) {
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
  register long SyscallNumber __asm__("rax") = SYS_tgkill;
  __asm__ volatile("ldmxcsr %3\n\tvmovdqa %4, %%ymm0\n\tsyscall\n\tvmovdqa %%ymm0, %0\n\tstmxcsr %1"
                   : "=m"(RestoredYMM), "=m"(RestoredMXCSR), "+a"(SyscallNumber)
                   : "m"(*(const uint32_t[]){INITIAL_MXCSR}), "m"(InitialYMM),
                     "D"(ProcessID), "S"(ThreadID), "d"((long)SIGUSR1)
                   : "rcx", "r11", "cc", "memory", "ymm0");

  if (SyscallNumber != 0 || HandlerStatus != 0 || HandlerCount != 1) {
    return 3 + HandlerStatus;
  }
  const uint32_t ExpectedMXCSR = ClearSoftwareSSE ? DEFAULT_MXCSR : INITIAL_MXCSR;
  if (RestoredMXCSR != ExpectedMXCSR) {
    char Diagnostic[64];
    const int Length = snprintf(Diagnostic, sizeof(Diagnostic), "mxcsr=%08x\n", RestoredMXCSR);
    if (Length > 0 && Length < (int)sizeof(Diagnostic)) {
      const ssize_t Written = write(STDERR_FILENO, Diagnostic, (size_t)Length);
      (void)Written;
    }
    return 6;
  }
  for (unsigned I = 0; I < 16; ++I) {
    if (RestoredYMM[I] != 0) {
      return 7;
    }
    const uint8_t ExpectedHigh = ClearYMM ? 0 : InitialYMM[I + 16];
    if (RestoredYMM[I + 16] != ExpectedHigh) {
      return 8;
    }
  }

  static const char YMMPreserved[] = "SIGRETURN_SSE_INIT_OK ymm=preserved\n";
  static const char YMMZeroed[] = "SIGRETURN_SSE_INIT_OK ymm=zeroed\n";
  const char* Output = ClearYMM ? YMMZeroed : YMMPreserved;
  const size_t OutputSize = ClearYMM ? sizeof(YMMZeroed) - 1 : sizeof(YMMPreserved) - 1;
  if (write(STDOUT_FILENO, Output, OutputSize) != (ssize_t)OutputSize) {
    return 9;
  }
  return 7;
}
