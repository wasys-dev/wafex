// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

extern const char fistp_origin_wait[];
static volatile sig_atomic_t variant;
static volatile uint16_t initial_status, produced_status;
static volatile struct {
  uint32_t before, result, after;
} destination = { 0xa5a5a5a5, 0xa5a5a5a5, 0xa5a5a5a5 };

static void origin_handler(int number, siginfo_t* info, void* opaque) {
  const ucontext_t* context = opaque;
  const struct _libc_fpstate* fp = context->uc_mcontext.fpregs;
  const int precision = variant == 2;
  const uint16_t expected_status = precision ? 0x82a0 : 0xb881;
  if (number != SIGFPE || !info || info->si_code != (precision ? FPE_FLTRES : FPE_FLTINV) ||
      info->si_addr != fistp_origin_wait ||
      (uintptr_t)context->uc_mcontext.gregs[REG_RIP] != (uintptr_t)fistp_origin_wait ||
      !fp || (initial_status & 0xbaff) != 0x3800 ||
      (produced_status & 0xbaff) != expected_status || (fp->swd & 0xbaff) != expected_status ||
      destination.before != 0xa5a5a5a5 || destination.after != 0xa5a5a5a5) _exit(1);
  if (precision) {
    // Native FISTP commits the rounded integer and pops before reporting PE.
    // C1 records rounding upward; the now-empty stack has TOP0.
    if (destination.result != 2 || fp->ftw != 0) _exit(2);
  } else {
    // Unmasked invalid does not commit the store/pop or alter the raw source.
    const uint16_t high = variant == 0 ? 0xc000 : 0x8000;
    const uint16_t low = variant == 0 ? 0x0123 : 0;
    if (destination.result != 0xa5a5a5a5 || fp->ftw != 0x80 ||
        fp->_st[0].exponent != 0x7fff || fp->_st[0].significand[0] != low ||
        fp->_st[0].significand[1] != 0 || fp->_st[0].significand[2] != 0 ||
        fp->_st[0].significand[3] != high) _exit(3);
  }
  static const char success[] = "X87_FISTP_ORIGIN_OK\n";
  if (write(STDOUT_FILENO, success, sizeof(success) - 1) != sizeof(success) - 1) _exit(4);
  _exit(7);
}

__attribute__((noinline, noreturn)) static void produce_exception(void) {
  unsigned char image[108] __attribute__((aligned(16)));
  __asm__ volatile("fninit\n\tfld1\n\tfnsave %0" : "=m"(image) : : "memory", "st");
  const uint64_t significand = variant == 0 ? UINT64_C(0xc000000000000123) :
    variant == 1 ? UINT64_C(0x8000000000000000) : UINT64_C(0xc000000000000000);
  const uint16_t exponent = variant == 2 ? 0x3fff : 0x7fff;
  const uint16_t control = variant == 2 ? 0x035f : 0x037e;
  // Input construction must retain exact f80 bytes even in reduced mode.
  memcpy(image + 28, &significand, sizeof(significand));
  memcpy(image + 36, &exponent, sizeof(exponent));
  memcpy(image, &control, sizeof(control));
  __asm__ volatile(
    "frstor %3\n\tfnstsw %0\n\tfistpl %1\n\tfnstsw %2\n"
    ".global fistp_origin_wait\n"
    "fistp_origin_wait:\n\t.byte 0x9b"
    : "=m"(initial_status), "=m"(destination.result), "=m"(produced_status)
    : "m"(image) : "memory", "st");
  _exit(5);
}

int main(int argc, char** argv) {
  if (argc != 2) return 6;
  if (!strcmp(argv[1], "qnan")) variant = 0;
  else if (!strcmp(argv[1], "infinity")) variant = 1;
  else if (!strcmp(argv[1], "inexact")) variant = 2;
  else return 6;
  struct sigaction action = { .sa_sigaction = origin_handler, .sa_flags = SA_SIGINFO };
  if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGFPE, &action, NULL) != 0) return 6;
  produce_exception();
}
