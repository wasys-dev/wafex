// SPDX-License-Identifier: MIT
// Build with aarch64-linux-gnu-gcc -O2 -static. Run under normal SMC tracking.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

typedef int (*code_fn)(void);

static __attribute__((noinline)) void update_code(uint32_t **target, uint32_t *guard, uint32_t insn) {
  // A write to a translated page can be restarted at the STR. x0 must
  // contain the result of LDR even though the next MOV overwrites it.
  __asm__ volatile(
      "mov x0, %1\n"
      "b 1f\n"
      "1: ldr x0, [%0]\n"
      "str %w2, [x0]\n"
      "mov x0, %1\n"
      : : "r"(target), "r"(guard), "r"(insn) : "memory", "x0");
}

int main(void) {
  const size_t len = (size_t)sysconf(_SC_PAGESIZE);
  uint32_t *code = mmap(NULL, len, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(code != MAP_FAILED);
  code_fn run = (code_fn)code;
  code[0] = 0x52800020; // mov w0, #1
  code[1] = 0xd65f03c0; // ret
  __builtin___clear_cache((char *)code, (char *)(code + 2));
  assert(run() == 1);
  uint32_t guard = 0;
  for (int i = 2; i <= 32; ++i) {
    update_code(&code, &guard, 0x52800000u | ((uint32_t)i << 5));
    assert(guard == 0);
    __builtin___clear_cache((char *)code, (char *)(code + 2));
    assert(run() == i);
  }
  assert(munmap(code, len) == 0);
  puts("arm64 store restart checks passed");
  return 0;
}
