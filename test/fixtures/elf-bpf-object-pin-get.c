// SPDX-License-Identifier: MIT
#include <linux/bpf.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NR_WRITE 1
#define NR_CLOSE 3
#define NR_GETPID 39
#define NR_UNLINK 87
#define NR_EXIT 60
#define NR_BPF 321

#define BPF_OBJ_ATTR_SIZE (offsetof(union bpf_attr, path_fd) + sizeof(((union bpf_attr*)0)->path_fd))

_Static_assert(BPF_OBJ_PIN == 6, "BPF_OBJ_PIN command ABI");
_Static_assert(BPF_OBJ_GET == 7, "BPF_OBJ_GET command ABI");
_Static_assert(offsetof(union bpf_attr, pathname) == 0, "BPF object path ABI");
_Static_assert(offsetof(union bpf_attr, bpf_fd) == 8, "BPF object FD ABI");
_Static_assert(offsetof(union bpf_attr, file_flags) == 12, "BPF object flags ABI");
_Static_assert(offsetof(union bpf_attr, path_fd) == 16, "BPF object path FD ABI");

static int32_t MapFD = -1;
static int32_t ReopenedFD = -1;
static bool IsPinned;
static char PinPath[64] = "/sys/fs/bpf/fex-bpf-pin-";

static inline long Syscall3(long Number, long A1, long A2, long A3) {
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(A1), "S"(A2), "d"(A3) : "rcx", "r11", "memory");
  return Result;
}

static inline long BPFCall(uint32_t Command, union bpf_attr *Attribute, uint32_t Size) {
  return Syscall3(NR_BPF, (long)Command, (long)(uintptr_t)Attribute, (long)Size);
}

static void WriteText(const char *Text, size_t Length) {
  (void)Syscall3(NR_WRITE, 1, (long)(uintptr_t)Text, (long)Length);
}

static size_t AppendUnsigned(char *Buffer, size_t Offset, unsigned long Value) {
  char Digits[3 * sizeof(Value) + 1];
  size_t Count = 0;
  do {
    Digits[Count++] = (char)('0' + Value % 10);
    Value /= 10;
  } while (Value != 0);
  while (Count != 0) {
    Buffer[Offset++] = Digits[--Count];
  }
  return Offset;
}

static void Cleanup(void) {
  if (IsPinned) {
    (void)Syscall3(NR_UNLINK, (long)(uintptr_t)PinPath, 0, 0);
    IsPinned = false;
  }
  if (ReopenedFD >= 0) {
    (void)Syscall3(NR_CLOSE, ReopenedFD, 0, 0);
    ReopenedFD = -1;
  }
  if (MapFD >= 0) {
    (void)Syscall3(NR_CLOSE, MapFD, 0, 0);
    MapFD = -1;
  }
}

static void WriteNumber(long Value) {
  char Digits[3 * sizeof(unsigned long) + 2];
  size_t Count = 0;
  unsigned long Magnitude;
  if (Value < 0) {
    Digits[Count++] = '-';
    Magnitude = (unsigned long)(-(Value + 1)) + 1;
  } else {
    Magnitude = (unsigned long)Value;
  }
  char Reversed[3 * sizeof(unsigned long) + 1];
  size_t ReversedCount = 0;
  do {
    Reversed[ReversedCount++] = (char)('0' + Magnitude % 10);
    Magnitude /= 10;
  } while (Magnitude != 0);
  while (ReversedCount != 0) {
    Digits[Count++] = Reversed[--ReversedCount];
  }
  Digits[Count++] = '\n';
  WriteText(Digits, Count);
}

__attribute__((noreturn)) static void Finish(int Status, const char *Text, size_t Length, long Error) {
  Cleanup();
  WriteText(Text, Length);
  if (Error != 0) {
    WriteNumber(Error < 0 ? -Error : Error);
  }
  __asm__ volatile("syscall" : : "a"(NR_EXIT), "D"((long)Status) : "rcx", "r11", "memory");
  __builtin_unreachable();
}

static const char SuccessText[] = "BPF_OBJ_PIN_GET_OK\n";
static const char FailureText[] = "BPF_OBJ_PIN_GET_FAIL errno=";
static const char EnvironmentUnavailableText[] = "BPF_OBJ_PIN_GET_ENV_UNAVAILABLE errno=";

__attribute__((used, noinline, noreturn)) void RunTest(void);

__attribute__((naked, noreturn)) void _start(void) {
  __asm__ volatile("andq $-16, %rsp\n\tcall RunTest\n\tud2");
}

