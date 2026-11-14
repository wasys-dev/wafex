// SPDX-License-Identifier: MIT
// Native x86 reference for a dead-result vector-element memory load. Build with:
//   cc -O2 -msse2 -static -no-pie -Wl,--build-id=none \
//     test/fixtures/elf-vector-element-load-fault.c -o /tmp/elf-vector-element-load-fault

#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static volatile sig_atomic_t FaultCount;
static uintptr_t ExpectedFaultAddress;
static uintptr_t ExpectedFaultRIP;
static uintptr_t ResumeRIP;

extern char dead_element_fault[];
extern char dead_element_resume[];

static void FaultHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* const Context = (ucontext_t*)RawContext;
  if (Signal != SIGSEGV || Info->si_code != SEGV_ACCERR || FaultCount != 0 ||
      (uintptr_t)Info->si_addr != ExpectedFaultAddress ||
      (uintptr_t)Context->uc_mcontext.gregs[REG_RIP] != ExpectedFaultRIP) {
    _exit(90);
  }
  ++FaultCount;
  Context->uc_mcontext.gregs[REG_RIP] = (greg_t)ResumeRIP;
}

int main(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  sigemptyset(&Action.sa_mask);
  Action.sa_sigaction = FaultHandler;
  Action.sa_flags = SA_SIGINFO;
  if (sigaction(SIGSEGV, &Action, NULL) != 0) {
    return 10;
  }

  const long Page = sysconf(_SC_PAGESIZE);
  if (Page <= 0) {
    return 11;
  }
  void* const Mapping = mmap(NULL, (size_t)Page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Mapping == MAP_FAILED) {
    return 12;
  }
  if (mprotect(Mapping, (size_t)Page, PROT_NONE) != 0) {
    munmap(Mapping, (size_t)Page);
    return 13;
  }

  ExpectedFaultAddress = (uintptr_t)Mapping;
  ExpectedFaultRIP = (uintptr_t)dead_element_fault;
  ResumeRIP = (uintptr_t)dead_element_resume;
  // PINSRW reads one word into xmm0. The following PXOR overwrites the result,
  // so the read's only observable behavior is its fault and fault address.
  __asm__ volatile(
    ".global dead_element_fault\n"
    "dead_element_fault:\n\t"
    "pinsrw $3, (%[address]), %%xmm0\n\t"
    ".global dead_element_resume\n"
    "dead_element_resume:\n\t"
    "pxor %%xmm0, %%xmm0\n\t"
    :
    : [address] "r"(Mapping)
    : "xmm0", "memory");

  const int FaultedOnce = FaultCount == 1;
  if (munmap(Mapping, (size_t)Page) != 0) {
    return 14;
  }
  if (!FaultedOnce) {
    return 15;
  }
  static const char Success[] = "dead vector-element load fault pass\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != sizeof(Success) - 1) {
    return 16;
  }
  return 0;
}
