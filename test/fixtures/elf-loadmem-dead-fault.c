// SPDX-License-Identifier: MIT
// Native x86 reference for dead-result scalar/vector guest loads. Build with:
//   cc -O2 -msse2 -static -no-pie -Wl,--build-id=none \
//     test/fixtures/elf-loadmem-dead-fault.c -o /tmp/elf-loadmem-dead-fault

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

extern char dead_scalar_fault[];
extern char dead_scalar_resume[];
extern char dead_vector_fault[];
extern char dead_vector_resume[];

static void FaultHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* const Context = (ucontext_t*)RawContext;
  if (Signal != SIGSEGV || Info->si_code != SEGV_ACCERR || FaultCount >= 2 ||
      (uintptr_t)Info->si_addr != ExpectedFaultAddress ||
      (uintptr_t)Context->uc_mcontext.gregs[REG_RIP] != ExpectedFaultRIP) {
    _exit(90);
  }
  ++FaultCount;
  Context->uc_mcontext.gregs[REG_RIP] = (greg_t)ResumeRIP;
}

static int PrepareGuard(uintptr_t* Mapping, size_t* PageSize) {
  const long Page = sysconf(_SC_PAGESIZE);
  if (Page <= 0) {
    return 10;
  }
  *PageSize = (size_t)Page;
  *Mapping = (uintptr_t)mmap(NULL, *PageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (*Mapping == (uintptr_t)MAP_FAILED) {
    return 11;
  }
  if (mprotect((void*)*Mapping, *PageSize, PROT_NONE) != 0) {
    munmap((void*)*Mapping, *PageSize);
    return 12;
  }
  return 0;
}

static int RunScalarLoad(void) {
  uintptr_t Mapping;
  size_t PageSize;
  const int Prepared = PrepareGuard(&Mapping, &PageSize);
  if (Prepared != 0) {
    return Prepared;
  }

  ExpectedFaultAddress = Mapping;
  ExpectedFaultRIP = (uintptr_t)dead_scalar_fault;
  ResumeRIP = (uintptr_t)dead_scalar_resume;
  __asm__ volatile(
    ".global dead_scalar_fault\n"
    "dead_scalar_fault:\n\t"
    "movl (%[address]), %%eax\n\t"
    ".global dead_scalar_resume\n"
    "dead_scalar_resume:\n\t"
    "movl $0x2468ace0, %%eax\n\t"
    :
    : [address] "r"(Mapping)
    : "rax", "memory");

  const int FaultedOnce = FaultCount == 1;
  if (munmap((void*)Mapping, PageSize) != 0) {
    return 13;
  }
  return FaultedOnce ? 0 : 14;
}

static int RunVectorLoad(void) {
  uintptr_t Mapping;
  size_t PageSize;
  const int Prepared = PrepareGuard(&Mapping, &PageSize);
  if (Prepared != 0) {
    return Prepared + 10;
  }

  ExpectedFaultAddress = Mapping;
  ExpectedFaultRIP = (uintptr_t)dead_vector_fault;
  ResumeRIP = (uintptr_t)dead_vector_resume;
  __asm__ volatile(
    ".global dead_vector_fault\n"
    "dead_vector_fault:\n\t"
    "movups (%[address]), %%xmm0\n\t"
    ".global dead_vector_resume\n"
    "dead_vector_resume:\n\t"
    "pxor %%xmm0, %%xmm0\n\t"
    :
    : [address] "r"(Mapping)
    : "xmm0", "memory");

  const int FaultedTwice = FaultCount == 2;
  if (munmap((void*)Mapping, PageSize) != 0) {
    return 23;
  }
  return FaultedTwice ? 0 : 24;
}

int main(void) {
  struct sigaction Action;
  memset(&Action, 0, sizeof(Action));
  sigemptyset(&Action.sa_mask);
  Action.sa_sigaction = FaultHandler;
  Action.sa_flags = SA_SIGINFO;
  if (sigaction(SIGSEGV, &Action, NULL) != 0) {
    return 30;
  }

  int Result = RunScalarLoad();
  if (Result != 0) {
    return Result;
  }
  Result = RunVectorLoad();
  if (Result != 0) {
    return Result;
  }
  static const char Success[] = "dead scalar/vector load faults pass\n";
  if (write(STDOUT_FILENO, Success, sizeof(Success) - 1) != sizeof(Success) - 1) {
    return 40;
  }
  return 0;
}
