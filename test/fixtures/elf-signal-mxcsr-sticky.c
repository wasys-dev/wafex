// SPDX-License-Identifier: MIT
// Native x86-64 reference for restoring MXCSR sticky bits edited in a signal
// ucontext. Build with:
//   cc -O2 -msse2 -static -no-pie -Wl,--build-id=none \
//     test/fixtures/elf-signal-mxcsr-sticky.c -o /tmp/elf-signal-mxcsr-sticky

#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <ucontext.h>

static volatile sig_atomic_t HandlerCount;
static volatile sig_atomic_t HandlerStatus;
static volatile uint32_t HandlerEntrySticky;

static uint32_t ReadMXCSR(void) {
  uint32_t Value;
  __asm__ volatile("stmxcsr %0" : "=m"(Value));
  return Value;
}

static void WriteMXCSR(uint32_t Value) {
  __asm__ volatile("ldmxcsr %0" : : "m"(Value));
}

static void SignalHandler(int Signal, siginfo_t* Info, void* RawContext) {
  (void)Info;
  if (Signal != SIGUSR1) {
    HandlerStatus = 1;
    return;
  }

  ucontext_t* const Context = (ucontext_t*)RawContext;
  if (!Context->uc_mcontext.fpregs) {
    HandlerStatus = 2;
    return;
  }

  uint32_t* const MXCSR = &Context->uc_mcontext.fpregs->mxcsr;
  HandlerEntrySticky = *MXCSR & 0x3fU;
  if ((HandlerEntrySticky & (1U << 3)) == 0 || (HandlerEntrySticky & (1U << 0)) != 0) {
    HandlerStatus = 3;
    return;
  }

  // Change which sticky flag is set. After sigreturn, IE must be present and
  // the pre-signal OE must be cleared.
  *MXCSR = (*MXCSR | (1U << 0)) & ~(1U << 3);
  ++HandlerCount;
}

int main(void) {
  const uint32_t OriginalMXCSR = ReadMXCSR();
  const uint32_t InitialMXCSR = (OriginalMXCSR & 0xffc0U) | (1U << 3);
  WriteMXCSR(InitialMXCSR);

  struct sigaction Action = {};
  sigemptyset(&Action.sa_mask);
  Action.sa_sigaction = SignalHandler;
  Action.sa_flags = SA_SIGINFO;
  if (sigaction(SIGUSR1, &Action, NULL) != 0) {
    WriteMXCSR(OriginalMXCSR);
    return 10;
  }
  if (raise(SIGUSR1) != 0) {
    WriteMXCSR(OriginalMXCSR);
    return 11;
  }

  const uint32_t RestoredMXCSR = ReadMXCSR();
  WriteMXCSR(OriginalMXCSR);
  if (HandlerStatus != 0 || HandlerCount != 1) {
    return 20 + HandlerStatus;
  }
  if ((RestoredMXCSR & 0x3fU) != (1U << 0)) {
    return 30;
  }

  printf("signal MXCSR sticky restore pass: handler=%02x restored=%02x\n",
         (unsigned)HandlerEntrySticky, (unsigned)(RestoredMXCSR & 0x3fU));
  return 0;
}
