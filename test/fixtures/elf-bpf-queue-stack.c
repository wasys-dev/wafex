// SPDX-License-Identifier: MIT
#include <errno.h>
#include <linux/bpf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NR_CLOSE 3
#define NR_WRITE 1
#define NR_EXIT 60
#define NR_BPF 321

static int MapFDs[2] = {-1, -1};
static const char SuccessText[] = "BPF_QUEUE_STACK_OK\n";
static const char FailureText[] = "BPF_QUEUE_STACK_FAIL\n";

_Static_assert(sizeof(uint64_t) == 8, "queue/stack value ABI");
_Static_assert(offsetof(union bpf_attr, map_type) == 0, "map create ABI");
_Static_assert(offsetof(union bpf_attr, key) == 8, "element key ABI");
_Static_assert(offsetof(union bpf_attr, value) == 16, "element value ABI");
_Static_assert(offsetof(union bpf_attr, flags) == 24, "element flags ABI");

static inline long Syscall3(long Number, long A1, long A2, long A3) {
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(A1), "S"(A2), "d"(A3) : "rcx", "r11", "memory");
  return Result;
}

static inline long BPFCall(uint32_t Command, union bpf_attr *Attribute, uint32_t Size) {
  return Syscall3(NR_BPF, (long)Command, (long)(uintptr_t)Attribute, (long)Size);
}

static inline bool IsError(long Result) {
  return Result < 0 && Result >= -4095;
}

static int CreateQueueStack(uint32_t Type) {
  union bpf_attr Attribute = {};
  Attribute.map_type = Type;
  Attribute.key_size = 0;
  Attribute.value_size = sizeof(uint64_t);
  Attribute.max_entries = 4;
  const long Result = BPFCall(BPF_MAP_CREATE, &Attribute, 20);
  return IsError(Result) || Result > INT32_MAX ? -1 : (int)Result;
}

static long Update(int FD, const void *Key, uint64_t Value, uint64_t Flags) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)Key;
  Attribute.value = (uint64_t)(uintptr_t)&Value;
  Attribute.flags = Flags;
  return BPFCall(BPF_MAP_UPDATE_ELEM, &Attribute, 32);
}

static long Peek(int FD, const void *Key, uint64_t *Value, uint64_t Flags) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)Key;
  Attribute.value = (uint64_t)(uintptr_t)Value;
  Attribute.flags = Flags;
  return BPFCall(BPF_MAP_LOOKUP_ELEM, &Attribute, 32);
}

static long Pop(int FD, const void *Key, uint64_t *Value, uint64_t Flags) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)Key;
  Attribute.value = (uint64_t)(uintptr_t)Value;
  Attribute.flags = Flags;
  return BPFCall(BPF_MAP_LOOKUP_AND_DELETE_ELEM, &Attribute, 32);
}

__attribute__((noreturn)) static void Finish(int Status, const char *Text, size_t Length) {
  for (size_t Index = 0; Index < sizeof(MapFDs) / sizeof(MapFDs[0]); ++Index) {
    if (MapFDs[Index] >= 0) {
      (void)Syscall3(NR_CLOSE, MapFDs[Index], 0, 0);
      MapFDs[Index] = -1;
    }
  }
  (void)Syscall3(NR_WRITE, 1, (long)(uintptr_t)Text, (long)Length);
  __asm__ volatile("syscall" : : "a"(NR_EXIT), "D"((long)Status) : "rcx", "r11", "memory");
  __builtin_unreachable();
}

__attribute__((used, noinline, noreturn)) void RunTest(void);

__attribute__((naked, noreturn)) void _start(void) {
  __asm__ volatile("andq $-16, %rsp\n\tcall RunTest\n\tud2");
}

__attribute__((used, noinline, noreturn)) void RunTest(void) {
  MapFDs[0] = CreateQueueStack(BPF_MAP_TYPE_QUEUE);
  MapFDs[1] = CreateQueueStack(BPF_MAP_TYPE_STACK);
  if (MapFDs[0] < 0 || MapFDs[1] < 0) {
    Finish(10, FailureText, sizeof(FailureText) - 1);
  }

  uint64_t Value = 0;
  if (Update(MapFDs[0], NULL, 11, BPF_ANY) != 0 || Update(MapFDs[0], NULL, 22, BPF_ANY) != 0 ||
      Peek(MapFDs[0], NULL, &Value, 0) != 0 || Value != 11 || Pop(MapFDs[0], NULL, &Value, 0) != 0 || Value != 11 ||
      Pop(MapFDs[0], NULL, &Value, 0) != 0 || Value != 22 || Pop(MapFDs[0], NULL, &Value, 0) != -ENOENT) {
    Finish(11, FailureText, sizeof(FailureText) - 1);
  }

  const uint32_t NonNullKey = 0;
  if (Update(MapFDs[0], &NonNullKey, 33, BPF_ANY) != -EINVAL ||
      Update(MapFDs[0], NULL, 33, BPF_NOEXIST) != -EINVAL || Pop(MapFDs[0], NULL, &Value, 0) != -ENOENT) {
    Finish(12, FailureText, sizeof(FailureText) - 1);
  }

  if (Update(MapFDs[1], NULL, 41, BPF_ANY) != 0 || Update(MapFDs[1], NULL, 42, BPF_ANY) != 0 ||
      Peek(MapFDs[1], NULL, &Value, 0) != 0 || Value != 42 || Pop(MapFDs[1], NULL, &Value, 0) != 0 || Value != 42 ||
      Peek(MapFDs[1], NULL, &Value, 0) != 0 || Value != 41) {
    Finish(13, FailureText, sizeof(FailureText) - 1);
  }

  if (Pop(MapFDs[1], NULL, &Value, BPF_F_LOCK) != -EINVAL ||
      Pop(MapFDs[1], NULL, &Value, 0) != 0 || Value != 41 ||
      Pop(MapFDs[1], NULL, &Value, 0) != -ENOENT) {
    Finish(14, FailureText, sizeof(FailureText) - 1);
  }

  Finish(7, SuccessText, sizeof(SuccessText) - 1);
}
