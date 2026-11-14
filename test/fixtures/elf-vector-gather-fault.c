// SPDX-License-Identifier: MIT
// Native x86 reference for restartable AVX2 gather faults.
// Build with: cc -O2 -mavx2 -static -no-pie -Wl,--build-id=none \
//   test/fixtures/elf-vector-gather-fault.c -o /tmp/elf-vector-gather-fault

#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

enum {
  Case128 = 1,
  Case256 = 2,
  CaseQPS = 3,
  CaseQPS256HighIndex = 4,
  Case128Overwritten = 5,
};

static volatile sig_atomic_t ActiveCase;
static volatile sig_atomic_t HandlerCount;
static volatile sig_atomic_t HandlerStatus;
static uintptr_t GuardAddress;
static uintptr_t ExpectedInstruction;
static uint32_t QPSFaultDest[4];
static uint32_t QPSFaultMask[4];
static uint8_t QPSFaultYMMHigh[16];
static uint8_t QPSFaultMaskYMMHigh[16];
static uint32_t QPS256FaultDest[4];
static uint32_t QPS256FaultMask[4];
static uint8_t QPS256FaultYMMHigh[16];
static uint8_t QPS256FaultMaskYMMHigh[16];

extern char gather128_fault[];
extern char gather128_overwritten_fault[];
extern char gather256_fault[];
extern char gatherqps_fault[];
extern char gatherqps_high_fault[];

enum {
  FXSAVE_BYTES = 512,
  XSAVE_HEADER_BYTES = 64,
  YMM_HI128_OFFSET = FXSAVE_BYTES + XSAVE_HEADER_BYTES,
  YMM_HI128_FEATURE = 2,
  FEX_FP_XSTATE_MAGIC1 = 0x46505853,
  FEX_FP_XSTATE_MAGIC2 = 0x46505845,
};

static int SnapshotYMM(const ucontext_t* Context, unsigned Register, uint8_t Out[32]) {
  if (!Context->uc_mcontext.fpregs || Register >= 16) {
    return 70;
  }
  const uint8_t* const FPState = (const uint8_t*)Context->uc_mcontext.fpregs;
  uint32_t Magic1;
  uint32_t ExtendedSize;
  uint64_t XFeatures;
  uint32_t XStateSize;
  memcpy(&Magic1, FPState + 464, sizeof(Magic1));
  memcpy(&ExtendedSize, FPState + 468, sizeof(ExtendedSize));
  memcpy(&XFeatures, FPState + 472, sizeof(XFeatures));
  memcpy(&XStateSize, FPState + 480, sizeof(XStateSize));

  // YMM_Hi128 data is after the legacy 512-byte FXSAVE area and 64-byte
  // XSAVE header. Require the Linux XSAVE marker and trailing magic before
  // reading it; a legacy-sized signal frame is not evidence of zeroed YMM.
  const uint32_t RequiredXStateBytes = YMM_HI128_OFFSET + (Register + 1) * 16;
  if (Magic1 != FEX_FP_XSTATE_MAGIC1 || !(XFeatures & (1ULL << YMM_HI128_FEATURE)) ||
      XStateSize < RequiredXStateBytes || ExtendedSize < XStateSize ||
      ExtendedSize - XStateSize < sizeof(uint32_t)) {
    return 71;
  }
  uint32_t Magic2;
  memcpy(&Magic2, FPState + ExtendedSize - sizeof(Magic2), sizeof(Magic2));
  if (Magic2 != FEX_FP_XSTATE_MAGIC2) {
    return 72;
  }

  memcpy(Out, Context->uc_mcontext.fpregs->_xmm[Register].element, 16);

  // Linux stores the YMM_Hi128 component after the 512-byte FXSAVE area and
  // the 64-byte XSAVE header. The state bit is clear when that component is
  // supported but in its architectural init state, so zero is then exact.
  uint64_t XStateBV;
  memcpy(&XStateBV, FPState + FXSAVE_BYTES, sizeof(XStateBV));
  if (XStateBV & (1ULL << YMM_HI128_FEATURE)) {
    memcpy(Out + 16, FPState + YMM_HI128_OFFSET + Register * 16, 16);
  } else {
    memset(Out + 16, 0, 16);
  }
  return 0;
}

static int SnapshotYMMPair(const ucontext_t* Context, uint8_t Dest[32], uint8_t Mask[32]) {
  int Result = SnapshotYMM(Context, 2, Dest);
  if (Result != 0) {
    return Result;
  }
  return SnapshotYMM(Context, 1, Mask);
}