static long MapUpdate(int32_t FD, uint32_t Key, uint32_t Value) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)&Value;
  Attribute.flags = BPF_ANY;
  return BPFCall(BPF_MAP_UPDATE_ELEM, &Attribute, 32);
}

static long MapLookup(int32_t FD, uint32_t Key, uint32_t *Value) {
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)Value;
  return BPFCall(BPF_MAP_LOOKUP_ELEM, &Attribute, 32);
}

__attribute__((used, noinline, noreturn)) void RunTest(void) {
  size_t PathLength = sizeof("/sys/fs/bpf/fex-bpf-pin-") - 1;
  const long PID = Syscall3(NR_GETPID, 0, 0, 0);
  if (PID <= 0) {
    Finish(11, FailureText, sizeof(FailureText) - 1, PID);
  }
  PathLength = AppendUnsigned(PinPath, PathLength, (unsigned long)PID);
  PinPath[PathLength] = '\0';

  union bpf_attr CreateAttribute = {};
  CreateAttribute.map_type = BPF_MAP_TYPE_ARRAY;
  CreateAttribute.key_size = sizeof(uint32_t);
  CreateAttribute.value_size = sizeof(uint32_t);
  CreateAttribute.max_entries = 2;
  const long CreateResult = BPFCall(BPF_MAP_CREATE, &CreateAttribute, 20);
  if (CreateResult < 0 || (unsigned long)CreateResult > INT32_MAX) {
    const bool PermissionUnavailable = CreateResult == -EPERM || CreateResult == -EACCES;
    Finish(PermissionUnavailable ? 77 : 12,
           PermissionUnavailable ? EnvironmentUnavailableText : FailureText,
           PermissionUnavailable ? sizeof(EnvironmentUnavailableText) - 1 : sizeof(FailureText) - 1,
           CreateResult);
  }
  MapFD = (int32_t)CreateResult;

  const uint32_t Key0 = 0;
  const uint32_t Value0 = 0xC0FFEE11;
  const long UpdateResult = MapUpdate(MapFD, Key0, Value0);
  if (UpdateResult != 0) {
    Finish(13, FailureText, sizeof(FailureText) - 1, UpdateResult);
  }

  union bpf_attr PinAttribute = {};
  PinAttribute.pathname = (uint64_t)(uintptr_t)PinPath;
  PinAttribute.bpf_fd = (uint32_t)MapFD;
  const long PinResult = BPFCall(BPF_OBJ_PIN, &PinAttribute, BPF_OBJ_ATTR_SIZE);
  if (PinResult != 0) {
    const bool PermissionUnavailable = PinResult == -EPERM || PinResult == -EACCES;
    Finish(PermissionUnavailable ? 77 : 14,
           PermissionUnavailable ? EnvironmentUnavailableText : FailureText,
           PermissionUnavailable ? sizeof(EnvironmentUnavailableText) - 1 : sizeof(FailureText) - 1,
           PinResult);
  }
  IsPinned = true;

  union bpf_attr GetAttribute = {};
  GetAttribute.pathname = (uint64_t)(uintptr_t)PinPath;
  const long GetResult = BPFCall(BPF_OBJ_GET, &GetAttribute, BPF_OBJ_ATTR_SIZE);
  if (GetResult < 0 || (unsigned long)GetResult > INT32_MAX) {
    Finish(15, FailureText, sizeof(FailureText) - 1, GetResult);
  }
  ReopenedFD = (int32_t)GetResult;

  uint32_t ReadValue = 0;
  const long LookupResult = MapLookup(ReopenedFD, Key0, &ReadValue);
  if (LookupResult != 0 || ReadValue != Value0) {
    Finish(16, FailureText, sizeof(FailureText) - 1, LookupResult);
  }

  const uint32_t Key1 = 1;
  const uint32_t Value1 = 0xB16B00B5;
  const long ReopenedUpdateResult = MapUpdate(ReopenedFD, Key1, Value1);
  const long OriginalLookupResult = ReopenedUpdateResult == 0 ? MapLookup(MapFD, Key1, &ReadValue) : ReopenedUpdateResult;
  if (ReopenedUpdateResult != 0 || OriginalLookupResult != 0 || ReadValue != Value1) {
    Finish(17, FailureText, sizeof(FailureText) - 1,
           ReopenedUpdateResult != 0 ? ReopenedUpdateResult : OriginalLookupResult);
  }

  const long UnlinkResult = Syscall3(NR_UNLINK, (long)(uintptr_t)PinPath, 0, 0);
  if (UnlinkResult != 0) {
    Finish(18, FailureText, sizeof(FailureText) - 1, UnlinkResult);
  }
  IsPinned = false;
  Finish(0, SuccessText, sizeof(SuccessText) - 1, 0);
}
