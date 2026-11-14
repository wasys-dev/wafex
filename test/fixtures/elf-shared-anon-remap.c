// SPDX-License-Identifier: MIT
// Native reference and Wasm guest fixture for shared-anonymous mremap aliases.
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static sigjmp_buf BusEnv;
static volatile sig_atomic_t CaughtBus;

static void OnBus(int Sig) {
  (void)Sig;
  CaughtBus = 1;
  siglongjmp(BusEnv, 1);
}

static int StoreAndCheckBus(volatile unsigned char* Address, unsigned char Value) {
  CaughtBus = 0;
  if (sigsetjmp(BusEnv, 1) == 0) {
    *Address = Value;
    return 0;
  }
  return CaughtBus;
}

int main(void) {
  const long PageLong = sysconf(_SC_PAGESIZE);
  if (PageLong != 4096) return 10;
  const size_t Page = (size_t)PageLong;

  struct sigaction Action = {0};
  Action.sa_handler = OnBus;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGBUS, &Action, NULL) != 0) return 11;

  volatile unsigned char* Mapping = mmap(NULL, Page * 2, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (Mapping == MAP_FAILED) {
    dprintf(STDERR_FILENO, "MAP_FAIL errno=%d\n", errno);
    return 12;
  }
  Mapping[0] = 0x41;
  Mapping[Page] = 0x42;

  Mapping = mremap((void*)Mapping, Page * 2, Page, MREMAP_MAYMOVE);
  if (Mapping == MAP_FAILED) {
    dprintf(STDERR_FILENO, "SHRINK_FAIL errno=%d\n", errno);
    return 13;
  }
  Mapping = mremap((void*)Mapping, Page, Page * 2, MREMAP_MAYMOVE);
  if (Mapping == MAP_FAILED || Mapping[Page] != 0x42) return 14;

  // A zero-old-size remap creates another view of the same shared object.
  volatile unsigned char* Alias = mremap((void*)Mapping, 0, Page * 3, MREMAP_MAYMOVE);
  if (Alias == MAP_FAILED) {
    dprintf(STDERR_FILENO, "ALIAS_FAIL errno=%d\n", errno);
    return 15;
  }
  Alias[0] = 0x51;
  if (Mapping[0] != 0x51) return 16;
  Mapping[Page] = 0x52;
  if (Alias[Page] != 0x52) return 17;
  if (!StoreAndCheckBus(Alias + Page * 2, 0x60)) return 18;

  // The object stays two pages even when the VMA grows to three pages.
  Mapping = mremap((void*)Mapping, Page * 2, Page * 3, MREMAP_MAYMOVE);
  if (Mapping == MAP_FAILED || Mapping[0] != 0x51 || Mapping[Page] != 0x52 || Alias[Page] != 0x52) return 19;
  if (!StoreAndCheckBus(Mapping + Page * 2, 0x61)) return 20;

  if (munmap((void*)Mapping, Page * 3) != 0 || munmap((void*)Alias, Page * 3) != 0) return 21;
  const char Success[] = "SHARED_ANON_REMAP_OK\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != (ssize_t)(sizeof(Success) - 1)) return 22;
  return 7;
}
