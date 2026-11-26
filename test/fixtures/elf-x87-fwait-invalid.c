// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

enum { Invalid = 1, ErrorSummary = 1 << 7, Busy = 1 << 15 };

extern const char FWAITFaultIP[];
static volatile sig_atomic_t HandlerCount;

static void HandleFPE(int Signal, siginfo_t* Info, void* OpaqueContext) {
  if (Signal != SIGFPE || Info->si_code != FPE_FLTINV || Info->si_addr != FWAITFaultIP || HandlerCount != 0) {
    _exit(10);
  }
  ucontext_t* Context = OpaqueContext;
  if (Context->uc_mcontext.gregs[REG_RIP] != (greg_t)(uintptr_t)FWAITFaultIP ||
      Context->uc_mcontext.gregs[REG_TRAPNO] != 16 || Context->uc_mcontext.gregs[REG_ERR] != 0) {
    _exit(11);
  }
  fpregset_t Saved = Context->uc_mcontext.fpregs;
  if (!Saved || !(Saved->swd & Invalid) || (Saved->cwd & Invalid)) {
    _exit(12);
  }
  // Resume the same FWAIT after removing the pending exception.
  Saved->swd &= ~(Invalid | ErrorSummary | Busy);
  ++HandlerCount;
}

static void LoadEnvironment(int Pending, int Masked) {
  uint16_t Environment[14];
  __asm__ volatile("fnstenv %0" : "=m"(Environment));
  Environment[0] = (Environment[0] & ~Invalid) | (Masked ? Invalid : 0);
  Environment[2] = (Environment[2] & ~(Invalid | ErrorSummary | Busy)) | (Pending ? Invalid : 0);
  __asm__ volatile("fldenv %0" : : "m"(Environment) : "memory");
}

int main(void) {
  struct sigaction Action = {0};
  Action.sa_flags = SA_SIGINFO;
  Action.sa_sigaction = HandleFPE;
  if (sigemptyset(&Action.sa_mask) != 0 || sigaction(SIGFPE, &Action, 0) != 0) {
    return 1;
  }

  __asm__ volatile("fninit");
  LoadEnvironment(1, 1);
  __asm__ volatile("fwait");
  uint16_t Status;
  __asm__ volatile("fnstsw %0" : "=m"(Status));
  if (HandlerCount != 0 || !(Status & Invalid)) {
    return 2;
  }

  LoadEnvironment(0, 0);
  __asm__ volatile("fwait");
  if (HandlerCount != 0) {
    return 3;
  }

  const long double Expected = -2.5L;
  __asm__ volatile("fldt %0" : : "m"(Expected) : "st");
  LoadEnvironment(1, 0);
  __asm__ volatile(".globl FWAITFaultIP\nFWAITFaultIP:\n\tfwait" : : : "memory");
  __asm__ volatile("fnstsw %0" : "=m"(Status));
  if (HandlerCount != 1 || (Status & Invalid)) {
    return 4;
  }

  long double Actual;
  __asm__ volatile("fstpt %0" : "=m"(Actual) : : "st");
  if (memcmp(&Actual, &Expected, 10) != 0) {
    return 5;
  }

  static const char Output[] = "X87_FWAIT_INVALID_OK\n";
  if (write(STDOUT_FILENO, Output, sizeof(Output) - 1) != (ssize_t)(sizeof(Output) - 1)) {
    return 6;
  }
  return 7;
}
