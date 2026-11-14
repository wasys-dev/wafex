// SPDX-License-Identifier: MIT
// Build with: cc -m32 -mavx -O2 -static -no-pie -Wl,--build-id=none
//   elf-i386-sigreturn-ymm-init.c -o elf-i386-sigreturn-ymm-init.elf
// A native reference build on kernels that expose more XSAVE components may
// add -DNATIVE_EXTENDED_XSTATE_REFERENCE to accept their larger host frame.
// Default mode clears XSTATE_BV.YMM. Pass --legacy to clear magic1 in the same
// full-sized signal frame and exercise the i386 FX-only fallback.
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
  LEGACY_FPU_PREFIX_SIZE = 112,
  LEGACY_FX_STATE_SIZE = 512,
  LEGACY_FPSTATE_SIZE = 624,
  XSTATE_HEADER_OFFSET = 624,
  YMMH_OFFSET = 688,
  XSTATE_SIZE = 832,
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
static volatile sig_atomic_t HandlerStatus;
static volatile sig_atomic_t LegacyFallback;

_Static_assert(sizeof(struct SwBytes32) == 48, "i386 sw_reserved ABI size");
_Static_assert(LEGACY_FPU_PREFIX_SIZE + LEGACY_FX_STATE_SIZE == LEGACY_FPSTATE_SIZE, "i386 FX state offset");
_Static_assert(YMMH_OFFSET == XSTATE_HEADER_OFFSET + 64, "i386 YMMH offset");
_Static_assert(LEGACY_FPSTATE_SIZE == 624, "i386 fpstate size");
_Static_assert(XSTATE_HEADER_OFFSET == 624 && YMMH_OFFSET == 688, "i386 XSAVE offsets");
_Static_assert(XSTATE_SIZE == 832, "i386 xstate size excludes legacy prefix");
_Static_assert(sizeof(void*) == 4, "fixture must be i386");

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

  struct SwBytes32 SW;
  __builtin_memcpy(&SW, FPState + LEGACY_FPSTATE_SIZE - sizeof(SW), sizeof(SW));
  if (SW.magic1 != XSTATE_MAGIC1 || (SW.xfeatures & YMM_FEATURE) == 0) {
    HandlerStatus = 3;
    return;
  }
#if defined(NATIVE_EXTENDED_XSTATE_REFERENCE)
  if (SW.xstate_size < XSTATE_SIZE ||
      SW.extended_size != LEGACY_FPU_PREFIX_SIZE + SW.xstate_size + sizeof(uint32_t)) {
    HandlerStatus = 3;
    return;
  }
#else
  if (SW.xfeatures != 7 || SW.xstate_size != XSTATE_SIZE || SW.extended_size != 948) {
    HandlerStatus = 3;
    return;
  }
#endif

  const uint32_t MarkerOffset = LEGACY_FPU_PREFIX_SIZE + SW.xstate_size;
  uint32_t Magic2 = 0;
  __builtin_memcpy(&Magic2, FPState + MarkerOffset, sizeof(Magic2));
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
    // Reuse this full-sized frame. Generic restore reads the AVX storage
    // unconditionally, so do not fabricate a shorter legacy frame.
    const uint32_t LegacyMagic = 0;
    __builtin_memcpy(FPState + LEGACY_FPSTATE_SIZE - sizeof(SW), &LegacyMagic, sizeof(LegacyMagic));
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
  register long SyscallNumber __asm__("eax") = 270; // i386 __NR_tgkill
  __asm__ volatile("vmovdqa %5, %%ymm0\n\tint $0x80\n\tvmovdqa %%ymm0, %0"
                   : "=m"(RestoredYMM), "+a"(SyscallNumber)
                   : "b"(ProcessID), "c"(ThreadID), "d"((long)SIGUSR1), "m"(InitialYMM)
                   : "cc", "memory", "ymm0");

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

  static const char Success[] = "I386_SIGRETURN_YMM_INIT_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != sizeof(Success) - 1) {
    return 10;
  }
  return 7;
}
