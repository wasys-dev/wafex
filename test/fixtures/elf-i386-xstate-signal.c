// SPDX-License-Identifier: MIT
// Build with: cc -m32 -mavx -O2 -static -no-pie -Wl,--build-id=none
//   elf-i386-xstate-signal.c -o elf-i386-xstate-signal.elf
// Checks the Linux i386 signal-frame XSAVE offsets and the saved YMM0 high half.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <ucontext.h>
#include <unistd.h>

enum {
  I386_FP_XSTATE_MAGIC1 = 0x46505853,
  I386_FP_XSTATE_MAGIC2 = 0x46505845,
  XFEATURES_FP_SSE_YMM = 7,
  I386_LEGACY_PREFIX = 112,
  I386_XSAVE_BYTES = 832,
  I386_EXTENDED_BYTES = 948,
  I386_SW_RESERVED_OFFSET = 576,
  I386_XSTATE_HEADER_OFFSET = 624,
  I386_YMMH_OFFSET = 688,
  I386_MAGIC2_OFFSET = 944,
};

_Static_assert(I386_XSTATE_HEADER_OFFSET == I386_LEGACY_PREFIX + 512, "unexpected i386 XSAVE header offset");
_Static_assert(I386_YMMH_OFFSET == I386_LEGACY_PREFIX + 512 + 64, "unexpected i386 YMMH offset");
_Static_assert(I386_MAGIC2_OFFSET == I386_LEGACY_PREFIX + I386_XSAVE_BYTES, "unexpected i386 magic2 offset");
_Static_assert(I386_EXTENDED_BYTES == I386_LEGACY_PREFIX + I386_XSAVE_BYTES + sizeof(uint32_t), "unexpected i386 extended size");

struct SwBytes32 {
  uint32_t magic1;
  uint32_t extended_size;
  uint64_t xfeatures;
  uint32_t xstate_size;
  uint32_t padding[7];
} __attribute__((packed));

static const uint8_t ExpectedYMM0High[32] __attribute__((aligned(32))) = {
  0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
  0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
  0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
  0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
};

static volatile sig_atomic_t SignalStatus;
static volatile sig_atomic_t HandlerCount;

static void SignalHandler(int Signal, siginfo_t* Info, void* OpaqueContext) {
  ++HandlerCount;
  (void)Info;
  if (Signal != SIGUSR1 || OpaqueContext == 0) {
    SignalStatus = 1;
    return;
  }

  const ucontext_t* Context = (const ucontext_t*)OpaqueContext;
  const uint8_t* FPState = (const uint8_t*)Context->uc_mcontext.fpregs;
  if (FPState == 0) {
    SignalStatus = 2;
    return;
  }

  struct SwBytes32 SW;
  __builtin_memcpy(&SW, FPState + I386_SW_RESERVED_OFFSET, sizeof(SW));
  if (SW.magic1 != I386_FP_XSTATE_MAGIC1 || SW.extended_size != I386_EXTENDED_BYTES ||
      SW.xfeatures != XFEATURES_FP_SSE_YMM || SW.xstate_size != I386_XSAVE_BYTES) {
    SignalStatus = 3;
    return;
  }

  uint32_t Magic2 = 0;
  __builtin_memcpy(&Magic2, FPState + I386_MAGIC2_OFFSET, sizeof(Magic2));
  if (Magic2 != I386_FP_XSTATE_MAGIC2) {
    SignalStatus = 4;
    return;
  }

  uint64_t HeaderFeatures = 0;
  __builtin_memcpy(&HeaderFeatures, FPState + I386_XSTATE_HEADER_OFFSET, sizeof(HeaderFeatures));
  if (HeaderFeatures != XFEATURES_FP_SSE_YMM) {
    SignalStatus = 5;
    return;
  }

  for (unsigned I = 0; I < sizeof(SW.padding) / sizeof(SW.padding[0]); ++I) {
    if (SW.padding[I] != 0) {
      SignalStatus = 6;
      return;
    }
  }

  for (unsigned I = 0; I < 7; ++I) {
    uint64_t Reserved = 0;
    __builtin_memcpy(&Reserved, FPState + I386_XSTATE_HEADER_OFFSET + 8 + I * 8, sizeof(Reserved));
    if (Reserved != 0) {
      SignalStatus = 7;
      return;
    }
  }

  for (unsigned I = 0; I < 16; ++I) {
    if (FPState[I386_YMMH_OFFSET + I] != ExpectedYMM0High[I + 16]) {
      SignalStatus = 8;
      return;
    }
  }
  SignalStatus = 0;
}

int main(void) {
  struct sigaction Action = {0};
  Action.sa_sigaction = SignalHandler;
  Action.sa_flags = SA_SIGINFO;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGUSR1, &Action, 0) != 0) {
    return 2;
  }

  const long ProcessID = getpid();
  long KillResult = 37; // i386 __NR_kill
  __asm__ volatile("vmovdqa %3, %%ymm0\n\tint $0x80"
                   : "+a"(KillResult)
                   : "b"(ProcessID), "c"((long)SIGUSR1), "m"(ExpectedYMM0High)
                   : "cc", "memory", "ymm0");
  if (KillResult != 0 || SignalStatus != 0 || HandlerCount != 1) {
    char Diagnostic[128];
    const int DiagnosticLength = snprintf(Diagnostic, sizeof(Diagnostic),
                                          "i386 xstate signal failure: kill_eax=%ld status=%d handlers=%d\n",
                                          KillResult, (int)SignalStatus, (int)HandlerCount);
    if (DiagnosticLength > 0 && DiagnosticLength < (int)sizeof(Diagnostic)) {
      const ssize_t Written = write(STDERR_FILENO, Diagnostic, (size_t)DiagnosticLength);
      (void)Written;
    }
    return 3 + SignalStatus;
  }

  static const char Success[] = "I386_XSTATE_SIGNAL_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != sizeof(Success) - 1) {
    return 12;
  }
  return 7;
}
