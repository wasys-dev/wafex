// SPDX-License-Identifier: MIT
#include <errno.h>
#include <linux/bpf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef __NR_bpf
#error "BPF map-in-map fixture requires __NR_bpf"
#endif

_Static_assert(BPF_MAP_TYPE_ARRAY_OF_MAPS == 12, "array-of-maps UAPI type");
_Static_assert(BPF_MAP_TYPE_HASH_OF_MAPS == 13, "hash-of-maps UAPI type");
_Static_assert(sizeof(uint32_t) == 4, "map-in-map fd and ID are u32 scalars");
_Static_assert(offsetof(union bpf_attr, inner_map_fd) == 20, "map template fd ABI");
_Static_assert(offsetof(union bpf_attr, key) == 8, "element key pointer ABI");
_Static_assert(offsetof(union bpf_attr, value) == 16, "element value pointer ABI");
_Static_assert(offsetof(union bpf_attr, map_id) == 0, "map ID lookup ABI");

static const char SuccessText[] = "BPF_MAP_IN_MAP_OK\n";
static const char FailureText[] = "BPF_MAP_IN_MAP_FAIL\n";
static int FDs[4] = {-1, -1, -1, -1};
static const char *CurrentStage = "startup";

static int TestFailure(int Code) {
  return -20000 - Code;
}

static long BPFCall(uint32_t Command, union bpf_attr *Attribute) {
  errno = 0;
  const long Result = syscall(__NR_bpf, Command, Attribute, sizeof(*Attribute));
  return Result == -1 ? -(long)errno : Result;
}

static int CreateInnerTemplate(void) {
  CurrentStage = "inner-template-create";
  union bpf_attr Attribute = {};
  Attribute.map_type = BPF_MAP_TYPE_ARRAY;
  Attribute.key_size = sizeof(uint32_t);
  Attribute.value_size = sizeof(uint32_t);
  Attribute.max_entries = 4;
  const long Result = BPFCall(BPF_MAP_CREATE, &Attribute);
  return (int)Result;
}

static int CreateOuter(uint32_t Type, uint32_t KeySize, int InnerTemplateFD) {
  CurrentStage = "outer-map-create";
  union bpf_attr Attribute = {};
  Attribute.map_type = Type;
  Attribute.key_size = KeySize;
  Attribute.value_size = sizeof(uint32_t);
  Attribute.max_entries = 2;
  Attribute.inner_map_fd = (uint32_t)InnerTemplateFD;
  const long Result = BPFCall(BPF_MAP_CREATE, &Attribute);
  return (int)Result;
}

static int CreateCompatibleInner(uint32_t Value) {
  const int FD = CreateInnerTemplate();
  if (FD < 0) {
    return FD;
  }

  const uint32_t Key = 2;
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)FD;
  Attribute.key = (uint64_t)(uintptr_t)&Key;
  Attribute.value = (uint64_t)(uintptr_t)&Value;
  Attribute.flags = BPF_ANY;
  CurrentStage = "inner-map-initialize";
  const long Result = BPFCall(BPF_MAP_UPDATE_ELEM, &Attribute);
  if (Result < 0) {
    (void)close(FD);
    return (int)Result;
  }
  return FD;
}

static long MapElement(uint32_t Command, int MapFD, const void *Key, void *Value) {
  CurrentStage = Command == BPF_MAP_UPDATE_ELEM ? "map-update" :
    Command == BPF_MAP_LOOKUP_ELEM ? "map-lookup" : "map-delete";
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)MapFD;
  Attribute.key = (uint64_t)(uintptr_t)Key;
  Attribute.value = (uint64_t)(uintptr_t)Value;
  Attribute.flags = BPF_ANY;
  return BPFCall(Command, &Attribute);
}

