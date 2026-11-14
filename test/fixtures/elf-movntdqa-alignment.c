// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

extern void movntdqa_probe(const void *source, void *destination);
extern char movntdqa_fault_instruction[];
extern char movntdqa_fault_resume[];
extern void movntdqa256_probe(const void *source, void *destination);
extern char movntdqa256_fault_instruction[];
extern char movntdqa256_fault_resume[];

static volatile sig_atomic_t FaultCount;
static volatile sig_atomic_t FaultSignal;
static volatile sig_atomic_t FaultCode;
static volatile uintptr_t FaultAddress;
static volatile uintptr_t FaultRIP;
static uintptr_t ExpectedFaultRIP;

__attribute__((aligned(16))) static const uint64_t Sentinel[2] = {
  0x0123456789abcdefULL,
  0xfedcba9876543210ULL,
};
__attribute__((aligned(32))) static const uint8_t AlignedInput[64] = {
  0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
  0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
  0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe,
  0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01,
  0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
  0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10,
  0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa, 0x99, 0x88,
  0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 0x00,
};
__attribute__((aligned(32))) static const uint64_t Sentinel256[4] = {
  0x1020304050607080ULL,
  0x90a0b0c0d0e0f000ULL,
  0xf0e0d0c0b0a09080ULL,
  0x8070605040302010ULL,
};

__attribute__((noinline)) static void FaultHandler(int Signal, siginfo_t *Info, void *Context) {
  ucontext_t *UContext = Context;
  FaultCount++;
  FaultSignal = Signal;
  FaultCode = Info->si_code;
  FaultAddress = (uintptr_t)Info->si_addr;
  FaultRIP = (uintptr_t)UContext->uc_mcontext.gregs[REG_RIP];
  if (FaultRIP != ExpectedFaultRIP) {
    _Exit(90);
  }

  // Resume after the faulting instruction so the assembly probe stores the
  // unchanged XMM0/YMM0 destination.
  const uintptr_t ResumeRIP = FaultRIP == (uintptr_t)movntdqa_fault_instruction ?
                                (uintptr_t)movntdqa_fault_resume : (uintptr_t)movntdqa256_fault_resume;
  UContext->uc_mcontext.gregs[REG_RIP] = (greg_t)ResumeRIP;
}

__asm__(
  ".pushsection .text\n"
  ".globl movntdqa_probe\n"
  ".type movntdqa_probe,@function\n"
  "movntdqa_probe:\n"
  "  movdqa movntdqa_sentinel(%rip), %xmm0\n"
  ".globl movntdqa_fault_instruction\n"
  "movntdqa_fault_instruction:\n"
  "  movntdqa (%rdi), %xmm0\n"
  ".globl movntdqa_fault_resume\n"
  "movntdqa_fault_resume:\n"
  "  movdqu %xmm0, (%rsi)\n"
  "  ret\n"
  ".size movntdqa_probe, .-movntdqa_probe\n"
  ".globl movntdqa256_probe\n"
  ".type movntdqa256_probe,@function\n"
  "movntdqa256_probe:\n"
  "  vmovdqa movntdqa_sentinel256(%rip), %ymm0\n"
  ".globl movntdqa256_fault_instruction\n"
  "movntdqa256_fault_instruction:\n"
  "  vmovntdqa (%rdi), %ymm0\n"
  ".globl movntdqa256_fault_resume\n"
  "movntdqa256_fault_resume:\n"
  "  vmovdqu %ymm0, (%rsi)\n"
  "  vzeroupper\n"
  "  ret\n"
  ".size movntdqa256_probe, .-movntdqa256_probe\n"
  ".popsection\n"
  ".pushsection .rodata\n"
  ".p2align 4\n"
  "movntdqa_sentinel:\n"
  "  .quad 0x0123456789abcdef\n"
  "  .quad 0xfedcba9876543210\n"
  ".p2align 5\n"
  "movntdqa_sentinel256:\n"
  "  .quad 0x1020304050607080\n"
  "  .quad 0x90a0b0c0d0e0f000\n"
  "  .quad 0xf0e0d0c0b0a09080\n"
  "  .quad 0x8070605040302010\n"
  ".popsection\n");

