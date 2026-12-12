// SPDX-License-Identifier: MIT
// cc -O2 -static -no-pie -Wl,--build-id=none test/fixtures/elf-load-span.c -o elf-load-span
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

// Force the same four x86 instructions for hot, split and faulting reads.
// A fault must expose the sum accumulated before the failing instruction.
extern uint64_t sum_four(const uint64_t*);
extern uint64_t change_base(const uint64_t*);
extern const char field0[], field1[], field2[], field3[], sum_done[];
__asm__(".text\n"
        ".globl sum_four, field0, field1, field2, field3, sum_done\n"
        "sum_four: xor %eax,%eax\n"
        "field0: add 0(%rdi),%rax\n"
        "field1: add 8(%rdi),%rax\n"
        "field2: add 16(%rdi),%rax\n"
        "field3: add 24(%rdi),%rax\n"
        "sum_done: ret\n"
        ".globl change_base\n"
        "change_base: mov (%rdi),%rax\n"
        "add 8(%rdi),%rax\n"
        "mov 16(%rdi),%rdi\n"
        "add 24(%rdi),%rax\n"
        "ret\n");

static const char* const Fields[] = {field0, field1, field2, field3};
static const uint64_t* Boundary;
static volatile sig_atomic_t Expected, Faults;

static void handle_fault(int sig, siginfo_t* info, void* raw) {
  greg_t* regs = ((ucontext_t*)raw)->uc_mcontext.gregs;
  const unsigned n = Expected;
  if (sig != SIGSEGV || info->si_code != SEGV_ACCERR || info->si_addr != Boundary ||
      n >= 4 || regs[REG_RIP] != (greg_t)Fields[n] || regs[REG_RAX] != (greg_t)((1u << n) - 1)) {
    _exit(90);
  }
  ++Faults;
  regs[REG_RIP] = (greg_t)sum_done;
}

int main(void) {
  const long page = sysconf(_SC_PAGESIZE);
  if (page < 128) return 1;
  uint64_t* const data = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (data == MAP_FAILED) return 2;
  uint64_t* const end = data + page / sizeof(*data);
  Boundary = end;
  struct sigaction sa = {.sa_sigaction = handle_fault, .sa_flags = SA_SIGINFO};
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGSEGV, &sa, NULL)) return 3;
  data[0] = 2;
  data[1] = 3;
  data[2] = (uintptr_t)(data + 4);
  data[3] = 100;
  data[7] = 5;
  if (change_base(data) != 10) return 4;

  for (int n = 4; n >= 0; --n) {
    uint64_t* const first = end - n;
    for (int i = 0; i < 4; ++i) first[i] = 1u << i;
    for (int i = 0; i < 64; ++i) {
      if (sum_four(first) != 15) return 5;
    }
    Expected = n;
    if (mprotect(end, page, PROT_NONE)) return 6;
    if (sum_four(first) != (1u << n) - 1 || Faults != 4 - n) return 7;
    if (mprotect(end, page, PROT_READ | PROT_WRITE)) return 8;
    if (sum_four(first) != 15) return 9;
  }
  if (munmap(data, 2 * page)) return 10;
  static const char ok[] = "load span: base change, page end and four precise faults pass\n";
  return write(STDOUT_FILENO, ok, sizeof(ok) - 1) == sizeof(ok) - 1 ? 0 : 11;
}
