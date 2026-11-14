// SPDX-License-Identifier: MIT
// Native x86 reference for faulting/disabled masked-vector loads whose result
// is overwritten immediately. Build with:
//   cc -O2 -mavx -static -no-pie -Wl,--build-id=none \
//     test/fixtures/elf-vector-masked-load-fault.c -o /tmp/elf-vector-masked-load-fault

#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

static volatile sig_atomic_t ExpectFault;
static volatile sig_atomic_t FaultCount;
static uintptr_t GuardAddress;
static uintptr_t ExpectedInstruction;
static uintptr_t ResumeInstruction;

enum {
  AccessValid = 0,
  FaultOnSecondLane = 1,
  SuppressAllLanes = 2,
};

extern char masked_ps_fault[];
extern char masked_ps_resume[];
extern char masked_pd_fault[];
extern char masked_pd_resume[];

static void MaskedLoadHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* const Context = (ucontext_t*)RawContext;
  if (Signal != SIGSEGV || !ExpectFault || FaultCount != 0 ||
      (uintptr_t)Context->uc_mcontext.gregs[REG_RIP] != ExpectedInstruction ||
      (uintptr_t)Info->si_addr != GuardAddress) {
    _exit(90);
  }
  ++FaultCount;
  // The masked-load result is intentionally dead. Skip the faulting
  // instruction after recording the active-lane fault and let the test
  // overwrite its destination as the following guest instruction would.
  Context->uc_mcontext.gregs[REG_RIP] = (greg_t)ResumeInstruction;
}

