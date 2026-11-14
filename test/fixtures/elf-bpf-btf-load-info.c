// SPDX-License-Identifier: MIT
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NR_WRITE 1
#define NR_CLOSE 3
#define NR_EXIT 60
#define NR_BPF 321
#define BPF_OBJ_GET_INFO_BY_FD 15
#define BPF_BTF_LOAD 18
#define BPF_BTF_GET_FD_BY_ID 19
#define BPF_BTF_GET_NEXT_ID 23

struct BtfLoadAttr {
  uint64_t btf;
  uint64_t btf_log_buf;
  uint32_t btf_size;
  uint32_t btf_log_size;
  uint32_t btf_log_level;
  uint32_t btf_log_true_size;
  uint32_t btf_flags;
  int32_t btf_token_fd;
};

struct BtfIDAttr {
  uint32_t btf_id;
  uint32_t next_id;
  uint32_t open_flags;
  int32_t fd_by_id_token_fd;
};

struct BtfInfoAttr {
  uint32_t bpf_fd;
  uint32_t info_len;
  uint64_t info;
};

struct bpf_btf_info {
  uint64_t btf;
  uint32_t btf_size;
  uint32_t id;
  uint64_t name;
  uint32_t name_len;
  uint32_t kernel_btf;
};

_Static_assert(BPF_OBJ_GET_INFO_BY_FD == 15, "BPF_OBJ_GET_INFO_BY_FD command ABI");
_Static_assert(BPF_BTF_LOAD == 18, "BPF_BTF_LOAD command ABI");
_Static_assert(BPF_BTF_GET_FD_BY_ID == 19, "BPF_BTF_GET_FD_BY_ID command ABI");
_Static_assert(BPF_BTF_GET_NEXT_ID == 23, "BPF_BTF_GET_NEXT_ID command ABI");
_Static_assert(sizeof(struct bpf_btf_info) == 32, "BTF info ABI");
_Static_assert(offsetof(struct bpf_btf_info, btf) == 0, "BTF bytes pointer ABI");
_Static_assert(offsetof(struct bpf_btf_info, btf_size) == 8, "BTF bytes size ABI");
_Static_assert(offsetof(struct bpf_btf_info, id) == 12, "BTF ID ABI");
_Static_assert(offsetof(struct bpf_btf_info, name) == 16, "BTF name pointer ABI");
_Static_assert(offsetof(struct bpf_btf_info, name_len) == 24, "BTF name size ABI");
_Static_assert(sizeof(struct BtfLoadAttr) == 40, "BTF load attr ABI");
_Static_assert(sizeof(struct BtfIDAttr) == 16, "BTF ID attr ABI");
_Static_assert(sizeof(struct BtfInfoAttr) == 16, "BTF info attr ABI");

static const uint8_t BTFBlob[] = {
  0x9f, 0xeb, 0x01, 0x00, 0x18, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
  0x10, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
  0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
  0x04, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x01,
  0x00, 0x69, 0x6e, 0x74, 0x00,
};

#define BTF_BLOB_SIZE ((uint32_t)sizeof(BTFBlob))
static int32_t LoadedFD = -1;
static int32_t ReopenedFD = -1;

static inline long Syscall3(long Number, long A1, long A2, long A3) {
  long Result;
  __asm__ volatile("syscall" : "=a"(Result) : "a"(Number), "D"(A1), "S"(A2), "d"(A3) : "rcx", "r11", "memory");
  return Result;
}

static inline long BPFCall(uint32_t Command, void *Attribute, uint32_t Size) {
  return Syscall3(NR_BPF, (long)Command, (long)(uintptr_t)Attribute, (long)Size);
}

static void WriteText(const char *Text, size_t Length) {
  (void)Syscall3(NR_WRITE, 1, (long)(uintptr_t)Text, (long)Length);
}

