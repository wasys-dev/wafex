// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <signal.h>
#include <stdint.h>
#include <ucontext.h>
#include <unistd.h>

extern const char fxtract_pending_second[];
static volatile uint16_t first_status;
static volatile sig_atomic_t handler_passed;

static void pending_handler(int signal_number, siginfo_t* info, void* opaque) {
  ucontext_t* context = opaque;
  struct _libc_fpstate* fp = context->uc_mcontext.fpregs;
  uint16_t live_status;
  __asm__ volatile("fnstsw %0" : "=m"(live_status));
  if (signal_number != SIGFPE || !info || info->si_code != FPE_FLTDIV ||
      live_status != 0 ||
      info->si_addr != fxtract_pending_second ||
      (uintptr_t)context->uc_mcontext.gregs[REG_RIP] != (uintptr_t)fxtract_pending_second ||
      !fp || (first_status & 0xbaff) != 0xb884 || (fp->swd & 0xbaff) != 0xb884 ||
      fp->_st[0].exponent != 0x8000 || fp->_st[0].significand[0] != 0 ||
      fp->_st[0].significand[1] != 0 || fp->_st[0].significand[2] != 0 ||
      fp->_st[0].significand[3] != 0) {
    _exit(1);
  }
  // Skip the two-byte second FXTRACT. Mask ZE and clear its pending summary,
  // while preserving the sticky ZE and unchanged source for sigreturn.
  context->uc_mcontext.gregs[REG_RIP] += 2;
  fp->cwd |= 4;
  fp->swd &= ~0x8080;
  handler_passed = 1;
}

__attribute__((noinline)) static int pending_extract(void) {
  const uint16_t control = 0x037b; // Mask every x87 exception except ZE.
  __asm__ volatile(
    "fninit\n\tfldz\n\tfchs\n\tfldcw %1\n\t"
    "fxtract\n\tfnstsw %0\n\t"
    ".global fxtract_pending_second\n"
    "fxtract_pending_second:\n\tfxtract"
    : "=m"(first_status) : "m"(control) : "memory", "st");
  uint16_t resumed_status;
  union { double number; uint64_t bits; } source;
  __asm__ volatile("fnstsw %0\n\tfnclex\n\tfstpl %1"
                   : "=m"(resumed_status), "=m"(source.number) : : "memory", "st");
  return handler_passed && (resumed_status & 0xbaff) == 0x3804 &&
    source.bits == UINT64_C(0x8000000000000000);
}

int main(void) {
  struct sigaction action = { .sa_sigaction = pending_handler, .sa_flags = SA_SIGINFO };
  if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGFPE, &action, NULL) != 0) return 4;
  if (!pending_extract()) return 3;
  static const char success[] = "X87_FXTRACT_PENDING_OK\n";
  if (write(STDOUT_FILENO, success, sizeof(success) - 1) != sizeof(success) - 1) return 2;
  return 7;
}
