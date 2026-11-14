// SPDX-License-Identifier: MIT
// Native reference and Wasm guest fixture for mprotect(PROT_GROWSDOWN).
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static sigjmp_buf FaultEnv;
static volatile sig_atomic_t Faulted;

static void OnSegv(int Sig) {
  (void)Sig;
  Faulted = 1;
  siglongjmp(FaultEnv, 1);
}

int main(void) {
  const long PageLong = sysconf(_SC_PAGESIZE);
  if (PageLong != 4096) return 10;
  const size_t Page = (size_t)PageLong;
  const uintptr_t Base = 0x580000000000ULL;

  volatile unsigned char *Stack = mmap((void *)Base, 2 * Page, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_GROWSDOWN, -1, 0);
  if (Stack == MAP_FAILED) return 11;
  Stack[0] = 0x11;
  Stack[Page] = 0x22;
  Stack[-1] = 0x33; // Expand one page below the original VMA start.

  if (mprotect((void *)(Base + Page), Page, PROT_READ | PROT_GROWSDOWN) != 0) return 12;

  struct sigaction Action = {0};
  Action.sa_handler = OnSegv;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGSEGV, &Action, NULL) != 0) return 13;
  Faulted = 0;
  if (sigsetjmp(FaultEnv, 1) == 0) {
    Stack[-1] = 0x44;
  }
  if (!Faulted) return 14; // The extended lower part must now be read-only.

  // Linux rejects both modifiers together and rejects unsupported GROWSUP on
  // an ordinary VMA. A zero-length request returns after address alignment,
  // before validating ordinary protection bits.
  if (mprotect((void *)Base, Page, PROT_READ | PROT_GROWSDOWN | PROT_GROWSUP) != -1 || errno != EINVAL) return 15;
  if (mprotect((void *)Base, Page, PROT_READ | PROT_GROWSUP) != -1 || errno != EINVAL) return 16;
  if (mprotect((void *)Base, 0, 0x40000000) != 0) return 17;
  if (mprotect((void *)(Base + 1), 0, PROT_READ) != -1 || errno != EINVAL) return 18;

  void *Ordinary = mmap((void *)0x590000000000ULL, Page, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (Ordinary == MAP_FAILED) return 19;
  if (mprotect(Ordinary, Page, PROT_READ | PROT_GROWSDOWN) != -1 || errno != EINVAL) return 20;
  if (munmap((void *)(Base - Page), 3 * Page) != 0 || munmap(Ordinary, Page) != 0) return 21;

  puts("MPROTECT_GROWSDOWN_OK");
  return 7;
}
