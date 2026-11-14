// SPDX-License-Identifier: MIT
// Build with: cc -O2 -static -no-pie -Wl,--build-id=none
//   test/fixtures/elf-x87-control-word-sigreturn.c -o elf-x87-control-word-sigreturn
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

static volatile sig_atomic_t HandlerCount;
static volatile sig_atomic_t HandlerStatus;
static volatile sig_atomic_t RequestedControlWord;
static volatile sig_atomic_t FrameControlWord;

static void SignalHandler(int Signal, siginfo_t* Info, void* OpaqueContext) {
  ++HandlerCount;
  (void)Info;
  if (Signal != SIGUSR1 || OpaqueContext == 0) {
    HandlerStatus = 1;
    return;
  }

  ucontext_t* Context = OpaqueContext;
  if (Context->uc_mcontext.fpregs == 0) {
    HandlerStatus = 2;
    return;
  }

  Context->uc_mcontext.fpregs->cwd = (uint16_t)RequestedControlWord;
  FrameControlWord = Context->uc_mcontext.fpregs->cwd;
}

static uint16_t ReadControlWord(void) {
  uint16_t Value;
  __asm__ volatile("fnstcw %0" : "=m"(Value));
  return Value;
}

int main(void) {
  struct sigaction Action = {0};
  Action.sa_sigaction = SignalHandler;
  Action.sa_flags = SA_SIGINFO;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGUSR1, &Action, 0) != 0) {
    return 2;
  }

  const uint16_t Inputs[] = {0x0000, 0xffff, 0x0300, 0x037f};
  const uint16_t Expected[] = {0x0040, 0x1f7f, 0x0340, 0x037f};
  const long ProcessID = syscall(SYS_getpid);
  const long ThreadID = syscall(SYS_gettid);
  for (unsigned I = 0; I < sizeof(Inputs) / sizeof(Inputs[0]); ++I) {
    RequestedControlWord = Inputs[I];
    const int PreviousCount = HandlerCount;
    const long Result = syscall(SYS_tgkill, ProcessID, ThreadID, SIGUSR1);
    if (Result != 0 || HandlerStatus != 0 || HandlerCount != PreviousCount + 1 ||
        FrameControlWord != Inputs[I] || ReadControlWord() != Expected[I]) {
      const int Length = dprintf(STDERR_FILENO, "sigreturn input=%04x frame=%04x output=%04x handlers=%d status=%d\n",
                                 Inputs[I], (unsigned)FrameControlWord, ReadControlWord(), (int)HandlerCount,
                                 (int)HandlerStatus);
      (void)Length;
      return 3;
    }
  }

  static const char Output[] = "X87_CONTROL_WORD_SIGRETURN_OK\n";
  if (write(STDOUT_FILENO, Output, sizeof(Output) - 1) != (ssize_t)(sizeof(Output) - 1)) {
    return 4;
  }
  return 7;
}
