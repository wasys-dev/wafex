// SPDX-License-Identifier: MIT
#include <linux/bpf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NR_WRITE 1
#define NR_CLOSE 3
#define NR_EXIT 60
#define NR_BPF 321

_Static_assert(sizeof(struct bpf_insn) == 8, "Linux BPF instruction ABI");
_Static_assert(offsetof(union bpf_attr, batch.count) == 32, "Linux BPF batch count ABI");
_Static_assert(offsetof(union bpf_attr, batch.flags) == 48, "Linux BPF batch flags ABI");

static inline long Syscall3(long Number, long A1, long A2, long A3) {
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(A1), "S"(A2), "d"(A3) : "rcx", "r11", "memory");
  return Result;
}

static inline long BPFCall(uint32_t Command, union bpf_attr *Attribute, uint32_t Size) {
  return Syscall3(NR_BPF, (long)Command, (long)(uintptr_t)Attribute, (long)Size);
}

__attribute__((noreturn)) static void Finish(uint32_t MapFD, int Status, const char *Text, size_t Length) {
  if (MapFD != UINT32_MAX) {
    (void)Syscall3(NR_CLOSE, (long)MapFD, 0, 0);
  }
  (void)Syscall3(NR_WRITE, 1, (long)(uintptr_t)Text, (long)Length);
  __asm__ volatile("syscall" : : "a"(NR_EXIT), "D"((long)Status) : "rcx", "r11", "memory");
  __builtin_unreachable();
}

static const char SuccessText[] = "BPF_LOOKUP_BATCH_OK\n";
static const char FailureText[] = "BPF_LOOKUP_BATCH_FAIL\n";

__attribute__((used, noinline, noreturn)) void RunTest(void);

__attribute__((naked, noreturn)) void _start(void) {
  __asm__ volatile("andq $-16, %rsp\n\tcall RunTest\n\tud2");
}

__attribute__((used, noinline, noreturn)) void RunTest(void) {
  static const uint32_t InputKeys[] = {0x111U, 0x222U, 0x333U};
  static const uint32_t InputValues[] = {101U, 202U, 303U};
  uint32_t OutputKeys[4] = {};
  uint32_t OutputValues[4] = {};
  uint32_t AliasOutputKeys[64] = {};
  uint32_t AliasOutputValues[64] = {};
  uint32_t BatchCursor = 0;
  uint32_t AliasBatchCursor = 0;
  uint32_t Seen = 0;

  union bpf_attr Attribute = {};
  Attribute.map_type = BPF_MAP_TYPE_HASH;
  Attribute.key_size = sizeof(uint32_t);
  Attribute.value_size = sizeof(uint32_t);
  Attribute.max_entries = 4;
  long Result = BPFCall(BPF_MAP_CREATE, &Attribute, 20);
  if (Result < 0 || Result > UINT32_MAX) {
    Finish(UINT32_MAX, 11, FailureText, sizeof(FailureText) - 1);
  }
  const uint32_t MapFD = (uint32_t)Result;

  for (uint32_t Index = 0; Index < 3; ++Index) {
    Attribute = (union bpf_attr){};
    Attribute.map_fd = MapFD;
    Attribute.key = (uint64_t)(uintptr_t)&InputKeys[Index];
    Attribute.value = (uint64_t)(uintptr_t)&InputValues[Index];
    Attribute.flags = BPF_ANY;
    Result = BPFCall(BPF_MAP_UPDATE_ELEM, &Attribute, 32);
    if (Result != 0) {
      Finish(MapFD, 12, FailureText, sizeof(FailureText) - 1);
    }
  }

  bool ReachedEnd = false;
  for (uint32_t Call = 0; Call < 4; ++Call) {
    Attribute = (union bpf_attr){};
    Attribute.batch.in_batch = Call == 0 ? 0 : (uint64_t)(uintptr_t)&BatchCursor;
    Attribute.batch.out_batch = (uint64_t)(uintptr_t)&BatchCursor;
    Attribute.batch.keys = (uint64_t)(uintptr_t)OutputKeys;
    Attribute.batch.values = (uint64_t)(uintptr_t)OutputValues;
    Attribute.batch.count = 4;
    Attribute.batch.map_fd = MapFD;

    Result = BPFCall(BPF_MAP_LOOKUP_BATCH, &Attribute, 56);
    if (Result != 0 && Result != -2) {
      Finish(MapFD, 13, FailureText, sizeof(FailureText) - 1);
    }
    if (Attribute.batch.count > 4) {
      Finish(MapFD, 14, FailureText, sizeof(FailureText) - 1);
    }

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
        Finish(MapFD, 15, FailureText, sizeof(FailureText) - 1);
      }
      Seen |= Bit;
    }

    if (Result == -2) {
      ReachedEnd = true;
      break;
    }
  }

  if (!ReachedEnd || Seen != 7) {
    Finish(MapFD, 16, FailureText, sizeof(FailureText) - 1);
  }

  // Linux clears batch.count before reading batch.in_batch. Deliberately make
  // the input cursor alias that field: the lookup must start at cursor zero,
  // even though the requested count is 64. With max_entries=4, the hash map
  // has only four buckets, so reading the pre-clear count as the cursor would
  // incorrectly return ENOENT with no elements.
  Attribute = (union bpf_attr){};
  Attribute.batch.in_batch = (uint64_t)(uintptr_t)&Attribute.batch.count;
  Attribute.batch.out_batch = (uint64_t)(uintptr_t)&AliasBatchCursor;
  Attribute.batch.keys = (uint64_t)(uintptr_t)AliasOutputKeys;
  Attribute.batch.values = (uint64_t)(uintptr_t)AliasOutputValues;
  Attribute.batch.count = 64;
  Attribute.batch.map_fd = MapFD;
  Result = BPFCall(BPF_MAP_LOOKUP_BATCH, &Attribute, 56);
  if (Result != -2 || Attribute.batch.count != 3) {
    Finish(MapFD, 17, FailureText, sizeof(FailureText) - 1);
  }

  Seen = 0;
  for (uint32_t Index = 0; Index < Attribute.batch.count; ++Index) {
    uint32_t Bit = 0;
    if (AliasOutputKeys[Index] == InputKeys[0] && AliasOutputValues[Index] == InputValues[0]) {
      Bit = 1;
    } else if (AliasOutputKeys[Index] == InputKeys[1] && AliasOutputValues[Index] == InputValues[1]) {
      Bit = 2;
    } else if (AliasOutputKeys[Index] == InputKeys[2] && AliasOutputValues[Index] == InputValues[2]) {
      Bit = 4;
    }
    if (Bit == 0 || (Seen & Bit) != 0) {
      Finish(MapFD, 18, FailureText, sizeof(FailureText) - 1);
    }
    Seen |= Bit;
  }
  if (Seen != 7) {
    Finish(MapFD, 19, FailureText, sizeof(FailureText) - 1);
  }

  Finish(MapFD, 7, SuccessText, sizeof(SuccessText) - 1);
}
