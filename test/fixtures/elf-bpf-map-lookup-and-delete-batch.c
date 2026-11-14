// SPDX-License-Identifier: MIT
#include <errno.h>
#include <linux/bpf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NR_WRITE 1
#define NR_CLOSE 3
#define NR_EXIT 60
#define NR_BPF 321

_Static_assert(sizeof(struct bpf_insn) == 8, "Linux BPF instruction ABI");
_Static_assert(BPF_MAP_LOOKUP_AND_DELETE_BATCH == 25, "BPF command ABI");
_Static_assert(offsetof(union bpf_attr, batch.in_batch) == 0, "BPF input cursor ABI");
_Static_assert(offsetof(union bpf_attr, batch.out_batch) == 8, "BPF output cursor ABI");
_Static_assert(offsetof(union bpf_attr, batch.keys) == 16, "BPF key array ABI");
_Static_assert(offsetof(union bpf_attr, batch.values) == 24, "BPF value array ABI");
_Static_assert(offsetof(union bpf_attr, batch.count) == 32, "BPF count ABI");
_Static_assert(offsetof(union bpf_attr, batch.map_fd) == 36, "BPF map fd ABI");
_Static_assert(offsetof(union bpf_attr, batch.flags) == 48, "BPF batch flags ABI");

static inline long Syscall3(long Number, long A1, long A2, long A3) {
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(A1), "S"(A2), "d"(A3)
                   : "rcx", "r11", "memory");
  return Result;
}

static inline long BPFCall(uint32_t Command, union bpf_attr *Attribute, uint32_t Size) {
  return Syscall3(NR_BPF, (long)Command, (long)(uintptr_t)Attribute, (long)Size);
}

static const char SuccessText[] = "BPF_LOOKUP_AND_DELETE_BATCH_OK\n";
static const char FailureText[] = "BPF_LOOKUP_AND_DELETE_BATCH_FAIL\n";
static uint32_t MapFD = UINT32_MAX;

__attribute__((noreturn)) static void Finish(int Status, const char *Text, size_t Length) {
  if (MapFD != UINT32_MAX) {
    (void)Syscall3(NR_CLOSE, (long)MapFD, 0, 0);
    MapFD = UINT32_MAX;
  }
  (void)Syscall3(NR_WRITE, 1, (long)(uintptr_t)Text, (long)Length);
  __asm__ volatile("syscall" : : "a"(NR_EXIT), "D"((long)Status) : "rcx", "r11", "memory");
  __builtin_unreachable();
}

static long Update(uint32_t Key, uint32_t Value) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = MapFD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)&Value;
  Attribute.flags = BPF_ANY;
  return BPFCall(BPF_MAP_UPDATE_ELEM, &Attribute, 32);
}

static long Lookup(uint32_t Key, uint32_t *Value) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = MapFD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)Value;
  return BPFCall(BPF_MAP_LOOKUP_ELEM, &Attribute, 32);
}

__attribute__((used, noinline, noreturn)) void RunTest(void);

__attribute__((naked, noreturn)) void _start(void) {
  __asm__ volatile("andq $-16, %rsp\n\tcall RunTest\n\tud2");
}

