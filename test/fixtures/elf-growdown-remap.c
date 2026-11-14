// SPDX-License-Identifier: MIT
// Native reference and Wasm guest fixture for MAP_GROWSDOWN plus mremap growth.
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

static int StoreOrFault(volatile unsigned char *Address, unsigned char Value) {
  Faulted = 0;
  if (sigsetjmp(FaultEnv, 1) == 0) {
    *Address = Value;
  }
  return Faulted;
}

int main(void) {
  const long PageLong = sysconf(_SC_PAGESIZE);
  if (PageLong != 4096) return 10;
  const size_t Page = (size_t)PageLong;
  const uintptr_t Base = 0x5a0000000000ULL;

  struct sigaction Action = {0};
  Action.sa_handler = OnSegv;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGSEGV, &Action, NULL) != 0) return 11;

  volatile unsigned char *Mapping = mmap((void *)Base, 2 * Page, PROT_READ | PROT_WRITE,
                                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_GROWSDOWN, -1, 0);
  if (Mapping == MAP_FAILED) {
    dprintf(STDERR_FILENO, "MAP_FAIL errno=%d\n", errno);
    return 12;
  }
  Mapping[0] = 0x11;
  Mapping[Page] = 0x22;
  if (StoreOrFault((volatile unsigned char *)(Base - Page), 0x33)) return 13;

  void *Moved = mremap((void *)Base, 2 * Page, 4 * Page, MREMAP_MAYMOVE);
  if (Moved == MAP_FAILED) {
    dprintf(STDERR_FILENO, "MREMAP_FAIL errno=%d\n", errno);
    return 14;
  }
  if ((uintptr_t)Moved != Base) return 15;
  Mapping = Moved;
  Mapping[2 * Page] = 0x44;
  Mapping[3 * Page] = 0x55;

  // Leave only the mremap-created tail. It must retain the source
  // MAP_GROWSDOWN marker so a later fault can extend this remaining VMA.
  if (munmap((void *)(Base - Page), 3 * Page) != 0) {
    dprintf(STDERR_FILENO, "LOW_UNMAP_FAIL errno=%d\n", errno);
    return 16;
  }
  if (StoreOrFault((volatile unsigned char *)(Base + Page), 0x66)) return 17;
  if (Mapping[2 * Page] != 0x44 || Mapping[3 * Page] != 0x55 ||
      *(volatile unsigned char *)(Base + Page) != 0x66) return 18;

  if (munmap((void *)(Base + Page), 3 * Page) != 0) return 19;
  const char Success[] = "GROW_DOWN_MREMAP_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != (ssize_t)(sizeof(Success) - 1)) return 20;
  return 7;
}