static long GetNextKey(int MapFD, const void *Key, void *NextKey) {
  CurrentStage = "get-next-key";
  union bpf_attr Attribute = {};
  Attribute.map_fd = (uint32_t)MapFD;
  Attribute.key = (uint64_t)(uintptr_t)Key;
  Attribute.next_key = (uint64_t)(uintptr_t)NextKey;
  return BPFCall(BPF_MAP_GET_NEXT_KEY, &Attribute);
}

static int GetMapFDByID(uint32_t ID) {
  CurrentStage = "get-map-fd-by-id";
  union bpf_attr Attribute = {};
  Attribute.map_id = ID;
  const long Result = BPFCall(BPF_MAP_GET_FD_BY_ID, &Attribute);
  return (int)Result;
}

static int GetMapID(int FD, uint32_t *ID) {
  CurrentStage = "get-map-id-info";
  struct bpf_map_info Info = {};
  uint32_t Length = sizeof(Info);
  union bpf_attr Attribute = {};
  Attribute.info.bpf_fd = (uint32_t)FD;
  Attribute.info.info_len = Length;
  Attribute.info.info = (uint64_t)(uintptr_t)&Info;
  const long Result = BPFCall(BPF_OBJ_GET_INFO_BY_FD, &Attribute);
  if (Result < 0) {
    return (int)Result;
  }
  *ID = Info.id;
  return 0;
}

static long WaitForMapIDRemoval(uint32_t ID) {
  // Map references released by deleting the outer element can be reclaimed
  // asynchronously. Close each successful transient FD before retrying.
  for (unsigned Retry = 0; Retry < 100; ++Retry) {
    const int FD = GetMapFDByID(ID);
    if (FD == -ENOENT) {
      return 0;
    }
    if (FD < 0) {
      return FD;
    }
    (void)close(FD);
    usleep(10000);
  }
  return -EBUSY;
}

static int CheckOuter(uint32_t Type) {
  const int TemplateFD = CreateInnerTemplate();
  if (TemplateFD < 0) {
    return TemplateFD;
  }
  const uint32_t OuterKeySize = Type == BPF_MAP_TYPE_ARRAY_OF_MAPS ? sizeof(uint32_t) : sizeof(uint64_t);
  const int OuterFD = CreateOuter(Type, OuterKeySize, TemplateFD);
  (void)close(TemplateFD);
  if (OuterFD < 0) {
    return OuterFD;
  }
  FDs[0] = OuterFD;

  uint64_t NextKey = UINT64_MAX;
  long Result = 0;
  const uint32_t ArrayOuterKey = 1;
  const uint64_t HashOuterKey = 0xA11CE55U;
  const void *OuterKey = &HashOuterKey;
  uint64_t ExpectedOuterKey = HashOuterKey;
  if (Type == BPF_MAP_TYPE_ARRAY_OF_MAPS) {
    OuterKey = &ArrayOuterKey;
    ExpectedOuterKey = ArrayOuterKey;
  }
  if (Type == BPF_MAP_TYPE_ARRAY_OF_MAPS) {
    NextKey = 0;
    Result = GetNextKey(OuterFD, NULL, &NextKey);
    if (Result < 0 || NextKey != 0) {
      return Result < 0 ? (int)Result : TestFailure(1);
    }
    const uint32_t Key0 = 0;
    NextKey = 0;
    Result = GetNextKey(OuterFD, &Key0, &NextKey);
    if (Result < 0 || NextKey != 1) {
      return Result < 0 ? (int)Result : TestFailure(2);
    }
    const uint32_t Key1 = 1;
    if (GetNextKey(OuterFD, &Key1, &NextKey) != -ENOENT) {
      return TestFailure(3);
    }
  }

  const int InnerFD = CreateCompatibleInner(Type == BPF_MAP_TYPE_ARRAY_OF_MAPS ? 0xA11U : 0xB22U);
  if (InnerFD < 0) {
    return InnerFD;
  }
  FDs[1] = InnerFD;
  const uint32_t InnerKey = 2;
  uint32_t OuterValue = (uint32_t)InnerFD;
  Result = MapElement(BPF_MAP_UPDATE_ELEM, OuterFD, OuterKey, &OuterValue);
  if (Result < 0) {
    return (int)Result;
  }
  (void)close(InnerFD);
  FDs[1] = -1;

  if (Type == BPF_MAP_TYPE_HASH_OF_MAPS) {
    NextKey = 0;
    Result = GetNextKey(OuterFD, NULL, &NextKey);
    if (Result < 0 || NextKey != ExpectedOuterKey) {
      return Result < 0 ? (int)Result : TestFailure(4);
    }
    if (GetNextKey(OuterFD, OuterKey, &NextKey) != -ENOENT) {
      return TestFailure(5);
    }
  }

  uint32_t InnerID = 0;
  Result = MapElement(BPF_MAP_LOOKUP_ELEM, OuterFD, OuterKey, &InnerID);
  if (Result < 0) {
    return (int)Result;
  }
  if (InnerID == 0) {
    return TestFailure(6);
  }
  const int ReopenedInnerFD = GetMapFDByID(InnerID);
  if (ReopenedInnerFD < 0) {
    return ReopenedInnerFD;
  }
  FDs[2] = ReopenedInnerFD;

  uint32_t InnerValue = 0;
  Result = MapElement(BPF_MAP_LOOKUP_ELEM, ReopenedInnerFD, &InnerKey, &InnerValue);
  if (Result < 0 || InnerValue != (Type == BPF_MAP_TYPE_ARRAY_OF_MAPS ? 0xA11U : 0xB22U)) {
    return Result < 0 ? (int)Result : TestFailure(7);
  }
  uint32_t QueriedID = 0;
  Result = GetMapID(ReopenedInnerFD, &QueriedID);
  if (Result < 0) {
    return (int)Result;
  }
  if (QueriedID != InnerID) {
    return TestFailure(8);
  }
  (void)close(ReopenedInnerFD);
  FDs[2] = -1;

  Result = MapElement(BPF_MAP_DELETE_ELEM, OuterFD, OuterKey, NULL);
  if (Result < 0) {
    return (int)Result;
  }
  if (MapElement(BPF_MAP_LOOKUP_ELEM, OuterFD, OuterKey, &InnerID) != -ENOENT) {
    return TestFailure(9);
  }
  return (int)WaitForMapIDRemoval(InnerID);
}

