// SPDX-License-Identifier: MIT
#include <errno.h>
#include <linux/bpf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NR_WRITE 1
#define NR_CLOSE 3
#define NR_MMAP 9
#define NR_MUNMAP 11
#define NR_EXIT 60
#define NR_BPF 321

#define PROT_READ_WRITE 3
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 0x20
#define PAGE_SIZE 4096
#define LINUX_ENOTSUPP 524

_Static_assert(sizeof(struct bpf_insn) == 8, "Linux BPF instruction ABI");
_Static_assert(offsetof(union bpf_attr, batch.count) == 32, "Linux BPF batch count ABI");
_Static_assert(offsetof(union bpf_attr, batch.keys) == 16, "Linux BPF batch key pointer ABI");
_Static_assert(offsetof(union bpf_attr, batch.flags) == 48, "Linux BPF batch flags ABI");

static uint32_t MapFDs[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};

static inline long Syscall3(long Number, long A1, long A2, long A3) {
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(A1), "S"(A2), "d"(A3) : "rcx", "r11", "memory");
  return Result;
}

static inline long Syscall6(long Number, long A1, long A2, long A3, long A4, long A5, long A6) {
  register long R10 __asm__("r10") = A4;
  register long R8 __asm__("r8") = A5;
  register long R9 __asm__("r9") = A6;
  long Result;
  __asm__ volatile("syscall"
                   : "=a"(Result)
                   : "a"(Number), "D"(A1), "S"(A2), "d"(A3), "r"(R10), "r"(R8), "r"(R9)
                   : "rcx", "r11", "memory");
  return Result;
}

static inline long BPFCall(uint32_t Command, union bpf_attr *Attribute, uint32_t Size) {
  return Syscall3(NR_BPF, (long)Command, (long)(uintptr_t)Attribute, (long)Size);
}

__attribute__((noreturn)) static void Finish(int Status, const char *Text, size_t Length) {
  for (size_t Index = 0; Index < sizeof(MapFDs) / sizeof(MapFDs[0]); ++Index) {
    if (MapFDs[Index] != UINT32_MAX) {
      (void)Syscall3(NR_CLOSE, (long)MapFDs[Index], 0, 0);
      MapFDs[Index] = UINT32_MAX;
    }
  }
  (void)Syscall3(NR_WRITE, 1, (long)(uintptr_t)Text, (long)Length);
  __asm__ volatile("syscall" : : "a"(NR_EXIT), "D"((long)Status) : "rcx", "r11", "memory");
  __builtin_unreachable();
}

static const char SuccessText[] = "BPF_DELETE_BATCH_OK\n";
static const char FailureText[] = "BPF_DELETE_BATCH_FAIL\n";

__attribute__((used, noinline, noreturn)) void RunTest(void);

__attribute__((naked, noreturn)) void _start(void) {
  __asm__ volatile("andq $-16, %rsp\n\tcall RunTest\n\tud2");
}

static uint32_t CreateMap(uint32_t Type) {
  union bpf_attr Attribute = {};
  Attribute.map_type = Type;
  Attribute.key_size = sizeof(uint32_t);
  Attribute.value_size = sizeof(uint32_t);
  Attribute.max_entries = 4;
  const long Result = BPFCall(BPF_MAP_CREATE, &Attribute, 20);
  return Result < 0 || (unsigned long)Result > UINT32_MAX ? UINT32_MAX : (uint32_t)Result;
}

static long UpdateElement(uint32_t MapFD, uint32_t Key, uint32_t Value) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = MapFD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)&Value;
  Attribute.flags = BPF_ANY;
  return BPFCall(BPF_MAP_UPDATE_ELEM, &Attribute, 32);
}

static long DeleteBatch(uint32_t MapFD, const uint32_t *Keys, uint32_t Count, uint32_t *OutputCount) {
  union bpf_attr Attribute = {};
  Attribute.batch.map_fd = MapFD;
  Attribute.batch.keys = (uint64_t)(uintptr_t)Keys;
  Attribute.batch.count = Count;
  const long Result = BPFCall(BPF_MAP_DELETE_BATCH, &Attribute, 56);
  *OutputCount = Attribute.batch.count;
  return Result;
}

static long Lookup(uint32_t MapFD, uint32_t Key, uint32_t *Value) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = MapFD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)Value;
  return BPFCall(BPF_MAP_LOOKUP_ELEM, &Attribute, 32);
}

static bool LookupEquals(uint32_t MapFD, uint32_t Key, uint32_t ExpectedValue) {
  uint32_t Value = UINT32_MAX;
  return Lookup(MapFD, Key, &Value) == 0 && Value == ExpectedValue;
}

