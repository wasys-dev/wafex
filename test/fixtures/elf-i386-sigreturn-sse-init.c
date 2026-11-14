// SPDX-License-Identifier: MIT
// Build with: cc -m32 -mavx -O2 -static -no-pie -Wl,--build-id=none
//   elf-i386-sigreturn-sse-init.c -o elf-i386-sigreturn-sse-init.elf
// Pass --sse to clear only XSTATE_BV.SSE, --sse-ymm to clear both header bits,
// or --sw-sse to remove SSE from the software feature mask. In the i386
// compatibility restore path, missing SSE in either mask initializes XMM and
// MXCSR while YMM high halves follow their independent feature bit.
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
  LEGACY_FPU_PREFIX_SIZE = 112,
  LEGACY_FPSTATE_SIZE = 624,
  XSTATE_HEADER_OFFSET = 624,
  YMMH_OFFSET = 688,
  MIN_XSTATE_SIZE = 512 + 64 + 256,
  INITIAL_MXCSR = 0x1fa0,
  DEFAULT_MXCSR = 0x1f80,
};

struct SwBytes32 {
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
static uint32_t FrameMXCSR;
static uint32_t MXCSRBeforeTGKILL;
static volatile sig_atomic_t HandlerStatus;
static volatile sig_atomic_t HandlerCount;
static volatile sig_atomic_t ClearYMM;
static volatile sig_atomic_t ClearSoftwareSSE;

_Static_assert(sizeof(struct SwBytes32) == 48, "i386 sw_reserved ABI size");
_Static_assert(LEGACY_FPSTATE_SIZE == 624, "i386 legacy fpstate size");
_Static_assert(XSTATE_HEADER_OFFSET == 624 && YMMH_OFFSET == 688, "i386 XSAVE offsets");
_Static_assert(sizeof(void*) == 4, "fixture must be i386");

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
  __builtin_memcpy(&FrameMXCSR, FPState + LEGACY_FPU_PREFIX_SIZE + 24, sizeof(FrameMXCSR));

  struct SwBytes32 SW;
  __builtin_memcpy(&SW, FPState + LEGACY_FPSTATE_SIZE - sizeof(SW), sizeof(SW));
  if (SW.magic1 != XSTATE_MAGIC1 || (SW.xfeatures & REQUIRED_FEATURES) != REQUIRED_FEATURES ||
      SW.xstate_size < MIN_XSTATE_SIZE || SW.xstate_size > SW.extended_size ||
      SW.extended_size < SW.xstate_size + sizeof(uint32_t)) {
    HandlerStatus = 3;
    return;
  }

  const uint32_t MarkerOffset = LEGACY_FPU_PREFIX_SIZE + SW.xstate_size;
  uint32_t Magic2 = 0;
  __builtin_memcpy(&Magic2, FPState + MarkerOffset, sizeof(Magic2));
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
    __builtin_memcpy(FPState + LEGACY_FPSTATE_SIZE - sizeof(SW), &SW, sizeof(SW));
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
  register long SyscallNumber __asm__("eax") = 270; // i386 __NR_tgkill
  __asm__ volatile("ldmxcsr %4\n\tstmxcsr %2\n\tvmovdqa %5, %%ymm0\n\tint $0x80\n\tvmovdqa %%ymm0, %0\n\tstmxcsr %1"
                   : "=m"(RestoredYMM), "=m"(RestoredMXCSR), "=m"(MXCSRBeforeTGKILL), "+a"(SyscallNumber)
                   : "m"(*(const uint32_t[]){INITIAL_MXCSR}), "m"(InitialYMM),
                     "b"(ProcessID), "c"(ThreadID), "d"((long)SIGUSR1)
                   : "cc", "memory", "ymm0");

  if (SyscallNumber != 0 || HandlerStatus != 0 || HandlerCount != 1) {
    return 3 + HandlerStatus;
  }
  if (MXCSRBeforeTGKILL != INITIAL_MXCSR || FrameMXCSR != INITIAL_MXCSR || RestoredMXCSR != DEFAULT_MXCSR) {
    char Diagnostic[64];
    const int Length = snprintf(Diagnostic, sizeof(Diagnostic), "mxcsr pre=%08x frame=%08x restore=%08x\n",
                                MXCSRBeforeTGKILL, FrameMXCSR, RestoredMXCSR);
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

  static const char SSEOnly[] = "I386_SIGRETURN_SSE_INIT_OK ymm=preserved\n";
  static const char SSEAndYMM[] = "I386_SIGRETURN_SSE_INIT_OK ymm=zeroed\n";
  const char* Output = ClearYMM ? SSEAndYMM : SSEOnly;
  const size_t OutputSize = ClearYMM ? sizeof(SSEAndYMM) - 1 : sizeof(SSEOnly) - 1;
  if (write(STDOUT_FILENO, Output, OutputSize) != (ssize_t)OutputSize) {
    return 9;
  }
  return 7;
}