static void Cleanup(void) {
  for (size_t Index = 0; Index < sizeof(FDs) / sizeof(FDs[0]); ++Index) {
    if (FDs[Index] >= 0) {
      (void)close(FDs[Index]);
      FDs[Index] = -1;
    }
  }
}

static int Report(int Status, const char *Text) {
  Cleanup();
  const ssize_t Written = write(STDOUT_FILENO, Text, strlen(Text));
  (void)Written;
  return Status;
}

int main(void) {
  int Result = CheckOuter(BPF_MAP_TYPE_ARRAY_OF_MAPS);
  if (Result < 0) {
    if (Result == -EPERM || Result == -EACCES) {
      (void)fprintf(stdout, "BPF_MAP_IN_MAP_ENV_UNAVAILABLE stage=%s errno=%d\n", CurrentStage, -Result);
      Cleanup();
      return 77;
    }
    (void)fprintf(stderr, "BPF_MAP_IN_MAP_FAIL outer=array result=%d stage=%s\n", Result, CurrentStage);
    return Report(1, FailureText);
  }
  Cleanup();

  Result = CheckOuter(BPF_MAP_TYPE_HASH_OF_MAPS);
  if (Result < 0) {
    if (Result == -EPERM || Result == -EACCES) {
      (void)fprintf(stdout, "BPF_MAP_IN_MAP_ENV_UNAVAILABLE stage=%s errno=%d\n", CurrentStage, -Result);
      Cleanup();
      return 77;
    }
    (void)fprintf(stderr, "BPF_MAP_IN_MAP_FAIL outer=hash result=%d stage=%s\n", Result, CurrentStage);
    return Report(1, FailureText);
  }

  return Report(0, SuccessText);
}