static int Check128FaultState(const ucontext_t* Context, const siginfo_t* Info) {
  uint8_t Dest[32];
  uint8_t Mask[32];
  int SnapshotStatus = SnapshotYMMPair(Context, Dest, Mask);
  if (SnapshotStatus != 0) {
    return SnapshotStatus;
  }

  const uint32_t* const Dest32 = (const uint32_t*)Dest;
  const uint32_t* const Mask32 = (const uint32_t*)Mask;
  if (Context->uc_mcontext.gregs[REG_RIP] != (greg_t)ExpectedInstruction) {
    return 11;
  }
  if ((uintptr_t)Info->si_addr != GuardAddress) {
    return 12;
  }
  if (Dest32[0] != 0x11223344 || Dest32[1] != 0xaaaaaaaa || Dest32[2] != 0xbbbbbbbb || Dest32[3] != 0xcccccccc) {
    return 2;
  }
  if (Mask32[0] != 0 || Mask32[1] != UINT32_MAX || Mask32[2] != 0 || Mask32[3] != 0) {
    return 3;
  }
  // VEX.128 clears the upper YMM half even when the gather faults part-way.
  for (unsigned Byte = 16; Byte < 32; ++Byte) {
    if (Dest[Byte] != 0 || Mask[Byte] != 0) {
      return 4;
    }
  }
  return 0;
}

static int Check256FaultState(const ucontext_t* Context, const siginfo_t* Info) {
  uint8_t Dest[32];
  uint8_t Mask[32];
  int SnapshotStatus = SnapshotYMMPair(Context, Dest, Mask);
  if (SnapshotStatus != 0) {
    return SnapshotStatus;
  }

  const uint32_t* const Dest32 = (const uint32_t*)Dest;
  const uint32_t* const Mask32 = (const uint32_t*)Mask;
  if (Context->uc_mcontext.gregs[REG_RIP] != (greg_t)ExpectedInstruction) {
    return 15;
  }
  if ((uintptr_t)Info->si_addr != GuardAddress) {
    return 16;
  }
  for (unsigned Lane = 0; Lane < 4; ++Lane) {
    if (Dest32[Lane] != 0x10000000 + Lane || Mask32[Lane] != 0) {
      return 6;
    }
  }
  if (Dest32[4] != 0xaaaaaaaa || Mask32[4] != UINT32_MAX) {
    return 7;
  }
  for (unsigned Lane = 5; Lane < 8; ++Lane) {
    if (Dest32[Lane] != 0x20000000 + Lane || Mask32[Lane] != 0) {
      return 8;
    }
  }
  return 0;
}

static int RecordQPSFaultState(const ucontext_t* Context, const siginfo_t* Info) {
  uint8_t Dest[32];
  uint8_t Mask[32];
  int SnapshotStatus = SnapshotYMMPair(Context, Dest, Mask);
  if (SnapshotStatus != 0) {
    return SnapshotStatus;
  }
  memcpy(QPSFaultDest, Dest, sizeof(QPSFaultDest));
  memcpy(QPSFaultMask, Mask, sizeof(QPSFaultMask));
  memcpy(QPSFaultYMMHigh, Dest + 16, sizeof(QPSFaultYMMHigh));
  memcpy(QPSFaultMaskYMMHigh, Mask + 16, sizeof(QPSFaultMaskYMMHigh));

  if (Context->uc_mcontext.gregs[REG_RIP] != (greg_t)ExpectedInstruction) {
    return 17;
  }
  if ((uintptr_t)Info->si_addr != GuardAddress) {
    return 18;
  }
  if (QPSFaultDest[0] != 0x76543210 || QPSFaultDest[1] != 0xaaaaaaaa || QPSFaultMask[0] != 0 || QPSFaultMask[1] != UINT32_MAX) {
    return 19;
  }
  return 0;
}

