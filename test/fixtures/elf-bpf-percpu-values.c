// SPDX-License-Identifier: MIT
#include <errno.h>
#include <linux/bpf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NR_READ 0
#define NR_WRITE 1
#define NR_CLOSE 3
#define NR_OPENAT 257
#define NR_MMAP 9
#define NR_MUNMAP 11
#define NR_EXIT 60
#define NR_BPF 321

#define AT_FDCWD -100
#define O_RDONLY 0
#define O_CLOEXEC 0x80000
#define PROT_READ_WRITE 3
#define MAP_PRIVATE 2
#define MAP_ANONYMOUS 0x20
#define PAGE_SIZE 4096
#define BPF_F_CPU 8ULL
#define BPF_F_ALL_CPUS 16ULL

_Static_assert(sizeof(union bpf_attr) >= 56, "BPF batch ABI");
_Static_assert(sizeof(uint64_t) == 8, "64-bit BPF value ABI");
_Static_assert(offsetof(union bpf_attr, batch.count) == 32, "BPF batch count ABI");
_Static_assert(offsetof(union bpf_attr, batch.elem_flags) == 40, "BPF batch element flags ABI");

static int MapFDs[3] = {-1, -1, -1};
static const char PossibleCPUsPath[] = "/sys/devices/system/cpu/possible";
static const char SuccessText[] = "BPF_PERCPU_VALUES_OK\n";
static const char FailureText[] = "BPF_PERCPU_VALUES_FAIL\n";

static inline long Syscall3(long Number, long A1, long A2, long A3) {
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(A1), "S"(A2), "d"(A3) : "rcx", "r11", "memory");
  return Result;
}

static inline long Syscall4(long Number, long A1, long A2, long A3, long A4) {
  register long R10 __asm__("r10") = A4;
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(A1), "S"(A2), "d"(A3), "r"(R10) : "rcx", "r11", "memory");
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

static inline bool IsError(long Result) {
  return Result < 0 && Result >= -4095;
}

static bool MultiplySize(size_t Left, size_t Right, size_t *Result) {
  if (Right != 0 && Left > SIZE_MAX / Right) {
    return false;
  }
  *Result = Left * Right;
  return true;
}

static bool ReadPossibleCPUCount(uint32_t *Count) {
  char Text[4096];
  const long FD = Syscall4(NR_OPENAT, AT_FDCWD, (long)(uintptr_t)PossibleCPUsPath, O_RDONLY | O_CLOEXEC, 0);
  if (IsError(FD)) {
    return false;
  }

  size_t Used = 0;
  for (;;) {
    if (Used == sizeof(Text)) {
      char Extra;
      const long Result = Syscall3(NR_READ, FD, (long)(uintptr_t)&Extra, 1);
      if (Result == 0) {
        break;
      }
      if (Result == -EINTR) {
        continue;
      }
      (void)Syscall3(NR_CLOSE, FD, 0, 0);
      return false;
    }
    const long Result = Syscall3(NR_READ, FD, (long)(uintptr_t)(Text + Used), sizeof(Text) - Used);
    if (Result > 0) {
      Used += (size_t)Result;
      continue;
    }
    if (Result == 0) {
      break;
    }
    if (Result == -EINTR) {
      continue;
    }
    (void)Syscall3(NR_CLOSE, FD, 0, 0);
    return false;
  }
  (void)Syscall3(NR_CLOSE, FD, 0, 0);

  size_t Offset = 0;
  uint64_t Total = 0;
  uint32_t PreviousLast = 0;
  bool SawRange = false;
  while (Offset < Used) {
    if (Text[Offset] < '0' || Text[Offset] > '9') {
      return false;
    }
    uint64_t First = 0;
    do {
      First = First * 10 + (uint32_t)(Text[Offset] - '0');
      if (First > UINT32_MAX) {
        return false;
      }
      ++Offset;
    } while (Offset < Used && Text[Offset] >= '0' && Text[Offset] <= '9');

    uint64_t Last = First;
    if (Offset < Used && Text[Offset] == '-') {
      ++Offset;
      if (Offset == Used || Text[Offset] < '0' || Text[Offset] > '9') {
        return false;
      }
      Last = 0;
      do {
        Last = Last * 10 + (uint32_t)(Text[Offset] - '0');
        if (Last > UINT32_MAX) {
          return false;
        }
        ++Offset;
      } while (Offset < Used && Text[Offset] >= '0' && Text[Offset] <= '9');
      if (Last < First) {
        return false;
      }
    }

    if (SawRange && First <= PreviousLast) {
      return false;
    }
    const uint64_t RangeCount = Last - First + 1;
    if (RangeCount > UINT32_MAX || Total > UINT32_MAX - RangeCount) {
      return false;
    }
    Total += RangeCount;
    PreviousLast = (uint32_t)Last;
    SawRange = true;

    if (Offset == Used) {
      break;
    }
    if (Text[Offset] == '\n') {
      ++Offset;
      if (Offset != Used) {
        return false;
      }
      break;
    }
    if (Text[Offset] != ',') {
      return false;
    }
    ++Offset;
  }

  if (!SawRange || Total == 0) {
    return false;
  }
  *Count = (uint32_t)Total;
  return true;
}