int main(void) {
  struct sigaction Action = {0};
  Action.sa_sigaction = FaultHandler;
  Action.sa_flags = SA_SIGINFO;
  sigemptyset(&Action.sa_mask);
  if (sigaction(SIGSEGV, &Action, NULL) != 0) {
    perror("sigaction");
    return 1;
  }

  uint8_t Result[16] __attribute__((aligned(16)));
  memset(Result, 0, sizeof(Result));
  movntdqa_probe(AlignedInput, Result);
  if (memcmp(Result, AlignedInput, sizeof(Result)) != 0) {
    fputs("aligned MOVNTDQA result mismatch\n", stderr);
    return 2;
  }

  memset(Result, 0, sizeof(Result));
  ExpectedFaultRIP = (uintptr_t)movntdqa_fault_instruction;
  movntdqa_probe(AlignedInput + 1, Result);
  if (FaultCount != 1 || FaultSignal != SIGSEGV || FaultCode != SI_KERNEL || FaultAddress != 0 ||
      FaultRIP != (uintptr_t)movntdqa_fault_instruction) {
    fprintf(stderr, "MOVNTDQA fault mismatch: count=%d signal=%d code=%d addr=%#lx rip=%#lx expected-rip=%#lx\n",
            FaultCount, FaultSignal, FaultCode, (unsigned long)FaultAddress, (unsigned long)FaultRIP,
            (unsigned long)(uintptr_t)movntdqa_fault_instruction);
    return 3;
  }
  if (memcmp(Result, Sentinel, sizeof(Result)) != 0) {
    fputs("MOVNTDQA fault changed the destination vector\n", stderr);
    return 4;
  }
#ifdef MOVNTDQA_NATIVE_DIAGNOSTICS
  fprintf(stderr, "native MOVNTDQA SIGSEGV: si_code=%d si_addr=%#lx RIP=%#lx destination=unchanged\n",
          FaultCode, (unsigned long)FaultAddress, (unsigned long)FaultRIP);
#endif

  uint8_t Result256[32] __attribute__((aligned(32)));
  memset(Result256, 0, sizeof(Result256));
  movntdqa256_probe(AlignedInput, Result256);
  if (memcmp(Result256, AlignedInput, sizeof(Result256)) != 0) {
    fputs("aligned VMOVNTDQA result mismatch\n", stderr);
    return 5;
  }

  memset(Result256, 0, sizeof(Result256));
  ExpectedFaultRIP = (uintptr_t)movntdqa256_fault_instruction;
  movntdqa256_probe(AlignedInput + 16, Result256);
  if (FaultCount != 2 || FaultSignal != SIGSEGV || FaultCode != SI_KERNEL || FaultAddress != 0 ||
      FaultRIP != (uintptr_t)movntdqa256_fault_instruction) {
    fprintf(stderr, "VMOVNTDQA fault mismatch: count=%d signal=%d code=%d addr=%#lx rip=%#lx expected-rip=%#lx\n",
            FaultCount, FaultSignal, FaultCode, (unsigned long)FaultAddress, (unsigned long)FaultRIP,
            (unsigned long)(uintptr_t)movntdqa256_fault_instruction);
    return 6;
  }
  if (memcmp(Result256, Sentinel256, sizeof(Result256)) != 0) {
    fputs("VMOVNTDQA fault changed the destination vector\n", stderr);
    for (size_t Index = 0; Index < sizeof(Result256); ++Index) {
      fprintf(stderr, "%02x%s", Result256[Index], (Index & 15) == 15 ? "\n" : " ");
    }
    return 8;
  }

#ifdef MOVNTDQA_NATIVE_DIAGNOSTICS
  fprintf(stderr, "native VMOVNTDQA SIGSEGV: si_code=%d si_addr=%#lx RIP=%#lx destination=unchanged\n",
          FaultCode, (unsigned long)FaultAddress, (unsigned long)FaultRIP);
#endif
  puts("MOVNTDQA_ALIGNMENT_OK");
  return 7;
}