static int RecordQPS256HighIndexFaultState(const ucontext_t* Context, const siginfo_t* Info) {
  uint8_t Dest[32];
  uint8_t Mask[32];
  int SnapshotStatus = SnapshotYMMPair(Context, Dest, Mask);
  if (SnapshotStatus != 0) {
    return SnapshotStatus;
  }
  memcpy(QPS256FaultDest, Dest, sizeof(QPS256FaultDest));
  memcpy(QPS256FaultMask, Mask, sizeof(QPS256FaultMask));
  memcpy(QPS256FaultYMMHigh, Dest + 16, sizeof(QPS256FaultYMMHigh));
  memcpy(QPS256FaultMaskYMMHigh, Mask + 16, sizeof(QPS256FaultMaskYMMHigh));

  if (Context->uc_mcontext.gregs[REG_RIP] != (greg_t)ExpectedInstruction) {
    return 31;
  }
  if ((uintptr_t)Info->si_addr != GuardAddress) {
    return 32;
  }
  if (QPS256FaultDest[0] != 0x76543210 || QPS256FaultDest[1] != 0x87654321 ||
      QPS256FaultDest[2] != 0xbbbbbbbb || QPS256FaultDest[3] != 0xcccccccc) {
    return 33;
  }
  if (QPS256FaultMask[0] != 0 || QPS256FaultMask[1] != 0 ||
      QPS256FaultMask[2] != UINT32_MAX || QPS256FaultMask[3] != UINT32_MAX) {
    return 34;
  }
  return 0;
}

static void GatherFaultHandler(int Signal, siginfo_t* Info, void* RawContext) {
  ucontext_t* const Context = (ucontext_t*)RawContext;
  ++HandlerCount;

  if (HandlerCount > 1) {
    int Status = (ActiveCase == Case128 || ActiveCase == Case128Overwritten) ? Check128FaultState(Context, Info)
                 : ActiveCase == Case256 ? Check256FaultState(Context, Info)
                                         : RecordQPSFaultState(Context, Info);
    _exit(80 + Status);
  }

  if (Signal != SIGSEGV || HandlerCount != 1) {
    HandlerStatus = 9;
  } else if (ActiveCase == Case128) {
    HandlerStatus = Check128FaultState(Context, Info);
  } else if (ActiveCase == Case128Overwritten) {
    HandlerStatus = Check128FaultState(Context, Info);
  } else if (ActiveCase == Case256) {
    HandlerStatus = Check256FaultState(Context, Info);
  } else if (ActiveCase == CaseQPS) {
    HandlerStatus = RecordQPSFaultState(Context, Info);
  } else if (ActiveCase == CaseQPS256HighIndex) {
    HandlerStatus = RecordQPS256HighIndexFaultState(Context, Info);
  } else {
    HandlerStatus = 10;
  }
  if (HandlerStatus != 0) {
    _exit(60 + HandlerStatus);
  }

  // Make the faulting lane accessible and return without changing RIP. The
  // gather instruction restarts with its already-completed lanes masked off.
  if (mprotect((void*)GuardAddress, (size_t)sysconf(_SC_PAGESIZE), PROT_READ | PROT_WRITE) != 0) {
    HandlerStatus = 11;
  }
}

