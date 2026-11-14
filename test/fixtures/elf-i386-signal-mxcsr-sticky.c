// SPDX-License-Identifier: MIT
// Build with: cc -m32 -O0 -msse2 -static -no-pie -Wl,--build-id=none \
//   test/fixtures/elf-i386-signal-mxcsr-sticky.c -o /tmp/elf-i386-signal-mxcsr-sticky
// Checks that both i386 realtime and legacy sigreturn restore sticky MXCSR bits
// edited in the guest signal frame.

#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef SYS_signal
#define SYS_signal 48
#endif

enum {
  MXCSR_STICKY_MASK = 0x3f,
  MXCSR_OE = 1u << 3,
  MXCSR_IE = 1u << 0,
  I386_FPSTATE_MXCSR_OFFSET = 136,
};

struct I386LegacySigcontext {
  uint32_t regs[19];
  uint32_t fpstate;
  uint32_t oldmask;
  uint32_t cr2;
} __attribute__((packed));

struct I386LegacyFramePrefix {
  uint32_t restorer;
  int32_t signal;
  struct I386LegacySigcontext sc;
} __attribute__((packed));

_Static_assert(sizeof(struct I386LegacySigcontext) == 88, "unexpected i386 sigcontext size");
_Static_assert(offsetof(struct I386LegacySigcontext, fpstate) == 76, "unexpected i386 fpstate pointer offset");
_Static_assert(offsetof(struct I386LegacyFramePrefix, sc) + offsetof(struct I386LegacySigcontext, fpstate) == 84,
               "unexpected legacy i386 signal frame fpstate offset");

static volatile sig_atomic_t RTCount;
static volatile sig_atomic_t RTStatus;
static volatile sig_atomic_t LegacyCount;
static volatile sig_atomic_t LegacyStatus;

static uint32_t ReadMXCSR(void) {
  uint32_t Value;
  __asm__ volatile("stmxcsr %0" : "=m"(Value));
  return Value;
}

static void WriteMXCSR(uint32_t Value) {
  __asm__ volatile("ldmxcsr %0" : : "m"(Value));
}

static void SetInitialSticky(void) {
  WriteMXCSR((ReadMXCSR() & ~MXCSR_STICKY_MASK) | MXCSR_OE);
}

static uint32_t ReplaceSavedSticky(uint32_t MXCSR) {
  return (MXCSR & ~MXCSR_STICKY_MASK) | MXCSR_IE;
}

static void RealtimeHandler(int Signal, siginfo_t* Info, void* RawContext) {
  (void)Info;
  if (Signal != SIGUSR1 || !RawContext) {
    RTStatus = 1;
    return;
  }

  ucontext_t* const Context = (ucontext_t*)RawContext;
  if (!Context->uc_mcontext.fpregs) {
    RTStatus = 2;
    return;
  }

  uint8_t* const FPState = (uint8_t*)Context->uc_mcontext.fpregs;
  uint32_t MXCSR = 0;
  __builtin_memcpy(&MXCSR, FPState + I386_FPSTATE_MXCSR_OFFSET, sizeof(MXCSR));
  if ((MXCSR & MXCSR_STICKY_MASK) != MXCSR_OE) {
    RTStatus = 3;
    return;
  }
  MXCSR = ReplaceSavedSticky(MXCSR);
  __builtin_memcpy(FPState + I386_FPSTATE_MXCSR_OFFSET, &MXCSR, sizeof(MXCSR));
  ++RTCount;
}

__attribute__((noinline, optimize("O0"))) static void LegacyHandler(int Signal) {
  if (Signal != SIGUSR2) {
    LegacyStatus = 1;
    return;
  }

  // The old i386 signal ABI enters with the frame's pretcode at the return
  // slot and its signal argument immediately after it. Taking the argument's
  // address keeps this tied to the actual entry stack slot at -O0.
  const uint8_t* const SignalArgument = (const uint8_t*)&Signal;
  const uint8_t* const Frame = SignalArgument - offsetof(struct I386LegacyFramePrefix, signal);
  uint32_t FPStateAddress = 0;
  __builtin_memcpy(&FPStateAddress, Frame + offsetof(struct I386LegacyFramePrefix, sc) +
                                     offsetof(struct I386LegacySigcontext, fpstate), sizeof(FPStateAddress));
  if (!FPStateAddress) {
    LegacyStatus = 2;
    return;
  }

  uint32_t MXCSR = 0;
  __builtin_memcpy(&MXCSR, (const void*)(uintptr_t)(FPStateAddress + I386_FPSTATE_MXCSR_OFFSET), sizeof(MXCSR));
  if ((MXCSR & MXCSR_STICKY_MASK) != MXCSR_OE) {
    LegacyStatus = 3;
    return;
  }
  MXCSR = ReplaceSavedSticky(MXCSR);
  __builtin_memcpy((void*)(uintptr_t)(FPStateAddress + I386_FPSTATE_MXCSR_OFFSET), &MXCSR, sizeof(MXCSR));
  ++LegacyCount;
}

static int SendSignal(int Signal) {
  return kill(getpid(), Signal);
}

int main(void) {
  const uint32_t OriginalMXCSR = ReadMXCSR();

  struct sigaction RTAction = {0};
  RTAction.sa_sigaction = RealtimeHandler;
  RTAction.sa_flags = SA_SIGINFO;
  sigemptyset(&RTAction.sa_mask);
  if (sigaction(SIGUSR1, &RTAction, 0) != 0) {
    return 10;
  }
  SetInitialSticky();
  if (SendSignal(SIGUSR1) != 0) {
    WriteMXCSR(OriginalMXCSR);
    return 11;
  }
  const uint32_t RTRestored = ReadMXCSR();
  if (RTStatus != 0 || RTCount != 1 || (RTRestored & MXCSR_STICKY_MASK) != MXCSR_IE) {
    WriteMXCSR(OriginalMXCSR);
    return 20 + RTStatus;
  }

  // SYS_signal selects the old non-RT i386 signal-frame ABI on native Linux.
  // The guest runtime's signal() entry constructs the same legacy frame.
  if (syscall(SYS_signal, SIGUSR2, LegacyHandler) < 0) {
    WriteMXCSR(OriginalMXCSR);
    return 30;
  }
  SetInitialSticky();
  if (SendSignal(SIGUSR2) != 0) {
    WriteMXCSR(OriginalMXCSR);
    return 31;
  }
  const uint32_t LegacyRestored = ReadMXCSR();
  WriteMXCSR(OriginalMXCSR);
  if (LegacyStatus != 0 || LegacyCount != 1 || (LegacyRestored & MXCSR_STICKY_MASK) != MXCSR_IE) {
    return 40 + LegacyStatus;
  }

  static const char Success[] = "I386_SIGNAL_MXCSR_STICKY_OK rt=08/01 legacy=08/01\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != sizeof(Success) - 1) {
    return 50;
  }
  return 7;
}
