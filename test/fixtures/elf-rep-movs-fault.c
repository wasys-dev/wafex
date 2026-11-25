// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

extern char rep_movs_site[];
static volatile sig_atomic_t FaultCount;
static uintptr_t SourceProgress, DestinationProgress, FaultAddress;
static volatile unsigned char* FirstDestination;
static void* ProtectedPage;
static size_t PageSize;

static void HandleFault(int Signal, siginfo_t* Info, void* RawContext) {
  const ucontext_t* Frame = RawContext;
  if (Signal != SIGSEGV || Info->si_code != SEGV_ACCERR || FaultCount != 0 ||
      (uintptr_t)Info->si_addr != FaultAddress ||
      (uintptr_t)Frame->uc_mcontext.gregs[REG_RIP] != (uintptr_t)rep_movs_site ||
      (uintptr_t)Frame->uc_mcontext.gregs[REG_RSI] != SourceProgress ||
      (uintptr_t)Frame->uc_mcontext.gregs[REG_RDI] != DestinationProgress ||
      Frame->uc_mcontext.gregs[REG_RCX] != 2 || *FirstDestination != 0x30)
    _exit(90);

  ++FaultCount;
  *FirstDestination = 0x91;
  if (mprotect(ProtectedPage, PageSize, PROT_READ | PROT_WRITE) != 0)
    _exit(91);
}

static __attribute__((noinline)) int CheckCopy(int Reverse, int FaultOnRead) {
  unsigned char* Base = mmap(NULL, 4 * PageSize, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (Base == MAP_FAILED)
    return -1;
  const int Step = Reverse ? -1 : 1;
  unsigned char* Source = Base + PageSize + (Reverse ? 1 : -2);
  unsigned char* Destination = Source + 2 * PageSize;
  unsigned char* const InitialSource = Source;
  unsigned char* const InitialDestination = Destination;
  for (int Index = 0; Index < 4; ++Index)
    Source[Index * Step] = (unsigned char)(0x30 + Index);

  SourceProgress = (uintptr_t)(Source + 2 * Step);
  DestinationProgress = (uintptr_t)(Destination + 2 * Step);
  FaultAddress = FaultOnRead ? SourceProgress : DestinationProgress;
  ProtectedPage = (void*)(FaultAddress - FaultAddress % PageSize);
  FirstDestination = Destination;
  FaultCount = 0;
  if (mprotect(ProtectedPage, PageSize, PROT_NONE) != 0) {
    munmap(Base, 4 * PageSize);
    return -1;
  }

  size_t Count = 4;
  __asm__ volatile(
    "cld\n\t"
    "testl %[reverse], %[reverse]\n\t"
    "jz 1f\n\t"
    "std\n"
    "1:\n"
    ".global rep_movs_site\n"
    "rep_movs_site:\n\t"
    "rep movsb\n\t"
    "cld"
    : "+S"(Source), "+D"(Destination), "+c"(Count)
    : [reverse] "r"(Reverse)
    : "cc", "memory");
  const int Correct = FaultCount == 1 && Count == 0 &&
                      Source == InitialSource + 4 * Step &&
                      Destination == InitialDestination + 4 * Step &&
                      InitialDestination[0] == 0x91 &&
                      InitialDestination[Step] == 0x31 &&
                      InitialDestination[2 * Step] == 0x32 &&
                      InitialDestination[3 * Step] == 0x33;
  return munmap(Base, 4 * PageSize) == 0 && Correct ? 0 : -1;
}

int main(void) {
  const struct sigaction Action = {.sa_sigaction = HandleFault, .sa_flags = SA_SIGINFO};
  const long NativePageSize = sysconf(_SC_PAGESIZE);
  if (NativePageSize <= 0 || sigaction(SIGSEGV, &Action, NULL) != 0)
    return 1;
  PageSize = (size_t)NativePageSize;
  for (int Reverse = 0; Reverse < 2; ++Reverse)
    for (int FaultOnRead = 0; FaultOnRead < 2; ++FaultOnRead)
      if (CheckCopy(Reverse, FaultOnRead) != 0)
        return 2;

  static const char Pass[] = "REP MOVS partial read and write faults restart correctly\n";
  return write(STDOUT_FILENO, Pass, sizeof(Pass) - 1) == sizeof(Pass) - 1 ? 0 : 3;
}