static int PrepareWindow(uintptr_t* Mapping, size_t* PageSize) {
  const long Page = sysconf(_SC_PAGESIZE);
  if (Page <= 0) {
    return 20;
  }
  *PageSize = (size_t)Page;
  *Mapping = (uintptr_t)mmap(NULL, *PageSize * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (*Mapping == (uintptr_t)MAP_FAILED) {
    return 21;
  }
  return 0;
}

static int Run128(int OverwriteDestination) {
  uintptr_t Mapping;
  size_t PageSize;
  int Result = PrepareWindow(&Mapping, &PageSize);
  if (Result) {
    return Result;
  }

  uint32_t* const PageEnd = (uint32_t*)(Mapping + PageSize);
  PageEnd[-1] = 0x11223344;
  PageEnd[0] = 0x55667788;
  if (mprotect((void*)(Mapping + PageSize), PageSize, PROT_NONE) != 0) {
    munmap((void*)Mapping, PageSize * 2);
    return 22;
  }

  const int32_t Indices[4] = {0, 1, INT32_MAX, INT32_MAX};
  const uint32_t InitialMask[4] = {UINT32_MAX, UINT32_MAX, 0, 0};
  const uint32_t InitialDest[4] = {0xdead0000, 0xaaaaaaaa, 0xbbbbbbbb, 0xcccccccc};
  uint32_t Out[12] = {};
  ActiveCase = OverwriteDestination ? Case128Overwritten : Case128;
  HandlerCount = 0;
  HandlerStatus = 0;
  GuardAddress = Mapping + PageSize;
  if (OverwriteDestination) {
    ExpectedInstruction = (uintptr_t)gather128_overwritten_fault;
    __asm__ volatile(
      "vmovdqu (%[indices]), %%xmm0\n\t"
      "vmovdqu (%[mask]), %%xmm1\n\t"
      "vmovdqu (%[dest]), %%xmm2\n\t"
      ".global gather128_overwritten_fault\n"
      "gather128_overwritten_fault:\n\t"
      "vpgatherdd %%xmm1, (%[base],%%xmm0,4), %%xmm2\n\t"
      // This overwrites the gather result. The gather still has a required
      // fault/restart side effect, but its SSA destination has no live use.
      "vpxor %%xmm2, %%xmm2, %%xmm2\n\t"
      "vmovdqu %%ymm2, (%[out])\n\t"
      "vmovdqu %%xmm1, 32(%[out])\n\t"
      :
      : [indices] "r"(Indices), [mask] "r"(InitialMask), [dest] "r"(InitialDest), [base] "r"(PageEnd - 1), [out] "r"(Out)
      : "xmm0", "xmm1", "ymm2", "memory");
  } else {
    ExpectedInstruction = (uintptr_t)gather128_fault;
    __asm__ volatile(
      "vmovdqu (%[indices]), %%xmm0\n\t"
      "vmovdqu (%[mask]), %%xmm1\n\t"
      "vmovdqu (%[dest]), %%xmm2\n\t"
      ".global gather128_fault\n"
      "gather128_fault:\n\t"
      "vpgatherdd %%xmm1, (%[base],%%xmm0,4), %%xmm2\n\t"
      "vmovdqu %%ymm2, (%[out])\n\t"
      "vmovdqu %%xmm1, 32(%[out])\n\t"
      :
      : [indices] "r"(Indices), [mask] "r"(InitialMask), [dest] "r"(InitialDest), [base] "r"(PageEnd - 1), [out] "r"(Out)
      : "xmm0", "xmm1", "ymm2", "memory");
  }

  if (munmap((void*)Mapping, PageSize * 2) != 0) {
    return 23;
  }
  if (HandlerStatus != 0 || HandlerCount != 1) {
    return 24 + HandlerStatus;
  }
  if (OverwriteDestination) {
    if (Out[0] != 0 || Out[1] != 0 || Out[2] != 0 || Out[3] != 0) {
      return 44;
    }
  } else if (Out[0] != 0x11223344 || Out[1] != 0x55667788 || Out[2] != 0xbbbbbbbb || Out[3] != 0xcccccccc) {
    return 40;
  }
  if (Out[4] != 0 || Out[5] != 0 || Out[6] != 0 || Out[7] != 0) {
    return 41;
  }
  if (Out[8] != 0 || Out[9] != 0 || Out[10] != 0 || Out[11] != 0) {
    return 42;
  }
  return 0;
}

static int Run256(void) {
  uintptr_t Mapping;
  size_t PageSize;
  int Result = PrepareWindow(&Mapping, &PageSize);
  if (Result) {
    return Result;
  }

  uint32_t* const PageEnd = (uint32_t*)(Mapping + PageSize);
  for (unsigned Lane = 0; Lane < 4; ++Lane) {
    PageEnd[(int)Lane - 4] = 0x10000000 + Lane;
  }
  PageEnd[0] = 0x10000004;
  if (mprotect((void*)(Mapping + PageSize), PageSize, PROT_NONE) != 0) {
    munmap((void*)Mapping, PageSize * 2);
    return 25;
  }

  const int32_t Indices[8] = {0, 1, 2, 3, 4, INT32_MAX, INT32_MAX, INT32_MAX};
  const uint32_t InitialMask[8] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 0, 0, 0};
  const uint32_t InitialDest[8] = {0xdead0000, 0xdead0001, 0xdead0002, 0xdead0003, 0xaaaaaaaa, 0x20000005, 0x20000006, 0x20000007};
  uint32_t Out[16] = {};
  ActiveCase = Case256;
  HandlerCount = 0;
  HandlerStatus = 0;
  GuardAddress = Mapping + PageSize;
  ExpectedInstruction = (uintptr_t)gather256_fault;

  __asm__ volatile(
    "vmovdqu (%[indices]), %%ymm0\n\t"
    "vmovdqu (%[mask]), %%ymm1\n\t"
    "vmovdqu (%[dest]), %%ymm2\n\t"
    ".global gather256_fault\n"
    "gather256_fault:\n\t"
    "vpgatherdd %%ymm1, (%[base],%%ymm0,4), %%ymm2\n\t"
    "vmovdqu %%ymm2, (%[out])\n\t"
    "vmovdqu %%ymm1, 32(%[out])\n\t"
    :
    : [indices] "r"(Indices), [mask] "r"(InitialMask), [dest] "r"(InitialDest), [base] "r"(PageEnd - 4), [out] "r"(Out)
    : "ymm0", "ymm1", "ymm2", "memory");

  if (munmap((void*)Mapping, PageSize * 2) != 0) {
    return 26;
  }
  if (HandlerStatus != 0 || HandlerCount != 1) {
    return 27 + HandlerStatus;
  }
  for (unsigned Lane = 0; Lane < 4; ++Lane) {
    if (Out[Lane] != 0x10000000 + Lane || Out[8 + Lane] != 0) {
      return 50;
    }
  }
  if (Out[4] != 0x10000004 || Out[12] != 0) {
    return 51;
  }
  for (unsigned Lane = 5; Lane < 8; ++Lane) {
    if (Out[Lane] != 0x20000000 + Lane || Out[8 + Lane] != 0) {
      return 52;
    }
  }
  return 0;
}