static void *MapMemory(size_t Size) {
  const long Result = Syscall6(NR_MMAP, 0, (long)Size, PROT_READ_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return IsError(Result) ? (void *)0 : (void *)(uintptr_t)Result;
}

static int CreateMap(uint32_t Type, uint32_t MaxEntries) {
  union bpf_attr Attribute = {};
  Attribute.map_type = Type;
  Attribute.key_size = sizeof(uint32_t);
  Attribute.value_size = sizeof(uint64_t);
  Attribute.max_entries = MaxEntries;
  const long Result = BPFCall(BPF_MAP_CREATE, &Attribute, 20);
  return IsError(Result) || Result > INT32_MAX ? -1 : (int)Result;
}

static long UpdateElement(int FD, uint32_t Key, const void *Value, uint64_t Flags) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)Value;
  Attribute.flags = Flags;
  return BPFCall(BPF_MAP_UPDATE_ELEM, &Attribute, 32);
}

static long LookupElement(int FD, uint32_t Key, void *Value, uint64_t Flags) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)Value;
  Attribute.flags = Flags;
  return BPFCall(BPF_MAP_LOOKUP_ELEM, &Attribute, 32);
}

static long DeleteElement(int FD, uint32_t Key) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  return BPFCall(BPF_MAP_DELETE_ELEM, &Attribute, 32);
}

static long UpdateBatch(int FD, const uint32_t *Keys, const void *Values, uint32_t Count, uint64_t ElementFlags) {
  union bpf_attr Attribute = {};
  Attribute.batch.map_fd = (uint32_t)FD;
  Attribute.batch.keys = (uint64_t)(uintptr_t)Keys;
  Attribute.batch.values = (uint64_t)(uintptr_t)Values;
  Attribute.batch.count = Count;
  Attribute.batch.elem_flags = ElementFlags;
  return BPFCall(BPF_MAP_UPDATE_BATCH, &Attribute, 56);
}

static long LookupBatch(int FD, uint32_t *Keys, void *Values, uint32_t Count, uint64_t ElementFlags,
                        uint32_t *OutputCount) {
  union bpf_attr Attribute = {};
  uint32_t OutputCursor = 0;
  Attribute.batch.map_fd = (uint32_t)FD;
  Attribute.batch.keys = (uint64_t)(uintptr_t)Keys;
  Attribute.batch.values = (uint64_t)(uintptr_t)Values;
  Attribute.batch.out_batch = (uint64_t)(uintptr_t)&OutputCursor;
  Attribute.batch.count = Count;
  Attribute.batch.elem_flags = ElementFlags;
  const long Result = BPFCall(BPF_MAP_LOOKUP_BATCH, &Attribute, 56);
  *OutputCount = Attribute.batch.count;
  return Result;
}

static bool AllEqual(const uint64_t *Values, uint32_t Count, uint64_t Expected) {
  for (uint32_t Index = 0; Index < Count; ++Index) {
    if (Values[Index] != Expected) {
      return false;
    }
  }
  return true;
}

