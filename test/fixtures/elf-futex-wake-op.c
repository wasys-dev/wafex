// SPDX-License-Identifier: MIT
// Native reference build:
//   cc -O2 test/fixtures/elf-futex-wake-op.c -o /tmp/elf-futex-wake-op
//   /tmp/elf-futex-wake-op
// A FEX/Wasm run passes --expect-fex for the current address-space boundary.
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static uint32_t WakeWord __attribute__((aligned(4))) = 0x12345678;
static uint32_t AtomicWord __attribute__((aligned(4)));

static int Fail(const char* Stage) {
  fprintf(stderr, "futex-wake-op failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}

static long WakeOp(const uint32_t* WakeAddress, int Operation, uint32_t WakeCount,
                   uint64_t WakeCount2, uint32_t* AtomicAddress, uint32_t EncodedOperation) {
  errno = 0;
  return syscall(SYS_futex, (unsigned long)(uintptr_t)WakeAddress, (unsigned long)Operation,
                 (unsigned long)WakeCount, (unsigned long)WakeCount2,
                 (unsigned long)(uintptr_t)AtomicAddress, (unsigned long)EncodedOperation);
}

static int IsError(long Result, int Error) {
  return Result == -1 && errno == Error;
}

static uint32_t EncodeFutexOp(uint32_t Operation, int Operand, uint32_t Comparison, int CompareValue) {
  return ((Operation & 0xfU) << 28) | ((Comparison & 0xfU) << 24) |
         (((uint32_t)Operand & 0xfffU) << 12) | ((uint32_t)CompareValue & 0xfffU);
}

static int CheckOperation(uint32_t OldValue, int Operation, int Operand, int Comparison, int CompareValue,
                          uint32_t ExpectedValue, const char* Stage) {
  AtomicWord = OldValue;
  const long Result = WakeOp(&WakeWord, FUTEX_WAKE_OP_PRIVATE, 0, 0, &AtomicWord,
                             EncodeFutexOp((uint32_t)Operation, Operand, (uint32_t)Comparison, CompareValue));
  if (Result != 0 || AtomicWord != ExpectedValue) {
    return Fail(Stage);
  }
  return 0;
}

int main(int Argc, char** Argv) {
  const int ExpectFEX = Argc > 1 && strcmp(Argv[1], "--expect-fex") == 0;

  if (CheckOperation(7, FUTEX_OP_SET, 0x123, FUTEX_OP_CMP_EQ, 7, 0x123, "SET and compare equal") != 0) {
    return 1;
  }
  if (CheckOperation(0x10, FUTEX_OP_ADD, -2, FUTEX_OP_CMP_EQ, 0x10, 0x0e, "signed ADD operand") != 0) {
    return 1;
  }
  if (CheckOperation(1, FUTEX_OP_OR | FUTEX_OP_OPARG_SHIFT, 5, FUTEX_OP_CMP_EQ, 1, 0x21, "shifted OR operand") != 0) {
    return 1;
  }
  if (CheckOperation(7, FUTEX_OP_ANDN, -3, FUTEX_OP_CMP_GE, 1, 2, "signed ANDN operand") != 0) {
    return 1;
  }
  if (CheckOperation(0x55, FUTEX_OP_XOR, -1, FUTEX_OP_CMP_NE, 0, 0xffffffaa, "XOR wrapping result") != 0) {
    return 1;
  }
  if (CheckOperation(0, FUTEX_OP_OR | FUTEX_OP_OPARG_SHIFT, -1, FUTEX_OP_CMP_EQ, 0, 0x80000000,
                     "negative shift count masks to 31") != 0) {
    return 1;
  }

  // A valid RMW precedes comparison-code validation in the Linux helper.
  AtomicWord = 9;
  errno = 0;
  if (!IsError(WakeOp(&WakeWord, FUTEX_WAKE_OP_PRIVATE, 0, 0, &AtomicWord,
                      EncodeFutexOp(FUTEX_OP_ADD, 3, 6, 0)), ENOSYS) || AtomicWord != 12) {
    return Fail("invalid comparison follows RMW");
  }

  // An unknown operation is rejected after key checks and does not modify the
  // second word.
  AtomicWord = 0x55;
  errno = 0;
  const uint32_t InvalidOperation = (7U << 28) | (FUTEX_OP_CMP_EQ << 24) | (1U << 12);
  if (!IsError(WakeOp(&WakeWord, FUTEX_WAKE_OP_PRIVATE, 0, 0, &AtomicWord, InvalidOperation), ENOSYS) ||
      AtomicWord != 0x55) {
    return Fail("unknown operation before RMW");
  }

  AtomicWord = 0x1234;
  errno = 0;
  if (!IsError(WakeOp(&WakeWord, FUTEX_WAKE_OP_PRIVATE, 0, 0,
                      (uint32_t*)(uintptr_t)UINT64_C(0x0001000000000000), InvalidOperation), EFAULT) ||
      AtomicWord != 0x1234) {
    return Fail("second address fault precedes operation decode");
  }
  errno = 0;
  if (!IsError(WakeOp((const uint32_t*)((uintptr_t)&WakeWord + 1), FUTEX_WAKE_OP_PRIVATE, 0, 0,
                      &AtomicWord, EncodeFutexOp(FUTEX_OP_ADD, 1, FUTEX_OP_CMP_EQ, 0)), EINVAL) ||
      AtomicWord != 0x1234) {
    return Fail("first address alignment fault prevents RMW");
  }

  uint32_t* NoAccess = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (NoAccess == MAP_FAILED) {
    return Fail("PROT_NONE mmap");
  }
  AtomicWord = 4;
  errno = 0;
  if (WakeOp(NoAccess, FUTEX_WAKE_OP_PRIVATE, 0, 0, &AtomicWord,
             EncodeFutexOp(FUTEX_OP_ADD, 2, FUTEX_OP_CMP_EQ, 4)) != 0 || AtomicWord != 6) {
    return Fail("private first key uses numeric address only");
  }
  AtomicWord = 4;
  errno = 0;
  if (!IsError(WakeOp(&WakeWord, FUTEX_WAKE_OP_PRIVATE, 0, 0, NoAccess, InvalidOperation), ENOSYS) || AtomicWord != 4) {
    return Fail("invalid operation precedes second-word memory access");
  }
  errno = 0;
  if (!IsError(WakeOp(&WakeWord, FUTEX_WAKE_OP_PRIVATE, 0, 0, NoAccess,
                      EncodeFutexOp(FUTEX_OP_ADD, 1, FUTEX_OP_CMP_EQ, 4)), EFAULT)) {
    return Fail("valid operation faults on PROT_NONE second word");
  }
  if (munmap(NoAccess, 4096) != 0) {
    return Fail("PROT_NONE munmap");
  }

  puts(ExpectFEX ? "FEX_FUTEX_WAKE_OP_OK" : "NATIVE_FUTEX_WAKE_OP_OK");
  return 7;
}