static int PrepareWindow(uintptr_t* Mapping, size_t* PageSize) {
  const long Page = sysconf(_SC_PAGESIZE);
  if (Page <= 0) {
    return 10;
  }
  *PageSize = (size_t)Page;
  *Mapping = (uintptr_t)mmap(NULL, *PageSize * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (*Mapping == (uintptr_t)MAP_FAILED) {
    return 11;
  }
  if (mprotect((void*)(*Mapping + *PageSize), *PageSize, PROT_NONE) != 0) {
    munmap((void*)*Mapping, *PageSize * 2);
    return 12;
  }
  GuardAddress = *Mapping + *PageSize;
  return 0;
}

static int RunPS(int Mode, const uint32_t Mask[4], int FaultExpected) {
  uintptr_t Mapping;
  size_t PageSize;
  int Result = PrepareWindow(&Mapping, &PageSize);
  if (Result) {
    return Result;
  }

  uint32_t* const PageEnd = (uint32_t*)(Mapping + PageSize);
  for (unsigned Lane = 0; Lane < 4; ++Lane) {
    PageEnd[(int)Lane - 4] = 0x12340000 + Lane;
  }
  uintptr_t Base = (uintptr_t)(PageEnd - 4);
  if (Mode == FaultOnSecondLane) {
    Base = (uintptr_t)(PageEnd - 1);
  } else if (Mode == SuppressAllLanes) {
    Base = (uintptr_t)PageEnd;
  }

  uint32_t InitialDest[4] = {0xaaaa0000, 0xbbbb1111, 0xcccc2222, 0xdddd3333};
  uint32_t Out[4] = {};
  ExpectedInstruction = (uintptr_t)masked_ps_fault;
  ResumeInstruction = (uintptr_t)masked_ps_resume;
  ExpectFault = FaultExpected;
  FaultCount = 0;
  __asm__ volatile(
    "vmovdqu (%[mask]), %%xmm0\n\t"
    "vmovdqu (%[dest]), %%xmm1\n\t"
    ".global masked_ps_fault\n"
    "masked_ps_fault:\n\t"
    "vmaskmovps (%[base]), %%xmm0, %%xmm1\n\t"
    ".global masked_ps_resume\n"
    "masked_ps_resume:\n\t"
    "vxorps %%xmm1, %%xmm1, %%xmm1\n\t"
    "vmovdqu %%xmm1, (%[out])\n\t"
    :
    : [mask] "r"(Mask), [dest] "r"(InitialDest), [base] "r"(Base), [out] "r"(Out)
    : "xmm0", "xmm1", "memory");

  ExpectFault = 0;
  if (munmap((void*)Mapping, PageSize * 2) != 0) {
    return 13;
  }
  if (FaultCount != FaultExpected) {
    return 14;
  }
  for (unsigned Lane = 0; Lane < 4; ++Lane) {
    if (Out[Lane] != 0) {
      return 15;
    }
  }
  return 0;
}

static int RunPD(int Mode, const uint64_t Mask[2], int FaultExpected) {
  uintptr_t Mapping;
  size_t PageSize;
  int Result = PrepareWindow(&Mapping, &PageSize);
  if (Result) {
    return Result;
  }

  uint64_t* const PageEnd = (uint64_t*)(Mapping + PageSize);
  PageEnd[-2] = 0x123456789abcdef0ULL;
  PageEnd[-1] = 0x0fedcba987654321ULL;
  uintptr_t Base = (uintptr_t)(PageEnd - 2);
  if (Mode == FaultOnSecondLane) {
    Base = (uintptr_t)(PageEnd - 1);
  } else if (Mode == SuppressAllLanes) {
    Base = (uintptr_t)PageEnd;
  }

  uint64_t InitialDest[2] = {0xaaaaaaaa55555555ULL, 0xbbbbbbbb66666666ULL};
  uint64_t Out[2] = {};
  ExpectedInstruction = (uintptr_t)masked_pd_fault;
  ResumeInstruction = (uintptr_t)masked_pd_resume;
  ExpectFault = FaultExpected;
  FaultCount = 0;
  __asm__ volatile(
    "vmovdqu (%[mask]), %%xmm0\n\t"
    "vmovdqu (%[dest]), %%xmm1\n\t"
    ".global masked_pd_fault\n"
    "masked_pd_fault:\n\t"
    "vmaskmovpd (%[base]), %%xmm0, %%xmm1\n\t"
    ".global masked_pd_resume\n"
    "masked_pd_resume:\n\t"
    "vxorpd %%xmm1, %%xmm1, %%xmm1\n\t"
    "vmovdqu %%xmm1, (%[out])\n\t"
    :
    : [mask] "r"(Mask), [dest] "r"(InitialDest), [base] "r"(Base), [out] "r"(Out)
    : "xmm0", "xmm1", "memory");

  ExpectFault = 0;
  if (munmap((void*)Mapping, PageSize * 2) != 0) {
    return 16;
  }
  if (FaultCount != FaultExpected) {
    return 17;
  }
  for (unsigned Lane = 0; Lane < 2; ++Lane) {
    if (Out[Lane] != 0) {
      return 18;
    }
  }
  return 0;
}

int main(void) {
  __builtin_cpu_init();
  if (!__builtin_cpu_supports("avx")) {
    return 77;
  }

  struct sigaction Action = {};
  sigemptyset(&Action.sa_mask);
  Action.sa_sigaction = MaskedLoadHandler;
  Action.sa_flags = SA_SIGINFO;
  if (sigaction(SIGSEGV, &Action, NULL) != 0) {
    return 78;
  }

  const uint32_t ActivePS[4] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
  const uint32_t InactivePS[4] = {};
  const uint32_t FaultPS[4] = {UINT32_MAX, UINT32_MAX, 0, 0};
  const uint64_t ActivePD[2] = {UINT64_MAX, UINT64_MAX};
  const uint64_t InactivePD[2] = {};
  const uint64_t FaultPD[2] = {UINT64_MAX, UINT64_MAX};

  int Result = RunPS(AccessValid, ActivePS, 0);
  if (Result) {
    return Result;
  }
  Result = RunPS(FaultOnSecondLane, FaultPS, 1);
  if (Result) {
    return Result;
  }
  Result = RunPS(SuppressAllLanes, InactivePS, 0);
  if (Result) {
    return Result;
  }
  Result = RunPD(AccessValid, ActivePD, 0);
  if (Result) {
    return Result;
  }
  Result = RunPD(FaultOnSecondLane, FaultPD, 1);
  if (Result) {
    return Result;
  }
  Result = RunPD(SuppressAllLanes, InactivePD, 0);
  if (Result) {
    return Result;
  }

  puts("masked vector load active/disabled lanes pass");
  return 0;
}