static int RunQPS(void) {
  uintptr_t Mapping;
  size_t PageSize;
  int Result = PrepareWindow(&Mapping, &PageSize);
  if (Result) {
    return Result;
  }

  uint32_t* const PageEnd = (uint32_t*)(Mapping + PageSize);
  PageEnd[-1] = 0x76543210;
  PageEnd[0] = 0x87654321;
  if (mprotect((void*)(Mapping + PageSize), PageSize, PROT_NONE) != 0) {
    munmap((void*)Mapping, PageSize * 2);
    return 28;
  }

  const int64_t Indices[2] = {0, 1};
  const uint32_t InitialMask[4] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
  const uint32_t InitialDest[8] = {0xdead0000, 0xaaaaaaaa, 0xbbbbbbbb, 0xcccccccc,
                                   0x11111111, 0x22222222, 0x33333333, 0x44444444};
  uint32_t Out[12] = {};
  ActiveCase = CaseQPS;
  HandlerCount = 0;
  HandlerStatus = 0;
  GuardAddress = Mapping + PageSize;
  ExpectedInstruction = (uintptr_t)gatherqps_fault;

  __asm__ volatile(
    "vmovdqu (%[indices]), %%xmm0\n\t"
    "vmovdqu (%[mask]), %%xmm1\n\t"
    "vmovdqu (%[dest]), %%ymm2\n\t"
    ".global gatherqps_fault\n"
    "gatherqps_fault:\n\t"
    "vgatherqps %%xmm1, (%[base],%%xmm0,4), %%xmm2\n\t"
    "vmovdqu %%ymm2, (%[out])\n\t"
    "vmovdqu %%xmm1, 32(%[out])\n\t"
    :
    : [indices] "r"(Indices), [mask] "r"(InitialMask), [dest] "r"(InitialDest), [base] "r"(PageEnd - 1), [out] "r"(Out)
    : "xmm0", "xmm1", "ymm2", "memory");

  if (munmap((void*)Mapping, PageSize * 2) != 0) {
    return 29;
  }
  if (HandlerStatus != 0 || HandlerCount != 1) {
    return 30 + HandlerStatus;
  }

  const unsigned DestYMMHighZero = memcmp(QPSFaultYMMHigh, (uint8_t[16]){}, sizeof(QPSFaultYMMHigh)) == 0;
  const unsigned MaskYMMHighZero = memcmp(QPSFaultMaskYMMHigh, (uint8_t[16]){}, sizeof(QPSFaultMaskYMMHigh)) == 0;
  printf("QPS partial: dest=%08x,%08x,%08x,%08x mask=%08x,%08x,%08x,%08x ymm_hi_zero=%u mask_ymm_hi_zero=%u\n",
         QPSFaultDest[0], QPSFaultDest[1],
         QPSFaultDest[2], QPSFaultDest[3], QPSFaultMask[0], QPSFaultMask[1], QPSFaultMask[2], QPSFaultMask[3],
         DestYMMHighZero, MaskYMMHighZero);

  if (Out[0] != 0x76543210 || Out[1] != 0x87654321 || Out[2] != 0 || Out[3] != 0 || Out[4] != 0 || Out[5] != 0 || Out[6] != 0 ||
      Out[7] != 0 || Out[8] != 0 || Out[9] != 0 || Out[10] != 0 || Out[11] != 0) {
    return 43;
  }

  return 0;
}