__attribute__((used, noinline, noreturn)) void RunTest(void) {
  static const uint32_t Keys[] = {0, 1, 2};
  static const uint32_t Values[] = {101, 202, 303};

  MapFDs[0] = CreateMap(BPF_MAP_TYPE_HASH);
  MapFDs[1] = CreateMap(BPF_MAP_TYPE_LRU_HASH);
  MapFDs[2] = CreateMap(BPF_MAP_TYPE_ARRAY);
  if (MapFDs[0] == UINT32_MAX || MapFDs[1] == UINT32_MAX || MapFDs[2] == UINT32_MAX) {
    Finish(11, FailureText, sizeof(FailureText) - 1);
  }

  for (size_t MapIndex = 0; MapIndex < 3; ++MapIndex) {
    for (uint32_t Index = 0; Index < 3; ++Index) {
      if (UpdateElement(MapFDs[MapIndex], Keys[Index], Values[Index]) != 0) {
        Finish(12, FailureText, sizeof(FailureText) - 1);
      }
    }
  }

  uint32_t OutputCount = UINT32_MAX;
  const long HashDeleteResult = DeleteBatch(MapFDs[0], Keys, 3, &OutputCount);
  if (HashDeleteResult != 0 || OutputCount != 3) {
    Finish(13, FailureText, sizeof(FailureText) - 1);
  }
  for (uint32_t Index = 0; Index < 3; ++Index) {
    if (Lookup(MapFDs[0], Keys[Index], &OutputCount) != -ENOENT) {
      Finish(14, FailureText, sizeof(FailureText) - 1);
    }
  }

  OutputCount = UINT32_MAX;
  const long LruDeleteResult = DeleteBatch(MapFDs[1], Keys, 3, &OutputCount);
  if (LruDeleteResult != 0 || OutputCount != 3) {
    Finish(15, FailureText, sizeof(FailureText) - 1);
  }
  for (uint32_t Index = 0; Index < 3; ++Index) {
    if (Lookup(MapFDs[1], Keys[Index], &OutputCount) != -ENOENT) {
      Finish(16, FailureText, sizeof(FailureText) - 1);
    }
  }

  // batch.count is cleared before the key array is read. This must delete key
  // zero and leave key one present; a pre-clear snapshot would delete key one.
  if (UpdateElement(MapFDs[0], 0, 404) != 0 || UpdateElement(MapFDs[0], 1, 505) != 0) {
    Finish(17, FailureText, sizeof(FailureText) - 1);
  }
  union bpf_attr AliasAttribute = {};
  AliasAttribute.batch.map_fd = MapFDs[0];
  AliasAttribute.batch.keys = (uint64_t)(uintptr_t)&AliasAttribute.batch.count;
  AliasAttribute.batch.count = 1;
  if (BPFCall(BPF_MAP_DELETE_BATCH, &AliasAttribute, 56) != 0 || AliasAttribute.batch.count != 1 ||
      Lookup(MapFDs[0], 0, &OutputCount) != -ENOENT || !LookupEquals(MapFDs[0], 1, 505)) {
    Finish(18, FailureText, sizeof(FailureText) - 1);
  }

  // ARRAY maps have no map_delete_batch callback in the pinned kernel. The
  // syscall returns ENOTSUPP before clearing batch.count or reading keys.
  if (!LookupEquals(MapFDs[2], 0, Values[0])) {
    Finish(19, FailureText, sizeof(FailureText) - 1);
  }
  union bpf_attr ArrayDeleteAttribute = {};
  ArrayDeleteAttribute.batch.map_fd = MapFDs[2];
  ArrayDeleteAttribute.batch.keys = (uint64_t)(uintptr_t)Keys;
  ArrayDeleteAttribute.batch.count = 1;
  const long ArrayDeleteResult = BPFCall(BPF_MAP_DELETE_BATCH, &ArrayDeleteAttribute, 56);
  if (ArrayDeleteResult != -LINUX_ENOTSUPP || ArrayDeleteAttribute.batch.count != 1 ||
      !LookupEquals(MapFDs[2], 0, Values[0])) {
    Finish(20, FailureText, sizeof(FailureText) - 1);
  }

  // The first key is readable at the end of the first page; the following key
  // is unmapped. The batch must delete key three, return EFAULT, and publish
  // the one-entry completed prefix.
  if (UpdateElement(MapFDs[0], 3, 606) != 0) {
    Finish(21, FailureText, sizeof(FailureText) - 1);
  }
  const long MappingResult = Syscall6(NR_MMAP, 0, PAGE_SIZE * 2, PROT_READ_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (MappingResult < 0) {
    Finish(22, FailureText, sizeof(FailureText) - 1);
  }
  uint8_t *Mapping = (uint8_t *)(uintptr_t)MappingResult;
  uint32_t *BoundaryKeys = (uint32_t *)(void *)(Mapping + PAGE_SIZE - sizeof(uint32_t));
  BoundaryKeys[0] = 3;
  if (Syscall3(NR_MUNMAP, (long)(uintptr_t)(Mapping + PAGE_SIZE), PAGE_SIZE, 0) != 0) {
    Finish(23, FailureText, sizeof(FailureText) - 1);
  }
  uint32_t PartialCount = UINT32_MAX;
  const long PartialResult = DeleteBatch(MapFDs[0], BoundaryKeys, 2, &PartialCount);
  if (PartialResult != -EFAULT || PartialCount != 1 || Lookup(MapFDs[0], 3, &OutputCount) != -ENOENT) {
    Finish(24, FailureText, sizeof(FailureText) - 1);
  }
  if (Syscall3(NR_MUNMAP, (long)(uintptr_t)Mapping, PAGE_SIZE, 0) != 0) {
    Finish(25, FailureText, sizeof(FailureText) - 1);
  }

  Finish(7, SuccessText, sizeof(SuccessText) - 1);
}
