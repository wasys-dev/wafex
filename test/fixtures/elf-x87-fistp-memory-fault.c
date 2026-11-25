// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

extern const char fistp_memory_fault_instruction[];
extern const char fistp_memory_fault_wait[];
static volatile sig_atomic_t variant;
static volatile uint16_t initial_status;
static volatile uint32_t* page;

static void fault_handler(int number, siginfo_t* info, void* opaque) {
  const ucontext_t* context = opaque;
  const struct _libc_fpstate* fp = context->uc_mcontext.fpregs;
  const uint16_t exponent = variant == 1 ? 0x7fff : 0x3fff;
  const uint16_t high = variant == 0 ? 0x8000 : 0xc000;
  const uint16_t low = variant == 1 ? 0x0123 : 0;
  // Native CPUs differ on whether unmasked invalid with no store checks this
  // read-only destination. Accept only the two fully observed alternatives,
  // not a mixture of their fault locations or architectural effects.
  const int invalid_no_store = variant == 1 && number == SIGFPE && info && info->si_code == FPE_FLTINV;
  const void* address = invalid_no_store ? (const void*)fistp_memory_fault_wait : (const void*)(page + 1);
  const uintptr_t rip = (uintptr_t)(invalid_no_store ? fistp_memory_fault_wait : fistp_memory_fault_instruction);
  const uint16_t status = invalid_no_store ? 0xb881 : 0x3800;
  if ((!invalid_no_store && (number != SIGSEGV || !info || info->si_code != SEGV_ACCERR)) ||
      !info || info->si_addr != address ||
      (uintptr_t)context->uc_mcontext.gregs[REG_RIP] != rip ||
      !fp || (initial_status & 0xbaff) != 0x3800 || (fp->swd & 0xbaff) != status ||
      fp->ftw != 0x80 || fp->_st[0].exponent != exponent ||
      fp->_st[0].significand[0] != low || fp->_st[0].significand[1] != 0 ||
      fp->_st[0].significand[2] != 0 || fp->_st[0].significand[3] != high) _exit(1);
  for (unsigned i = 0; i < 4; ++i) if (page[i] != 0xa5a5a5a5) _exit(2);
  static const char segv[] = "X87_FISTP_MEMORY_FAULT_OK segv-before-conversion\n";
  static const char invalid[] = "X87_FISTP_MEMORY_FAULT_OK invalid-without-store\n";
  const char* success = invalid_no_store ? invalid : segv;
  const size_t length = invalid_no_store ? sizeof(invalid) - 1 : sizeof(segv) - 1;
  if (write(STDOUT_FILENO, success, length) != (ssize_t)length) _exit(3);
  // All protected mappings are private to this process and reclaimed on exit.
  _exit(7);
}

__attribute__((noinline, noreturn)) static void convert_to_readonly(void) {
  unsigned char image[108] __attribute__((aligned(16)));
  __asm__ volatile("fninit\n\tfld1\n\tfnsave %0" : "=m"(image) : : "memory", "st");
  const uint64_t significand = variant == 0 ? UINT64_C(0x8000000000000000) :
    variant == 1 ? UINT64_C(0xc000000000000123) : UINT64_C(0xc000000000000000);
  const uint16_t exponent = variant == 1 ? 0x7fff : 0x3fff;
  const uint16_t control = variant == 1 ? 0x037e : variant == 2 ? 0x035f : 0x037f;
  memcpy(image + 28, &significand, sizeof(significand));
  memcpy(image + 36, &exponent, sizeof(exponent));
  memcpy(image, &control, sizeof(control));
  __asm__ volatile(
    "frstor %1\n\tfnstsw %0\n"
    ".global fistp_memory_fault_instruction\n"
    "fistp_memory_fault_instruction:\n\tfistpl (%%rax)\n"
    ".global fistp_memory_fault_wait\n"
    "fistp_memory_fault_wait:\n\t.byte 0x9b"
    : "=m"(initial_status) : "m"(image), "a"(page + 1) : "memory", "st");
  _exit(4);
}

int main(int argc, char** argv) {
  if (argc != 2) return 5;
  if (!strcmp(argv[1], "exact")) variant = 0;
  else if (!strcmp(argv[1], "invalid")) variant = 1;
  else if (!strcmp(argv[1], "inexact")) variant = 2;
  else return 5;
  const long length = sysconf(_SC_PAGESIZE);
  if (length < 16) return 6;
  void* mapping = mmap(NULL, (size_t)length, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) return 6;
  page = mapping;
  for (unsigned i = 0; i < 4; ++i) page[i] = 0xa5a5a5a5;
  if (mprotect(mapping, (size_t)length, PROT_READ) != 0) return 6;
  struct sigaction action = { .sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO };
  if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGSEGV, &action, NULL) != 0 ||
      sigaction(SIGFPE, &action, NULL) != 0) return 6;
  convert_to_readonly();
}