static int RunQPS256HighIndex(void) {
  uintptr_t Mapping;
  size_t PageSize;
  int Result = PrepareWindow(&Mapping, &PageSize);
  if (Result) {
    return Result;
  }

  uint32_t* const PageEnd = (uint32_t*)(Mapping + PageSize);
  PageEnd[-2] = 0x76543210;
  PageEnd[-1] = 0x87654321;
  if (mprotect((void*)(Mapping + PageSize), PageSize, PROT_NONE) != 0) {
    munmap((void*)Mapping, PageSize * 2);
    return 35;
  }

  // VEX.256 supplies four qword indices while QPS updates an XMM destination.
  // The third index faults after the first two lanes have committed.
  const int64_t Indices[4] = {0, 1, 2, 3};
  const uint32_t InitialMask[4] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
  const uint32_t InitialDest[4] = {0xdead0000, 0xdead0001, 0xbbbbbbbb, 0xcccccccc};
  uint32_t Out[12] = {};
  ActiveCase = CaseQPS256HighIndex;
  HandlerCount = 0;
  HandlerStatus = 0;
  GuardAddress = Mapping + PageSize;
  ExpectedInstruction = (uintptr_t)gatherqps_high_fault;

  __asm__ volatile(
    "vmovdqu (%[indices]), %%ymm0\n\t"
    "vmovdqu (%[mask]), %%xmm1\n\t"
    "vmovdqu (%[dest]), %%xmm2\n\t"
    ".global gatherqps_high_fault\n"
    "gatherqps_high_fault:\n\t"
    "vgatherqps %%xmm1, (%[base],%%ymm0,4), %%xmm2\n\t"
    "vmovdqu %%ymm2, (%[out])\n\t"
    "vmovdqu %%xmm1, 32(%[out])\n\t"
    :
    : [indices] "r"(Indices), [mask] "r"(InitialMask), [dest] "r"(InitialDest), [base] "r"(PageEnd - 2), [out] "r"(Out)
    : "ymm0", "xmm1", "ymm2", "memory");

  if (munmap((void*)Mapping, PageSize * 2) != 0) {
    return 36;
  }
  if (HandlerStatus != 0 || HandlerCount != 1) {
    return 37 + HandlerStatus;
  }

  const unsigned DestYMMHighZero = memcmp(QPS256FaultYMMHigh, (uint8_t[16]){}, sizeof(QPS256FaultYMMHigh)) == 0;
  const unsigned MaskYMMHighZero = memcmp(QPS256FaultMaskYMMHigh, (uint8_t[16]){}, sizeof(QPS256FaultMaskYMMHigh)) == 0;
  printf("QPS256 high-index partial: dest=%08x,%08x,%08x,%08x mask=%08x,%08x,%08x,%08x ymm_hi_zero=%u mask_ymm_hi_zero=%u\n",
         QPS256FaultDest[0], QPS256FaultDest[1], QPS256FaultDest[2], QPS256FaultDest[3], QPS256FaultMask[0],
         QPS256FaultMask[1], QPS256FaultMask[2], QPS256FaultMask[3], DestYMMHighZero, MaskYMMHighZero);

  if (Out[0] != 0x76543210 || Out[1] != 0x87654321 || Out[2] != 0 || Out[3] != 0 ||
      Out[4] != 0 || Out[5] != 0 || Out[6] != 0 || Out[7] != 0 ||
      Out[8] != 0 || Out[9] != 0 || Out[10] != 0 || Out[11] != 0) {
    return 38;
  }
  return 0;
}

int main(void) {
  __builtin_cpu_init();
  if (!__builtin_cpu_supports("avx2")) {
    return 77;
  }

  struct sigaction Action = {};
  sigemptyset(&Action.sa_mask);
  Action.sa_sigaction = GatherFaultHandler;
  Action.sa_flags = SA_SIGINFO;
  if (sigaction(SIGSEGV, &Action, NULL) != 0) {
    return 78;
  }

  int Result = Run128(0);
  if (Result != 0) {
    return Result;
  }
  Result = Run128(1);
  if (Result != 0) {
    return Result;
  }
  Result = Run256();
  if (Result != 0) {
    return Result;
  }
  Result = RunQPS();
  if (Result != 0) {
    return Result;
  }
  return RunQPS256HighIndex();
}