__attribute__((used, noinline, noreturn)) void RunTest(void) {
  static const uint32_t InputKeys[] = {0x111U, 0x222U, 0x333U};
  static const uint32_t InputValues[] = {101U, 202U, 303U};
  uint32_t OutputKeys[4] = {};
  uint32_t OutputValues[4] = {};
  uint32_t InputCursor = 0;
  uint32_t OutputCursor = UINT32_MAX;

  union bpf_attr Attribute = {};
  Attribute.map_type = BPF_MAP_TYPE_HASH;
  Attribute.key_size = sizeof(uint32_t);
  Attribute.value_size = sizeof(uint32_t);
  Attribute.max_entries = 4;
  long Result = BPFCall(BPF_MAP_CREATE, &Attribute, 20);
  if (Result < 0 || (unsigned long)Result > UINT32_MAX) {
    Finish(11, FailureText, sizeof(FailureText) - 1);
  }
  MapFD = (uint32_t)Result;

  for (uint32_t Index = 0; Index < 3; ++Index) {
    if (Update(InputKeys[Index], InputValues[Index]) != 0) {
      Finish(12, FailureText, sizeof(FailureText) - 1);
    }
  }

  Attribute = (union bpf_attr){};
  Attribute.batch.map_fd = MapFD;
  Attribute.batch.in_batch = (uint64_t)(uintptr_t)&InputCursor;
  Attribute.batch.out_batch = (uint64_t)(uintptr_t)&OutputCursor;
  Attribute.batch.keys = (uint64_t)(uintptr_t)OutputKeys;
  Attribute.batch.values = (uint64_t)(uintptr_t)OutputValues;
  Attribute.batch.count = 4;
  Result = BPFCall(BPF_MAP_LOOKUP_AND_DELETE_BATCH, &Attribute, 56);
  if (Result != -ENOENT || Attribute.batch.count != 3 || OutputCursor == UINT32_MAX) {
    Finish(13, FailureText, sizeof(FailureText) - 1);
  }

  uint32_t Seen = 0;
  for (uint32_t Index = 0; Index < Attribute.batch.count; ++Index) {
    uint32_t Bit = 0;
    if (OutputKeys[Index] == InputKeys[0] && OutputValues[Index] == InputValues[0]) {
      Bit = 1;
    } else if (OutputKeys[Index] == InputKeys[1] && OutputValues[Index] == InputValues[1]) {
      Bit = 2;
    } else if (OutputKeys[Index] == InputKeys[2] && OutputValues[Index] == InputValues[2]) {
      Bit = 4;
    }
    if (Bit == 0 || (Seen & Bit) != 0) {
      Finish(14, FailureText, sizeof(FailureText) - 1);
    }
    Seen |= Bit;
  }
  if (Seen != 7) {
    Finish(15, FailureText, sizeof(FailureText) - 1);
  }

  for (uint32_t Index = 0; Index < 3; ++Index) {
    uint32_t Value = UINT32_MAX;
    if (Lookup(InputKeys[Index], &Value) != -ENOENT || Value != UINT32_MAX) {
      Finish(16, FailureText, sizeof(FailureText) - 1);
    }
  }

  // The bucket entry is deleted and its key/value copied before the kernel
  // stores out_batch. A null out_batch therefore returns EFAULT with count
  // still zero, while the completed deletion and array writes remain visible.
  const uint32_t FaultKey = 0x444U;
  const uint32_t FaultValue = 404U;
  if (Update(FaultKey, FaultValue) != 0) {
    Finish(17, FailureText, sizeof(FailureText) - 1);
  }
  uint32_t FaultOutputKey = UINT32_MAX;
  uint32_t FaultOutputValue = UINT32_MAX;
  InputCursor = 0;
  Attribute = (union bpf_attr){};
  Attribute.batch.map_fd = MapFD;
  Attribute.batch.in_batch = (uint64_t)(uintptr_t)&InputCursor;
  Attribute.batch.out_batch = 0;
  Attribute.batch.keys = (uint64_t)(uintptr_t)&FaultOutputKey;
  Attribute.batch.values = (uint64_t)(uintptr_t)&FaultOutputValue;
  Attribute.batch.count = 1;
  Result = BPFCall(BPF_MAP_LOOKUP_AND_DELETE_BATCH, &Attribute, 56);
  uint32_t Value = UINT32_MAX;
  if (Result != -EFAULT || Attribute.batch.count != 0 || FaultOutputKey != FaultKey ||
      FaultOutputValue != FaultValue || Lookup(FaultKey, &Value) != -ENOENT || Value != UINT32_MAX) {
    Finish(18, FailureText, sizeof(FailureText) - 1);
  }

  Finish(7, SuccessText, sizeof(SuccessText) - 1);
}
