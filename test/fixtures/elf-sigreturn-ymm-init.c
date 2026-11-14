// SPDX-License-Identifier: MIT
// Build with: cc -mavx -O2 -static -no-pie -Wl,--build-id=none
//   elf-sigreturn-ymm-init.c -o elf-sigreturn-ymm-init.elf
// Default mode clears XSTATE_BV.YMM. Pass --legacy to clear magic1 in the same
// full-sized allocated signal frame and exercise the FX-only fallback.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

enum {
  XSTATE_MAGIC1 = 0x46505853,
  XSTATE_MAGIC2 = 0x46505845,
  YMM_FEATURE = 1U << 2,
  XSTATE_HEADER_OFFSET = 512,
  YMMH_OFFSET = 512 + 64,
  MIN_XSTATE_SIZE = 512 + 64 + 256,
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
static volatile sig_atomic_t HandlerStatus;
static volatile sig_atomic_t LegacyFallback;

static void SignalHandler(int Signal, siginfo_t* Info, void* OpaqueContext) {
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
  if (SW.magic1 != XSTATE_MAGIC1 || (SW.xfeatures & YMM_FEATURE) == 0 || SW.xstate_size < MIN_XSTATE_SIZE ||
      SW.extended_size < SW.xstate_size + sizeof(uint32_t)) {
    HandlerStatus = 3;
    return;
  }

  uint32_t Magic2 = 0;
  __builtin_memcpy(&Magic2, FPState + SW.extended_size - sizeof(Magic2), sizeof(Magic2));
  if (Magic2 != XSTATE_MAGIC2) {
    HandlerStatus = 4;
    return;
  }

  uint64_t XStateBV = 0;
  __builtin_memcpy(&XStateBV, FPState + XSTATE_HEADER_OFFSET, sizeof(XStateBV));
  if ((XStateBV & YMM_FEATURE) == 0) {
    HandlerStatus = 5;
    return;
  }

  if (LegacyFallback) {
    // Reuse this full-sized frame. The generic signal restore reads the AVX
    // storage unconditionally, so do not fabricate a short 512-byte frame.
    const uint32_t LegacyMagic = 0;
    __builtin_memcpy(FPState + 464, &LegacyMagic, sizeof(LegacyMagic));
    HandlerStatus = 0;
    return;
  }

  XStateBV &= ~((uint64_t)YMM_FEATURE);
  __builtin_memcpy(FPState + XSTATE_HEADER_OFFSET, &XStateBV, sizeof(XStateBV));
  HandlerStatus = 0;
}

int main(int Argc, char** Argv) {
  if (Argc > 2 || (Argc == 2 && strcmp(Argv[1], "--legacy") != 0)) {
    return 2;
  }
  LegacyFallback = Argc == 2;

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
  __asm__ volatile("vmovdqa %5, %%ymm0\n\tsyscall\n\tvmovdqa %%ymm0, %0"
                   : "=m"(RestoredYMM), "+a"(SyscallNumber)
                   : "D"(ProcessID), "S"(ThreadID), "d"((long)SIGUSR1), "m"(InitialYMM)
                   : "rcx", "r11", "cc", "memory", "ymm0");

  if (SyscallNumber != 0 || HandlerStatus != 0) {
    return 3 + HandlerStatus;
  }
  for (unsigned I = 0; I < 16; ++I) {
    if (RestoredYMM[I] != InitialYMM[I]) {
      return 8;
    }
    if (RestoredYMM[I + 16] != 0) {
      return 9;
    }
  }

  static const char Success[] = "SIGRETURN_YMM_INIT_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != sizeof(Success) - 1) {
    return 10;
  }
  return 7;
}
