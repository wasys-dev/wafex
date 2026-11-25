// SPDX-License-Identifier: MIT
// x86-64 reference for restarting REP STOS with partially completed stores.
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

enum { Fill = 0x63, CompletedMarker = 0x91 };

extern char rep_stos_fault_site[];
static volatile sig_atomic_t FaultCount;
static uintptr_t ExpectedFaultAddress;
static volatile unsigned char* FirstDestination;
static void* ProtectedPage;
static size_t PageSize;

static void FaultHandler(int Signal, siginfo_t* Info, void* RawContext) {
  const ucontext_t* Context = RawContext;
  if (Signal != SIGSEGV || Info->si_code != SEGV_ACCERR || FaultCount != 0 ||
      (uintptr_t)Info->si_addr != ExpectedFaultAddress ||
      (uintptr_t)Context->uc_mcontext.gregs[REG_RIP] != (uintptr_t)rep_stos_fault_site ||
      (uintptr_t)Context->uc_mcontext.gregs[REG_RDI] != ExpectedFaultAddress || Context->uc_mcontext.gregs[REG_RCX] != 2 ||
      *FirstDestination != Fill) {
    _exit(90);
  }

  ++FaultCount;
  // Leave RIP alone so the original instruction resumes. A replay of the
  // already completed prefix would overwrite this marker.
  *FirstDestination = CompletedMarker;
  if (mprotect(ProtectedPage, PageSize, PROT_READ | PROT_WRITE) != 0) {
    _exit(91);
  }
}

static __attribute__((noinline)) int CheckDirection(int Reverse) {
  unsigned char* Base = mmap(NULL, 2 * PageSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Base == MAP_FAILED) {
    return 1;
  }

  const int Step = Reverse ? -1 : 1;
  unsigned char* Start = Base + PageSize + (Reverse ? 1 : -2);
  ProtectedPage = Reverse ? Base : Base + PageSize;
  ExpectedFaultAddress = (uintptr_t)(Start + 2 * Step);
  FirstDestination = Start;
  FaultCount = 0;
  if (mprotect(ProtectedPage, PageSize, PROT_NONE) != 0) {
    munmap(Base, 2 * PageSize);
    return 2;
  }

  unsigned char* Destination = Start;
  size_t Count = 4;
  __asm__ volatile(
    "cld\n\t"
    "testl %[reverse], %[reverse]\n\t"
    "jz 1f\n\t"
    "std\n"
    "1:\n"
    ".global rep_stos_fault_site\n"
    "rep_stos_fault_site:\n\t"
    "rep stosb\n\t"
    "cld"
    : "+D"(Destination), "+c"(Count)
    : "a"(Fill), [reverse] "r"(Reverse)
    : "cc", "memory");

  const int Correct = FaultCount == 1 && Count == 0 && Destination == Start + 4 * Step && Start[0] == CompletedMarker &&
                      Start[Step] == Fill && Start[2 * Step] == Fill && Start[3 * Step] == Fill;
  if (munmap(Base, 2 * PageSize) != 0) {
    return 3;
  }
  return Correct ? 0 : 4;
}

int main(void) {
  const struct sigaction Action = {.sa_sigaction = FaultHandler, .sa_flags = SA_SIGINFO};
  const long NativePageSize = sysconf(_SC_PAGESIZE);
  if (NativePageSize <= 0 || sigaction(SIGSEGV, &Action, NULL) != 0) {
    return 5;
  }
  PageSize = (size_t)NativePageSize;
  int Result = CheckDirection(0);
  if (Result != 0) {
    return 10 + Result;
  }
  Result = CheckDirection(1);
  if (Result != 0) {
    return 20 + Result;
  }

  static const char Success[] = "REP STOS partial fault and restart pass\n";
  return write(STDOUT_FILENO, Success, sizeof(Success) - 1) == sizeof(Success) - 1 ? 0 : 30;
}