static bool CheckFullValue(int FD, uint32_t Key, uint64_t *Output, uint32_t Count,
                           uint64_t FirstExpected, uint64_t OtherExpected) {
  if (LookupElement(FD, Key, Output, 0) != 0 || Output[0] != FirstExpected) {
    return false;
  }
  for (uint32_t Index = 1; Index < Count; ++Index) {
    if (Output[Index] != OtherExpected) {
      return false;
    }
  }
  return true;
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
  uint32_t PossibleCPUCount = 0;
  if (!ReadPossibleCPUCount(&PossibleCPUCount) || PossibleCPUCount == 0) {
    Finish(10, FailureText, sizeof(FailureText) - 1);
  }
  size_t FullStride = 0;
  if (!MultiplySize((size_t)PossibleCPUCount, sizeof(uint64_t), &FullStride)) {
    Finish(10, FailureText, sizeof(FailureText) - 1);
  }
  if (FullStride == 0 || FullStride > SIZE_MAX / 2) {
    Finish(10, FailureText, sizeof(FailureText) - 1);
  }

  uint64_t *HashValues = MapMemory(FullStride * 2);
  uint64_t *HashOutput = MapMemory(FullStride);
  uint64_t *BatchOutput = MapMemory(FullStride * 2);
  uint64_t *ArrayValues = MapMemory(FullStride * 3);
  uint64_t *ArrayOutput = MapMemory(FullStride * 3);
  if (!HashValues || !HashOutput || !BatchOutput || !ArrayValues || !ArrayOutput) {
    Finish(10, FailureText, sizeof(FailureText) - 1);
  }

  MapFDs[0] = CreateMap(BPF_MAP_TYPE_PERCPU_HASH, 8);
  MapFDs[1] = CreateMap(BPF_MAP_TYPE_LRU_PERCPU_HASH, 8);
  MapFDs[2] = CreateMap(BPF_MAP_TYPE_PERCPU_ARRAY, 4);
  if (MapFDs[0] < 0 || MapFDs[1] < 0 || MapFDs[2] < 0) {
    Finish(11, FailureText, sizeof(FailureText) - 1);
  }

  for (uint32_t CPU = 0; CPU < PossibleCPUCount; ++CPU) {
    HashValues[CPU] = 100;
    ArrayValues[CPU] = 400;
  }
  if (UpdateElement(MapFDs[0], 0, HashValues, BPF_ANY) != 0 ||
      !CheckFullValue(MapFDs[0], 0, HashOutput, PossibleCPUCount, 100, 100)) {
    Finish(12, FailureText, sizeof(FailureText) - 1);
  }

  // CPU selectors are indexed in the kernel's possible-CPU value vector.
  // Index zero is valid whenever the parsed possible mask is nonempty.
  const uint64_t CPUFlags = BPF_F_CPU;
  const uint64_t CPUValue = 200;
  if (UpdateElement(MapFDs[0], 0, &CPUValue, CPUFlags) != 0 ||
      !CheckFullValue(MapFDs[0], 0, HashOutput, PossibleCPUCount, 200, 100)) {
    Finish(13, FailureText, sizeof(FailureText) - 1);
  }
  uint64_t CPUOutput = 0;
  if (LookupElement(MapFDs[0], 0, &CPUOutput, CPUFlags) != 0 || CPUOutput != CPUValue) {
    Finish(13, FailureText, sizeof(FailureText) - 1);
  }
  const uint64_t BroadcastValue = 300;
  if (UpdateElement(MapFDs[0], 0, &BroadcastValue, BPF_F_ALL_CPUS) != 0 ||
      LookupElement(MapFDs[0], 0, HashOutput, 0) != 0 || !AllEqual(HashOutput, PossibleCPUCount, 300)) {
    Finish(14, FailureText, sizeof(FailureText) - 1);
  }
  if (DeleteElement(MapFDs[0], 0) != 0) {
    Finish(14, FailureText, sizeof(FailureText) - 1);
  }

  uint32_t HashKeys[2] = {1, 2};
  for (uint32_t CPU = 0; CPU < PossibleCPUCount; ++CPU) {
    HashValues[CPU] = 111;
    HashValues[PossibleCPUCount + CPU] = 222;
  }
  if (UpdateBatch(MapFDs[0], HashKeys, HashValues, 2, 0) != 0 ||
      !CheckFullValue(MapFDs[0], 1, HashOutput, PossibleCPUCount, 111, 111) ||
      !CheckFullValue(MapFDs[0], 2, HashOutput, PossibleCPUCount, 222, 222)) {
    Finish(15, FailureText, sizeof(FailureText) - 1);
  }

  uint32_t BatchKeys[2] = {0, 0};
  uint32_t OutputCount = 0;
  const long LookupBatchResult = LookupBatch(MapFDs[0], BatchKeys, BatchOutput, 2, 0, &OutputCount);
  if ((LookupBatchResult != 0 && LookupBatchResult != -ENOENT) || OutputCount != 2) {
    Finish(16, FailureText, sizeof(FailureText) - 1);
  }
  for (uint32_t Index = 0; Index < OutputCount; ++Index) {
    const uint64_t Expected = BatchKeys[Index] == 1 ? 111 : BatchKeys[Index] == 2 ? 222 : 0;
    if (Expected == 0 || !AllEqual(BatchOutput + (size_t)Index * PossibleCPUCount, PossibleCPUCount, Expected)) {
      Finish(17, FailureText, sizeof(FailureText) - 1);
    }
  }

  const uint64_t BatchCPUValues[2] = {211, 233};
  if (UpdateBatch(MapFDs[0], HashKeys, BatchCPUValues, 2, CPUFlags) != 0 ||
      !CheckFullValue(MapFDs[0], 1, HashOutput, PossibleCPUCount, 211, 111) ||
      !CheckFullValue(MapFDs[0], 2, HashOutput, PossibleCPUCount, 233, 222)) {
    Finish(18, FailureText, sizeof(FailureText) - 1);
  }
  uint64_t BatchCPUOutput[2] = {0, 0};
  OutputCount = 0;
  const long BatchCPULookupResult = LookupBatch(MapFDs[0], BatchKeys, BatchCPUOutput, 2,
                                                CPUFlags, &OutputCount);
  if ((BatchCPULookupResult != 0 && BatchCPULookupResult != -ENOENT) || OutputCount != 2) {
    Finish(18, FailureText, sizeof(FailureText) - 1);
  }
  for (uint32_t Index = 0; Index < OutputCount; ++Index) {
    const uint64_t Expected = BatchKeys[Index] == 1 ? 211 : BatchKeys[Index] == 2 ? 233 : 0;
    if (Expected == 0 || BatchCPUOutput[Index] != Expected) {
      Finish(18, FailureText, sizeof(FailureText) - 1);
    }
  }
  const uint64_t BatchBroadcastValues[2] = {311, 322};
  if (UpdateBatch(MapFDs[0], HashKeys, BatchBroadcastValues, 2, BPF_F_ALL_CPUS) != 0 ||
      LookupElement(MapFDs[0], 1, HashOutput, 0) != 0 || !AllEqual(HashOutput, PossibleCPUCount, 311) ||
      LookupElement(MapFDs[0], 2, HashOutput, 0) != 0 || !AllEqual(HashOutput, PossibleCPUCount, 322)) {
    Finish(19, FailureText, sizeof(FailureText) - 1);
  }

  for (uint32_t CPU = 0; CPU < PossibleCPUCount; ++CPU) {
    ArrayValues[CPU] = 401;
    ArrayValues[PossibleCPUCount + CPU] = 402;
    ArrayValues[2 * PossibleCPUCount + CPU] = 403;
  }
  if (UpdateElement(MapFDs[2], 0, ArrayValues, 0) != 0 ||
      !CheckFullValue(MapFDs[2], 0, ArrayOutput, PossibleCPUCount, 401, 401)) {
    Finish(20, FailureText, sizeof(FailureText) - 1);
  }
  uint32_t ArrayKeys[2] = {1, 2};
  if (UpdateBatch(MapFDs[2], ArrayKeys, ArrayValues + PossibleCPUCount, 2, 0) != 0) {
    Finish(21, FailureText, sizeof(FailureText) - 1);
  }
  uint32_t ArrayOutKeys[3] = {0, 0, 0};
  OutputCount = 0;
  const long ArrayBatchResult = LookupBatch(MapFDs[2], ArrayOutKeys, ArrayOutput, 3, 0, &OutputCount);
  if ((ArrayBatchResult != 0 && ArrayBatchResult != -ENOENT) || OutputCount != 3) {
    Finish(22, FailureText, sizeof(FailureText) - 1);
  }
  for (uint32_t Index = 0; Index < OutputCount; ++Index) {
    const uint32_t Key = ArrayOutKeys[Index];
    const uint64_t Expected = Key < 3 ? 401 + Key : 0;
    if (Expected == 0 || !AllEqual(ArrayOutput + (size_t)Index * PossibleCPUCount, PossibleCPUCount, Expected)) {
      Finish(23, FailureText, sizeof(FailureText) - 1);
    }
  }

  for (uint32_t CPU = 0; CPU < PossibleCPUCount; ++CPU) {
    HashValues[CPU] = 777;
  }
  if (UpdateElement(MapFDs[1], 7, HashValues, 0) != 0 ||
      !CheckFullValue(MapFDs[1], 7, HashOutput, PossibleCPUCount, 777, 777)) {
    Finish(24, FailureText, sizeof(FailureText) - 1);
  }

  Finish(7, SuccessText, sizeof(SuccessText) - 1);
}
