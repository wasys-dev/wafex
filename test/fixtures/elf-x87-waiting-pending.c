// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

extern const char x87_pending_fwait[], x87_pending_fwait_end[];
extern const char x87_pending_fstp[], x87_pending_fstp_end[];
extern const char x87_pending_fistp[], x87_pending_fistp_end[];
static const char* const instructions[] = { x87_pending_fwait, x87_pending_fstp, x87_pending_fistp };
static const char* const ends[] = { x87_pending_fwait_end, x87_pending_fstp_end, x87_pending_fistp_end };
static volatile sig_atomic_t variant, delivered;
static volatile uint16_t first_status;
static volatile uint16_t cleared_control;
static volatile unsigned char destination[16];

static int unchanged_memory(void) {
  for (unsigned i = 0; i < sizeof(destination); ++i) if (destination[i] != 0xa5) return 0;
  return 1;
}

static void pending_handler(int number, siginfo_t* info, void* opaque) {
  ucontext_t* context = opaque;
  struct _libc_fpstate* fp = context->uc_mcontext.fpregs;
  uint16_t live;
  __asm__ volatile("fnstsw %0" : "=m"(live));
  const unsigned selected = (unsigned)variant;
  if (selected > 2 || number != SIGFPE || !info || info->si_code != FPE_FLTDIV ||
      info->si_addr != instructions[selected] ||
      (uintptr_t)context->uc_mcontext.gregs[REG_RIP] != (uintptr_t)instructions[selected] ||
      live != 0 || !fp || (first_status & 0xbaff) != 0xb884 || (fp->swd & 0xbaff) != 0xb884 ||
      fp->_st[0].exponent != 0x8000 || fp->_st[0].significand[0] != 0 ||
      fp->_st[0].significand[1] != 0 || fp->_st[0].significand[2] != 0 ||
      fp->_st[0].significand[3] != 0 || !unchanged_memory() || delivered) _exit(1);
  const uintptr_t length = (uintptr_t)ends[selected] - (uintptr_t)instructions[selected];
  if (length != (selected == 0 ? 1u : 2u)) _exit(2);
  context->uc_mcontext.gregs[REG_RIP] += length;
  fp->cwd |= 4;
  fp->swd &= ~0x8080;
  delivered = 1;
}

__attribute__((noinline)) static void wait_for_pending(void) {
  const uint16_t control = 0x037b;
  __asm__ volatile("fninit\n\tfldz\n\tfchs\n\tfldcw %1\n\tfxtract\n\tfnstsw %0"
                   : "=m"(first_status) : "m"(control) : "memory", "st");
  if (variant == 3) {
    // Neither FNSTSW above nor FNCLEX waits on the pending exception. After
    // clearing it, the ordinary waiting FSTCW must complete without SIGFPE.
    __asm__ volatile("fnclex\n\tfstcw %0" : "=m"(cleared_control) : : "memory");
  } else if (variant == 0) {
    __asm__ volatile(".global x87_pending_fwait, x87_pending_fwait_end\n"
                     "x87_pending_fwait:\n\t.byte 0x9b\n"
                     "x87_pending_fwait_end:" : : : "memory");
  } else if (variant == 1) {
    __asm__ volatile(".global x87_pending_fstp, x87_pending_fstp_end\n"
                     "x87_pending_fstp:\n\tfstpt (%%rax)\n"
                     "x87_pending_fstp_end:" : : "a"(destination) : "memory", "st");
  } else {
    __asm__ volatile(".global x87_pending_fistp, x87_pending_fistp_end\n"
                     "x87_pending_fistp:\n\tfistpq (%%rax)\n"
                     "x87_pending_fistp_end:" : : "a"(destination) : "memory", "st");
  }
}

int main(int argc, char** argv) {
  if (argc != 2) return 4;
  if (!strcmp(argv[1], "fwait")) variant = 0;
  else if (!strcmp(argv[1], "fstp")) variant = 1;
  else if (!strcmp(argv[1], "fistp")) variant = 2;
  else if (!strcmp(argv[1], "fnclex")) variant = 3;
  else return 4;
  for (unsigned i = 0; i < sizeof(destination); ++i) destination[i] = 0xa5;
  struct sigaction action = { .sa_sigaction = pending_handler, .sa_flags = SA_SIGINFO };
  if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGFPE, &action, NULL) != 0) return 5;
  wait_for_pending();
  uint16_t restored;
  union { double number; uint64_t bits; } source;
  __asm__ volatile("fnstsw %0\n\tfnclex\n\tfstpl %1"
                   : "=m"(restored), "=m"(source.number) : : "memory", "st");
  const int no_wait_control = variant == 3;
  if ((first_status & 0xbaff) != 0xb884 || delivered != !no_wait_control ||
      (no_wait_control && cleared_control != 0x037b) ||
      (restored & 0xbaff) != (no_wait_control ? 0x3800 : 0x3804) ||
      source.bits != UINT64_C(0x8000000000000000) || !unchanged_memory()) return 3;
  printf("X87_WAITING_PENDING_OK %s\n", argv[1]);
  return 7;
}