static void WriteNumber(long Value) {
  char Digits[32];
  char Reversed[31];
  size_t Count = 0;
  size_t ReversedCount = 0;
  unsigned long Magnitude;
  if (Value < 0) {
    Digits[Count++] = '-';
    Magnitude = (unsigned long)(-(Value + 1)) + 1;
  } else {
    Magnitude = (unsigned long)Value;
  }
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

static void Cleanup(void) {
  if (ReopenedFD >= 0) {
    (void)Syscall3(NR_CLOSE, ReopenedFD, 0, 0);
    ReopenedFD = -1;
  }
  if (LoadedFD >= 0) {
    (void)Syscall3(NR_CLOSE, LoadedFD, 0, 0);
    LoadedFD = -1;
  }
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

static const char SuccessText[] = "BPF_BTF_LOAD_INFO_ID_OK\n";
static const char FailureText[] = "BPF_BTF_LOAD_INFO_ID_FAIL errno=";
static const char EnvironmentUnavailableText[] = "BPF_BTF_LOAD_INFO_ID_ENV_UNAVAILABLE errno=";

__attribute__((used, noinline, noreturn)) void RunTest(void);

__attribute__((naked, noreturn)) void _start(void) {
  __asm__ volatile("andq $-16, %rsp\n\tcall RunTest\n\tud2");
}

static long GetInfo(int32_t FD, struct bpf_btf_info *Info) {
  struct BtfInfoAttr Attribute = {};
  Attribute.bpf_fd = (uint32_t)FD;
  Attribute.info_len = sizeof(*Info);
  Attribute.info = (uint64_t)(uintptr_t)Info;
  return BPFCall(BPF_OBJ_GET_INFO_BY_FD, &Attribute, sizeof(Attribute));
}

__attribute__((used, noinline, noreturn)) void RunTest(void) {
  struct BtfLoadAttr LoadAttribute = {};
  LoadAttribute.btf = (uint64_t)(uintptr_t)BTFBlob;
  LoadAttribute.btf_size = BTF_BLOB_SIZE;
  const long LoadResult = BPFCall(BPF_BTF_LOAD, &LoadAttribute, sizeof(LoadAttribute));
  if (LoadResult < 0 || (unsigned long)LoadResult > INT32_MAX) {
    const bool PermissionUnavailable = LoadResult == -EPERM || LoadResult == -EACCES;
    Finish(PermissionUnavailable ? 77 : 11,
           PermissionUnavailable ? EnvironmentUnavailableText : FailureText,
           PermissionUnavailable ? sizeof(EnvironmentUnavailableText) - 1 : sizeof(FailureText) - 1,
           LoadResult);
  }
  LoadedFD = (int32_t)LoadResult;

  uint8_t ReturnedBTF[sizeof(BTFBlob)] = {};
  char ReturnedName[64] = {};
  struct bpf_btf_info Info = {};
  Info.btf = (uint64_t)(uintptr_t)ReturnedBTF;
  Info.btf_size = sizeof(ReturnedBTF);
  Info.name = (uint64_t)(uintptr_t)ReturnedName;
  Info.name_len = sizeof(ReturnedName);
  long Result = GetInfo(LoadedFD, &Info);
  if (Result != 0 || Info.btf_size != BTF_BLOB_SIZE || Info.id == 0 || Info.name_len >= sizeof(ReturnedName)) {
    Finish(12, FailureText, sizeof(FailureText) - 1, Result != 0 ? Result : -EINVAL);
  }
  for (size_t Index = 0; Index < sizeof(BTFBlob); ++Index) {
    if (ReturnedBTF[Index] != BTFBlob[Index]) {
      Finish(13, FailureText, sizeof(FailureText) - 1, -EINVAL);
    }
  }
  if (ReturnedName[Info.name_len] != '\0') {
    Finish(14, FailureText, sizeof(FailureText) - 1, -EINVAL);
  }

  struct BtfIDAttr NextAttribute = {};
  NextAttribute.btf_id = Info.id - 1;
  Result = BPFCall(BPF_BTF_GET_NEXT_ID, &NextAttribute, offsetof(struct BtfIDAttr, open_flags));
  if (Result != 0 || NextAttribute.next_id != Info.id) {
    const bool PermissionUnavailable = Result == -EPERM || Result == -EACCES;
    Finish(PermissionUnavailable ? 77 : 15,
           PermissionUnavailable ? EnvironmentUnavailableText : FailureText,
           PermissionUnavailable ? sizeof(EnvironmentUnavailableText) - 1 : sizeof(FailureText) - 1,
           Result != 0 ? Result : -EINVAL);
  }

  struct BtfIDAttr GetAttribute = {};
  GetAttribute.btf_id = Info.id;
  Result = BPFCall(BPF_BTF_GET_FD_BY_ID, &GetAttribute, sizeof(GetAttribute));
  if (Result < 0 || (unsigned long)Result > INT32_MAX) {
    const bool PermissionUnavailable = Result == -EPERM || Result == -EACCES;
    Finish(PermissionUnavailable ? 77 : 16,
           PermissionUnavailable ? EnvironmentUnavailableText : FailureText,
           PermissionUnavailable ? sizeof(EnvironmentUnavailableText) - 1 : sizeof(FailureText) - 1,
           Result);
  }
  ReopenedFD = (int32_t)Result;

  struct bpf_btf_info ReopenedInfo = {};
  Result = GetInfo(ReopenedFD, &ReopenedInfo);
  if (Result != 0 || ReopenedInfo.id != Info.id || ReopenedInfo.btf_size != BTF_BLOB_SIZE) {
    Finish(17, FailureText, sizeof(FailureText) - 1, Result != 0 ? Result : -EINVAL);
  }
  Finish(0, SuccessText, sizeof(SuccessText) - 1, 0);
}
