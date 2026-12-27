// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestBpf.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/bpf_common.h>
#include <linux/filter.h>
#include <linux/if_ether.h>
#include <linux/limits.h>
#include <limits>
#include <linux/bpf.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <type_traits>
#include <unistd.h>

#ifndef SYS_bpf
#error "Wasm guest BPF support requires SYS_bpf"
#endif

namespace {
constexpr std::uint32_t GuestWordBits64 = 64;
constexpr std::uint32_t GuestWordBits32 = 32;
constexpr std::uint64_t GuestAddressLimit32 = std::uint64_t {1} << 32;
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::uintptr_t) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(std::int32_t) == sizeof(std::uint32_t));
static_assert(PATH_MAX == 4096);
static_assert(sizeof(struct bpf_insn) == 8);
static_assert(BPF_MAXINSNS == 4096);
static_assert(sizeof(std::uint32_t) == 4);
static_assert(BPF_MAP_TYPE_ARRAY_OF_MAPS == 12);
static_assert(BPF_MAP_TYPE_HASH_OF_MAPS == 13);
static_assert(offsetof(union bpf_attr, inner_map_fd) == 20);
static_assert(offsetof(union bpf_attr, insns) == 8);
static_assert(offsetof(union bpf_attr, license) == 16);
static_assert(offsetof(union bpf_attr, log_buf) == 32);
static_assert(offsetof(union bpf_attr, log_true_size) == 140);
static_assert(sizeof(union bpf_attr) <= 4096);
static_assert(BPF_MAP_TYPE_HASH != BPF_MAP_TYPE_ARRAY);
static_assert(BPF_MAP_TYPE_LRU_HASH != BPF_MAP_TYPE_HASH);
static_assert(BPF_MAP_FREEZE == 22);
static_assert(BPF_OBJ_PIN == 6);
static_assert(BPF_OBJ_GET == 7);
static_assert(BPF_MAP_LOOKUP_BATCH == 24);
static_assert(BPF_MAP_LOOKUP_AND_DELETE_BATCH == 25);
static_assert(BPF_MAP_UPDATE_BATCH == 26);
static_assert(BPF_MAP_DELETE_BATCH == 27);
static_assert(BPF_PROG_GET_NEXT_ID == 11);
static_assert(BPF_MAP_GET_NEXT_ID == 12);
static_assert(BPF_PROG_GET_FD_BY_ID == 13);
static_assert(BPF_MAP_GET_FD_BY_ID == 14);
static_assert(BPF_OBJ_GET_INFO_BY_FD == 15);
static_assert(BPF_BTF_LOAD == 18);
static_assert(BPF_BTF_GET_FD_BY_ID == 19);
static_assert(BPF_BTF_GET_NEXT_ID == 23);
static_assert(BPF_PROG_BIND_MAP == 35);
static_assert(offsetof(union bpf_attr, next_id) == sizeof(std::uint32_t));
static_assert(offsetof(union bpf_attr, map_id) == 0);
static_assert(offsetof(union bpf_attr, prog_id) == 0);
static_assert(offsetof(union bpf_attr, open_flags) == 2 * sizeof(std::uint32_t));
static_assert(offsetof(union bpf_attr, pathname) == 0);
static_assert(offsetof(union bpf_attr, bpf_fd) == 8);
static_assert(offsetof(union bpf_attr, file_flags) == 12);
static_assert(offsetof(union bpf_attr, path_fd) == 16);
static_assert(offsetof(union bpf_attr, batch.in_batch) == 0);
static_assert(offsetof(union bpf_attr, batch.out_batch) == 8);
static_assert(offsetof(union bpf_attr, batch.keys) == 16);
static_assert(offsetof(union bpf_attr, batch.values) == 24);
static_assert(offsetof(union bpf_attr, batch.count) == 32);
static_assert(offsetof(union bpf_attr, batch.map_fd) == 36);
static_assert(offsetof(union bpf_attr, batch.elem_flags) == 40);
static_assert(offsetof(union bpf_attr, batch.flags) == 48);
static_assert(sizeof(struct bpf_prog_info) == 232);
static_assert(offsetof(struct bpf_prog_info, xlated_prog_len) == 20);
static_assert(offsetof(struct bpf_prog_info, xlated_prog_insns) == 32);
static_assert(offsetof(struct bpf_prog_info, nr_map_ids) == 52);
static_assert(offsetof(struct bpf_prog_info, map_ids) == 56);
static_assert(offsetof(struct bpf_prog_info, jited_prog_insns) == 24);
static_assert(offsetof(struct bpf_prog_info, func_info_rec_size) == 132);
static_assert(offsetof(struct bpf_prog_info, attach_btf_id) == 224);
static_assert(sizeof(struct bpf_btf_info) == 32);
static_assert(offsetof(struct bpf_btf_info, btf) == 0);
static_assert(offsetof(struct bpf_btf_info, btf_size) == 8);
static_assert(offsetof(struct bpf_btf_info, id) == 12);
static_assert(offsetof(struct bpf_btf_info, name) == 16);
static_assert(offsetof(struct bpf_btf_info, name_len) == 24);
static_assert(offsetof(struct bpf_btf_info, kernel_btf) == 28);
static_assert(offsetof(union bpf_attr, btf) == 0);
static_assert(offsetof(union bpf_attr, btf_log_buf) == 8);
static_assert(offsetof(union bpf_attr, btf_size) == 16);
static_assert(offsetof(union bpf_attr, btf_log_size) == 20);
static_assert(offsetof(union bpf_attr, btf_log_level) == 24);
static_assert(offsetof(union bpf_attr, btf_log_true_size) == 28);
static_assert(offsetof(union bpf_attr, btf_flags) == 32);
static_assert(offsetof(union bpf_attr, btf_token_fd) == 36);
static_assert(offsetof(union bpf_attr, fd_by_id_token_fd) == 12);
static_assert(offsetof(union bpf_attr, prog_bind_map.prog_fd) == 0);
static_assert(offsetof(union bpf_attr, prog_bind_map.map_fd) == 4);
static_assert(offsetof(union bpf_attr, prog_bind_map.flags) == 8);
static_assert(sizeof(((union bpf_attr*)nullptr)->prog_bind_map) == 12);
static_assert(sizeof(struct bpf_prog_info) > sizeof(struct bpf_map_info));
static_assert(BPF_PROG_TEST_RUN == 10);
static_assert(offsetof(union bpf_attr, test.prog_fd) == 0);
static_assert(offsetof(union bpf_attr, test.retval) == 4);
static_assert(offsetof(union bpf_attr, test.data_size_in) == 8);
static_assert(offsetof(union bpf_attr, test.data_size_out) == 12);
static_assert(offsetof(union bpf_attr, test.data_in) == 16);
static_assert(offsetof(union bpf_attr, test.data_out) == 24);
static_assert(offsetof(union bpf_attr, test.repeat) == 32);
static_assert(offsetof(union bpf_attr, test.duration) == 36);
static_assert(offsetof(union bpf_attr, test.ctx_size_in) == 40);
static_assert(offsetof(union bpf_attr, test.ctx_size_out) == 44);
static_assert(offsetof(union bpf_attr, test.ctx_in) == 48);
static_assert(offsetof(union bpf_attr, test.ctx_out) == 56);
static_assert(offsetof(union bpf_attr, test.flags) == 64);
static_assert(offsetof(union bpf_attr, test.cpu) == 68);
static_assert(offsetof(union bpf_attr, test.batch_size) == 72);
static_assert(sizeof(((union bpf_attr*)nullptr)->test) == 80);
static_assert(sizeof(struct __sk_buff) == 192);
static_assert(offsetof(struct __sk_buff, wire_len) == 160);

// These match the pinned kernel's BPF_COMPLEXITY_LIMIT_INSNS. A program above
// this count cannot be loaded even with CAP_BPF, so it can be sent to the real
// syscall without staging its (potentially enormous) instruction array.
constexpr std::uint32_t KernelBpfComplexityLimitInsns = 1'000'000;
constexpr std::uint32_t KernelBtfMaximumSize = 16 * 1024 * 1024;
constexpr std::uint32_t KernelBpfLogSizeMax = UINT32_MAX >> 2;
// Internal pinned-kernel bpf_verifier.h values; these are not UAPI constants.
constexpr std::uint32_t KernelBpfLogMask = 0x0f;
constexpr std::uint32_t KernelBpfLogKernel = 0x10;
constexpr std::uint32_t UnwrittenLogTrueSize = UINT32_MAX;

long Word(std::uint64_t Value) noexcept {
  return std::bit_cast<long>(Value);
}

long PointerWord(const void* Pointer) noexcept {
  return Word(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Pointer)));
}

std::uint64_t EncodeResult(long Result) noexcept {
  return static_cast<std::uint64_t>(static_cast<std::int64_t>(Result));
}

long FinishSyscall(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno != 0 ? errno : EIO;
    return -static_cast<long>(Error);
  }
  return Result;
}

long RawBpf(std::int32_t Command, const void* Attribute, std::uint32_t AttrSize) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_bpf, Command, PointerWord(Attribute), AttrSize);
  return FinishSyscall(Result);
}

long DuplicateGuestFD(std::int32_t GuestFD) noexcept {
  if (GuestFD < 0) {
    return -EBADF;
  }
  errno = 0;
  const int DuplicatedFD = ::fcntl(GuestFD, F_DUPFD_CLOEXEC, 0);
  if (DuplicatedFD < 0) {
    return -(errno != 0 ? errno : EIO);
  }
  return DuplicatedFD;
}

bool IsNumericallyValidGuestRange(std::uint64_t Base, std::uint64_t Length, std::uint32_t GuestWordBits) noexcept {
  if (GuestWordBits == GuestWordBits32) {
    return Base < GuestAddressLimit32 && Length <= GuestAddressLimit32 - Base;
  }

  constexpr std::uint64_t TaskMaximum = FEX::HLE::SyscallHandler::TASK_MAX_64BIT;
  return Base <= TaskMaximum && Length <= TaskMaximum - Base;
}

bool ToSize(std::uint64_t Value, std::size_t& Result) noexcept {
  if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {
    if (Value > std::numeric_limits<std::size_t>::max()) {
      return false;
    }
  }
  Result = static_cast<std::size_t>(Value);
  return true;
}

bool IsPerCPUMapType(std::uint32_t Type) noexcept;

bool ParsePossibleCPUNumber(const char* Text, std::size_t Length, std::size_t& Offset,
                            std::uint32_t& Value) noexcept {
  if (Offset >= Length || Text[Offset] < '0' || Text[Offset] > '9') {
    return false;
  }

  std::uint32_t Parsed {};
  do {
    const std::uint32_t Digit = static_cast<std::uint32_t>(Text[Offset] - '0');
    if (Parsed > (std::numeric_limits<std::uint32_t>::max() - Digit) / 10) {
      return false;
    }
    Parsed = Parsed * 10 + Digit;
    ++Offset;
  } while (Offset < Length && Text[Offset] >= '0' && Text[Offset] <= '9');

  Value = Parsed;
  return true;
}

bool ParsePossibleCPUList(const char* Text, std::size_t Length, std::uint32_t& CPUCount) noexcept {
  std::size_t Offset {};
  std::uint64_t Count {};
  std::uint32_t PreviousLast {};
  bool HasPreviousRange {};

  while (Offset < Length) {
    std::uint32_t First {};
    if (!ParsePossibleCPUNumber(Text, Length, Offset, First)) {
      return false;
    }
    std::uint32_t Last = First;
    if (Offset < Length && Text[Offset] == '-') {
      ++Offset;
      if (!ParsePossibleCPUNumber(Text, Length, Offset, Last) || Last < First) {
        return false;
      }
    }

    // The kernel emits an ordered, non-overlapping CPU list. Reject duplicate
    // or overlapping ranges instead of over-counting possible CPUs.
    if (HasPreviousRange && First <= PreviousLast) {
      return false;
    }
    const std::uint64_t RangeCount = static_cast<std::uint64_t>(Last) - First + 1;
    if (RangeCount > std::numeric_limits<std::uint32_t>::max() - Count) {
      return false;
    }
    Count += RangeCount;
    PreviousLast = Last;
    HasPreviousRange = true;

    if (Offset == Length) {
      break;
    }
    if (Text[Offset] == '\n') {
      ++Offset;
      if (Offset != Length) {
        return false;
      }
      break;
    }
    if (Text[Offset] != ',') {
      return false;
    }
    ++Offset;
    if (Offset == Length) {
      return false;
    }
  }

  if (!HasPreviousRange || Count == 0) {
    return false;
  }
  CPUCount = static_cast<std::uint32_t>(Count);
  return true;
}

long QueryPossibleCPUCount(std::uint32_t& CPUCount) noexcept {
  constexpr char Path[] = "/sys/devices/system/cpu/possible";
  const int FD = ::open(Path, O_RDONLY | O_CLOEXEC);
  if (FD < 0) {
    // Do not substitute online CPUs, affinity, or sysconf: BPF's value stride
    // is defined by the kernel's possible CPU mask.
    return -EOPNOTSUPP;
  }

  char* Text = nullptr;
  std::size_t Capacity {};
  std::size_t Used {};
  long Result {};
  for (;;) {
    if (Used == Capacity) {
      const std::size_t NewCapacity = Capacity == 0 ? 256 :
        (Capacity <= std::numeric_limits<std::size_t>::max() / 2 ? Capacity * 2 : 0);
      if (NewCapacity == 0) {
        Result = -EOPNOTSUPP;
        break;
      }
      void* NewText = std::realloc(Text, NewCapacity);
      if (NewText == nullptr) {
        Result = -ENOMEM;
        break;
      }
      Text = static_cast<char*>(NewText);
      Capacity = NewCapacity;
    }

    const ssize_t ReadResult = ::read(FD, Text + Used, Capacity - Used);
    if (ReadResult > 0) {
      Used += static_cast<std::size_t>(ReadResult);
      continue;
    }
    if (ReadResult == 0) {
      std::uint32_t ParsedCount {};
      Result = ParsePossibleCPUList(Text, Used, ParsedCount) ? 0 : -EOPNOTSUPP;
      if (Result == 0) {
        CPUCount = ParsedCount;
      }
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    Result = -EOPNOTSUPP;
    break;
  }

  const int SavedErrno = errno;
  std::free(Text);
  (void)::close(FD);
  errno = SavedErrno;
  return Result;
}

long GetMapValueStorageSize(const struct bpf_map_info& Info, std::uint64_t Flags,
                            std::size_t& ValueSize) noexcept {
  if (Info.value_size == 0 || !ToSize(Info.value_size, ValueSize)) {
    return -EINVAL;
  }
  if (!IsPerCPUMapType(Info.type) || (Flags & (BPF_F_CPU | BPF_F_ALL_CPUS)) != 0) {
    return 0;
  }

  std::uint32_t PossibleCPUCount {};
  const long CPUCountResult = QueryPossibleCPUCount(PossibleCPUCount);
  if (CPUCountResult < 0) {
    return CPUCountResult;
  }
  if (ValueSize > std::numeric_limits<std::size_t>::max() - 7) {
    return -ENOMEM;
  }
  const std::size_t PerCPUValueStride = (ValueSize + 7) & ~std::size_t {7};
  if (PerCPUValueStride == 0 || PossibleCPUCount > std::numeric_limits<std::size_t>::max() / PerCPUValueStride) {
    return -ENOMEM;
  }
  ValueSize = PerCPUValueStride * PossibleCPUCount;
  return 0;
}

const void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address));
}

void* MutableGuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address));
}

void* InvalidUserPointer() noexcept {
  return reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max());
}

class OwnedBuffer final {
public:
  OwnedBuffer() = default;
  OwnedBuffer(const OwnedBuffer&) = delete;
  OwnedBuffer& operator=(const OwnedBuffer&) = delete;
  ~OwnedBuffer() {
    if (UsingHeap) {
      std::free(Data);
    }
  }

  bool Allocate(std::size_t Size) noexcept {
    return AllocateImpl(Size, true);
  }

  bool AllocateUninitialized(std::size_t Size) noexcept {
    return AllocateImpl(Size, false);
  }

  void* Get() const noexcept {
    return Data;
  }

private:
  bool AllocateImpl(std::size_t Size, bool ZeroInit) noexcept {
    if (UsingHeap) {
      std::free(Data);
      Data = nullptr;
      UsingHeap = false;
    }
    const std::size_t AllocSize = Size == 0 ? 1 : Size;
    if (AllocSize <= sizeof(StackStorage)) {
      Data = StackStorage;
      UsingHeap = false;
    } else {
      Data = std::malloc(AllocSize);
      UsingHeap = Data != nullptr;
    }
    if (ZeroInit && Data != nullptr) {
      std::memset(Data, 0, AllocSize);
    }
    return Data != nullptr;
  }

  static constexpr std::size_t kStackBytes = 256;
  alignas(8) std::byte StackStorage[kStackBytes];
  void* Data {};
  bool UsingHeap {false};
};

class ScopedFD final {
public:
  explicit ScopedFD(int Value = -1) noexcept
    : FD {Value} {}
  ScopedFD(const ScopedFD&) = delete;
  ScopedFD& operator=(const ScopedFD&) = delete;
  ~ScopedFD() {
    if (FD >= 0) {
      const int SavedErrno = errno;
      (void)::close(FD);
      errno = SavedErrno;
    }
  }

  int Get() const noexcept {
    return FD;
  }
private:
  int FD;
};

enum class TailCheckResult : std::uint8_t {
  Zero,
  NonZero,
  Fault,
};

// This follows check_zeroed_user(): inspect aligned host-word chunks in order,
// ignoring bytes before and after the requested range. In particular, a
// nonzero word stops the check before later unmapped bytes are touched.
TailCheckResult CheckGuestTailZero(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress,
                                  std::size_t Length, std::uint32_t GuestWordBits) noexcept {
  if (Length == 0) {
    return TailCheckResult::Zero;
  }

  constexpr std::size_t WordSize = sizeof(unsigned long);
  const std::size_t Alignment = static_cast<std::size_t>(GuestAddress % WordSize);
  std::uint64_t AlignedAddress = GuestAddress - Alignment;
  std::size_t Remaining = Length + Alignment;
  if (Remaining < Length) {
    return TailCheckResult::Fault;
  }

  bool First = true;
  while (true) {
    if (!IsNumericallyValidGuestRange(AlignedAddress, WordSize, GuestWordBits) ||
        AlignedAddress > std::numeric_limits<std::uintptr_t>::max()) {
      return TailCheckResult::Fault;
    }

    unsigned long WordValue {};
    if (Wasm64CopyFromUser(&WordValue, GuestPointer(AlignedAddress), sizeof(WordValue)) != 0) {
      return TailCheckResult::Fault;
    }

    if (First && Alignment != 0) {
      const auto IgnoredMask = (1UL << (Alignment * 8)) - 1;
      WordValue &= ~IgnoredMask;
    }
    First = false;

    if (Remaining > WordSize) {
      if (WordValue != 0) {
        return TailCheckResult::NonZero;
      }
      Remaining -= WordSize;
      if (AlignedAddress > std::numeric_limits<std::uint64_t>::max() - WordSize) {
        return TailCheckResult::Fault;
      }
      AlignedAddress += WordSize;
      continue;
    }

    if (Remaining < WordSize) {
      const auto ValidMask = (1UL << (Remaining * 8)) - 1;
      WordValue &= ValidMask;
    }
    return WordValue == 0 ? TailCheckResult::Zero : TailCheckResult::NonZero;
  }
}

long CachedHostPageSize() noexcept {
  static const long CachedPageSize = []() noexcept -> long {
    const long Value = ::sysconf(_SC_PAGESIZE);
    return Value > 0 ? Value : 0;
  }();
  return CachedPageSize > 0 ? CachedPageSize : ::sysconf(_SC_PAGESIZE);
}

struct CapturedAttribute {
  OwnedBuffer Storage;
  std::uint32_t Size {};
  union bpf_attr* Attribute {};
};

long CaptureAttribute(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t GuestAddress,
                     std::uint32_t AttrSize, std::uint32_t GuestWordBits, CapturedAttribute& Captured) noexcept {
  const long PageSize = CachedHostPageSize();
  if (PageSize <= 0) {
    return -EIO;
  }

  // The pinned kernel rejects oversized attrs before inspecting any pointer.
  if (AttrSize > static_cast<std::uint64_t>(PageSize)) {
    return RawBpf(Command, nullptr, AttrSize);
  }

  const std::size_t Capacity = std::max<std::size_t>(AttrSize, sizeof(union bpf_attr));
  if (!Captured.Storage.Allocate(Capacity)) {
    return -ENOMEM;
  }
  Captured.Size = AttrSize;
  Captured.Attribute = static_cast<union bpf_attr*>(Captured.Storage.Get());

  if (AttrSize > sizeof(union bpf_attr)) {
    if (GuestAddress > std::numeric_limits<std::uint64_t>::max() - sizeof(union bpf_attr)) {
      return RawBpf(Command, nullptr, AttrSize);
    }
    const auto TailAddress = GuestAddress + sizeof(union bpf_attr);
    const auto TailSize = static_cast<std::size_t>(AttrSize - sizeof(union bpf_attr));
    const TailCheckResult Tail = CheckGuestTailZero(Frame, TailAddress, TailSize, GuestWordBits);
    if (Tail == TailCheckResult::Fault) {
      // Let the real syscall retain its own E2BIG/EFAULT ordering.
      return RawBpf(Command, nullptr, AttrSize);
    }
    if (Tail == TailCheckResult::NonZero) {
      return -E2BIG;
    }
  }

  const auto PrefixSize = std::min<std::size_t>(AttrSize, sizeof(union bpf_attr));
  if (PrefixSize != 0 &&
      (!IsNumericallyValidGuestRange(GuestAddress, PrefixSize, GuestWordBits) ||
       GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
       Wasm64CopyFromUser(Captured.Storage.Get(), GuestPointer(GuestAddress), PrefixSize) != 0)) {
    return RawBpf(Command, nullptr, AttrSize);
  }

  return 0;
}

bool IsSupportedMapType(std::uint32_t Type) noexcept {
  return Type == BPF_MAP_TYPE_HASH || Type == BPF_MAP_TYPE_ARRAY || Type == BPF_MAP_TYPE_LRU_HASH ||
    Type == BPF_MAP_TYPE_PERCPU_HASH || Type == BPF_MAP_TYPE_PERCPU_ARRAY ||
    Type == BPF_MAP_TYPE_LRU_PERCPU_HASH;
}

bool IsMapInMapType(std::uint32_t Type) noexcept {
  return Type == BPF_MAP_TYPE_ARRAY_OF_MAPS || Type == BPF_MAP_TYPE_HASH_OF_MAPS;
}

bool IsQueueStackMapType(std::uint32_t Type) noexcept {
  return Type == BPF_MAP_TYPE_QUEUE || Type == BPF_MAP_TYPE_STACK;
}

bool IsSupportedMapCreateType(std::uint32_t Type) noexcept {
  return IsSupportedMapType(Type) || IsQueueStackMapType(Type) || IsMapInMapType(Type);
}

bool IsSupportedElementMapType(std::uint32_t Type) noexcept {
  return IsSupportedMapType(Type) || IsMapInMapType(Type);
}

bool IsPerCPUMapType(std::uint32_t Type) noexcept {
  return Type == BPF_MAP_TYPE_PERCPU_HASH || Type == BPF_MAP_TYPE_PERCPU_ARRAY ||
    Type == BPF_MAP_TYPE_LRU_PERCPU_HASH;
}

bool IsArrayMapType(std::uint32_t Type) noexcept {
  return Type == BPF_MAP_TYPE_ARRAY || Type == BPF_MAP_TYPE_PERCPU_ARRAY;
}

bool IsHashMapType(std::uint32_t Type) noexcept {
  return Type == BPF_MAP_TYPE_HASH || Type == BPF_MAP_TYPE_PERCPU_HASH || Type == BPF_MAP_TYPE_LRU_HASH ||
    Type == BPF_MAP_TYPE_LRU_PERCPU_HASH;
}

bool IsMapCreateCommand(std::int32_t Command) noexcept {
  return Command == BPF_MAP_CREATE;
}

bool AttributeFieldPresent(std::uint32_t AttributeSize, std::size_t Offset, std::size_t Size) noexcept {
  return Offset <= AttributeSize && Size <= static_cast<std::size_t>(AttributeSize) - Offset;
}

bool HasUnsupportedProgramMetadata(const union bpf_attr& Attribute) noexcept {
  return Attribute.func_info_rec_size != 0 || Attribute.func_info != 0 || Attribute.func_info_cnt != 0 ||
    Attribute.line_info_rec_size != 0 || Attribute.line_info != 0 || Attribute.line_info_cnt != 0 ||
    Attribute.fd_array != 0 || Attribute.fd_array_cnt != 0 || Attribute.core_relo_cnt != 0 ||
    Attribute.core_relos != 0 || Attribute.core_relo_rec_size != 0 || Attribute.signature != 0 ||
    Attribute.signature_size != 0;
}

bool CaptureProgramLicense(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress,
                           std::uint32_t GuestWordBits, char (&License)[127]) noexcept {
  (void)Frame;
  std::size_t Index = 0;
  while (Index < sizeof(License)) {
    if (GuestAddress > std::numeric_limits<std::uint64_t>::max() - Index) {
      return false;
    }
    const auto Address = GuestAddress + Index;
    const std::size_t Remaining = sizeof(License) - Index;
    const std::size_t PageRemaining = 4096U - static_cast<std::size_t>(Address & 4095U);
    const std::size_t ChunkSize = Remaining < PageRemaining ? Remaining : PageRemaining;
    if (IsNumericallyValidGuestRange(Address, ChunkSize, GuestWordBits) &&
        Address + ChunkSize - 1 <= std::numeric_limits<std::uintptr_t>::max() &&
        Wasm64CopyFromUser(&License[Index], GuestPointer(Address), ChunkSize) == 0) {
      if (std::memchr(&License[Index], '\0', ChunkSize) != nullptr) {
        return true;
      }
      Index += ChunkSize;
      continue;
    }

    if (!IsNumericallyValidGuestRange(Address, 1, GuestWordBits) ||
        Address > std::numeric_limits<std::uintptr_t>::max() ||
        Wasm64CopyFromUser(&License[Index], GuestPointer(Address), sizeof(License[Index])) != 0) {
      return false;
    }
    if (License[Index] == '\0') {
      return true;
    }
    ++Index;
  }
  // The kernel reads at most sizeof(License) bytes and appends a NUL.
  return true;
}

std::size_t FindCapturedLogLength(const void* Buffer, std::size_t Capacity) noexcept {
  const auto* Bytes = static_cast<const char*>(Buffer);
  for (std::size_t Index = 0; Index < Capacity; ++Index) {
    if (Bytes[Index] == '\0') {
      return Index == 0 ? 0 : Index + 1;
    }
  }
  return Capacity;
}

long HandleProgramLoad(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                       CapturedAttribute& Captured, std::uint32_t GuestWordBits) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  // This increment implements the ordinary socket-filter load path. Other
  // program kinds and nested metadata have different pointer-bearing ABIs.
  if (OriginalAttribute.prog_type != 0 && OriginalAttribute.prog_type != BPF_PROG_TYPE_SOCKET_FILTER) {
    return -EOPNOTSUPP;
  }
  if (HasUnsupportedProgramMetadata(OriginalAttribute)) {
    return -EOPNOTSUPP;
  }

  const bool InsnsFieldPresent = AttributeFieldPresent(Captured.Size, offsetof(union bpf_attr, insns),
                                                       sizeof(OriginalAttribute.insns));
  const bool LicenseFieldPresent = AttributeFieldPresent(Captured.Size, offsetof(union bpf_attr, license),
                                                         sizeof(OriginalAttribute.license));
  const bool LogBufferFieldPresent = AttributeFieldPresent(Captured.Size, offsetof(union bpf_attr, log_buf),
                                                           sizeof(OriginalAttribute.log_buf));
  const bool LogTrueSizeFieldPresent = AttributeFieldPresent(Captured.Size, offsetof(union bpf_attr, log_true_size),
                                                             sizeof(OriginalAttribute.log_true_size));

  OwnedBuffer InstructionStorage;
  const std::uint64_t GuestInstructionAddress = OriginalAttribute.insns;
  const std::uint32_t InstructionCount = OriginalAttribute.insn_cnt;
  const bool InstructionCountCouldLoad = InstructionCount != 0 &&
    InstructionCount <= KernelBpfComplexityLimitInsns;
  if (InstructionCountCouldLoad && InsnsFieldPresent) {
    // Count is bounded above at 1M before multiplying by the fixed 8-byte
    // UAPI instruction size, so this fits the wasm64 host size_t.
    const auto InstructionBytes = static_cast<std::size_t>(InstructionCount) * sizeof(struct bpf_insn);
    if (!InstructionStorage.Allocate(InstructionBytes)) {
      return -ENOMEM;
    }

    const bool GuestInstructionsReadable = InsnsFieldPresent &&
      IsNumericallyValidGuestRange(GuestInstructionAddress, InstructionBytes, GuestWordBits) &&
      GuestInstructionAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestInstructionAddress, InstructionBytes, PROT_READ) == 0 &&
      Wasm64CopyFromUser(InstructionStorage.Get(), GuestPointer(GuestInstructionAddress), InstructionBytes) == 0;
    Captured.Attribute->insns = GuestInstructionsReadable
      ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(InstructionStorage.Get()))
      : static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  } else {
    // The kernel checks permissions and insn_cnt before dereferencing insns.
    // A short attr cannot provide a complete pointer; keep it null and let the
    // kernel retain its own earlier EPERM/E2BIG checks before a possible EFAULT.
    Captured.Attribute->insns = 0;
  }

  char LicenseBuffer[127] {};
  bool LicenseReadable = false;
  if (LicenseFieldPresent) {
    LicenseReadable = CaptureProgramLicense(Frame, OriginalAttribute.license, GuestWordBits, LicenseBuffer);
  }
  Captured.Attribute->license = !LicenseFieldPresent
    ? 0
    : LicenseReadable
      ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(LicenseBuffer))
      : static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());

  OwnedBuffer LogStorage;
  char EmptyLogBuffer {};
  const std::uint32_t LogLevel = OriginalAttribute.log_level;
  const std::uint32_t LogSize = OriginalAttribute.log_size;
  const std::uint64_t GuestLogAddress = LogBufferFieldPresent ? OriginalAttribute.log_buf : 0;
  bool GuestLogBufferWritable = false;
  if (LogSize != 0 && GuestLogAddress != 0 && LogLevel != 0 &&
      (LogLevel & ~KernelBpfLogMask) == 0 && LogLevel != KernelBpfLogKernel &&
      LogSize <= KernelBpfLogSizeMax) {
    GuestLogBufferWritable = IsNumericallyValidGuestRange(GuestLogAddress, LogSize, GuestWordBits) &&
      GuestLogAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestLogAddress, LogSize, PROT_WRITE) == 0;
    if (GuestLogBufferWritable) {
      if (!LogStorage.Allocate(LogSize)) {
        return -ENOMEM;
      }
    }
  }

  if (LogSize == 0) {
    Captured.Attribute->log_buf = GuestLogAddress != 0
      ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&EmptyLogBuffer))
      : 0;
  } else if (GuestLogAddress == 0) {
    Captured.Attribute->log_buf = 0;
  } else if (GuestLogBufferWritable && LogStorage.Get() != nullptr) {
    Captured.Attribute->log_buf = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(LogStorage.Get()));
  } else if (LogLevel == 0 || (LogLevel & ~KernelBpfLogMask) != 0 ||
             LogLevel == KernelBpfLogKernel || LogSize > KernelBpfLogSizeMax) {
    // Preserve bpf_vlog_init's scalar validation without allocating for a
    // request which the kernel will reject or never write to.
    Captured.Attribute->log_buf = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&EmptyLogBuffer));
  } else {
    Captured.Attribute->log_buf = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
  }

  if (LogTrueSizeFieldPresent) {
    Captured.Attribute->log_true_size = UnwrittenLogTrueSize;
  }

  const long Result = RawBpf(BPF_PROG_LOAD, Captured.Storage.Get(), Captured.Size);
  bool OutputFault = false;

  const std::uint32_t LogTrueSize = Captured.Attribute->log_true_size;
  const bool LogTrueSizeWritten = LogTrueSizeFieldPresent &&
    (LogTrueSize != UnwrittenLogTrueSize || Result >= 0);
  std::size_t LogBytesToCopy {};
  if (LogStorage.Get() != nullptr && LogSize != 0) {
    if (LogTrueSizeWritten) {
      const auto ActualLogBufferLength = FindCapturedLogLength(LogStorage.Get(), LogSize);
      // A verifier that emitted only an empty string still copied its NUL
      // terminator; preserve that write when the fixed-size log field proves
      // the verifier ran.
      const auto MinimumWrittenLength = LogTrueSize != 0 ? std::size_t {1} : std::size_t {0};
      LogBytesToCopy = std::min<std::size_t>(std::max(ActualLogBufferLength, MinimumWrittenLength),
                                             std::min<std::size_t>(LogTrueSize, LogSize));
    } else if (!LogTrueSizeFieldPresent) {
      // Older attr sizes do not return log_true_size. Verifier logs are a
      // NUL-terminated text buffer, and this storage was zero-initialized.
      LogBytesToCopy = FindCapturedLogLength(LogStorage.Get(), LogSize);
    }
    if (LogBytesToCopy != 0 &&
        Wasm64CopyToUser(MutableGuestPointer(GuestLogAddress), LogStorage.Get(), LogBytesToCopy) != 0) {
      OutputFault = true;
    }
  }

  if (LogTrueSizeWritten) {
    constexpr std::size_t LogTrueSizeOffset = offsetof(union bpf_attr, log_true_size);
    if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - LogTrueSizeOffset) {
      OutputFault = true;
    } else {
      const std::uint64_t GuestLogTrueSizeAddress = GuestAttributeAddress + LogTrueSizeOffset;
      if (!IsNumericallyValidGuestRange(GuestLogTrueSizeAddress, sizeof(LogTrueSize), GuestWordBits) ||
          GuestLogTrueSizeAddress > std::numeric_limits<std::uintptr_t>::max() ||
          Wasm64CopyToUser(MutableGuestPointer(GuestLogTrueSizeAddress), &LogTrueSize, sizeof(LogTrueSize)) != 0) {
        OutputFault = true;
      }
    }
  }

  if (OutputFault) {
    if (Result >= 0) {
      const int SavedErrno = errno;
      (void)::close(static_cast<int>(Result));
      errno = SavedErrno;
    }
    return -EFAULT;
  }
  return Result;
}

long QueryMapInfo(int MapFD, struct bpf_map_info& Info) noexcept {
  struct alignas(struct bpf_map_info) InfoProbeBuffer {
    std::byte Bytes[sizeof(struct bpf_map_info) + 1] {};
  } Probe;

  union bpf_attr Attribute {};
  Attribute.info.bpf_fd = static_cast<std::uint32_t>(MapFD);
  Attribute.info.info_len = sizeof(Probe.Bytes);
  Attribute.info.info = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Probe.Bytes));
  // This extra read-only query may be denied by BPF security policy even when
  // a map operation would be allowed; propagate that actual kernel errno.
  const long Result = RawBpf(BPF_OBJ_GET_INFO_BY_FD, &Attribute, sizeof(Attribute));
  if (Result < 0) {
    return Result;
  }

  // map_info and prog_info begin with overlapping fields. Request one extra
  // zero byte and require the map handler's exact returned struct size before
  // interpreting those fields as map key/value sizes.
  if (Attribute.info.info_len != sizeof(Info)) {
    return -EINVAL;
  }
  std::memcpy(&Info, Probe.Bytes, sizeof(Info));
  return 0;
}

long QueryProgramInfo(int ProgramFD, struct bpf_prog_info& Info) noexcept {
  struct alignas(struct bpf_prog_info) InfoProbeBuffer {
    std::byte Bytes[sizeof(struct bpf_prog_info) + 1] {};
  } Probe;

  union bpf_attr Attribute {};
  Attribute.info.bpf_fd = static_cast<std::uint32_t>(ProgramFD);
  Attribute.info.info_len = sizeof(Probe.Bytes);
  Attribute.info.info = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Probe.Bytes));
  // All nested pointers and capacities are zero in this read-only probe.
  const long Result = RawBpf(BPF_OBJ_GET_INFO_BY_FD, &Attribute, sizeof(Attribute));
  if (Result < 0) {
    return Result;
  }
  if (Attribute.info.info_len != sizeof(Info)) {
    return -EINVAL;
  }
  std::memcpy(&Info, Probe.Bytes, sizeof(Info));
  return 0;
}

long QueryBTFInfo(int BTF_FD, struct bpf_btf_info& Info) noexcept {
  struct alignas(struct bpf_btf_info) InfoProbeBuffer {
    std::byte Bytes[sizeof(struct bpf_btf_info) + 1] {};
  } Probe;

  union bpf_attr Attribute {};
  Attribute.info.bpf_fd = static_cast<std::uint32_t>(BTF_FD);
  Attribute.info.info_len = sizeof(Probe.Bytes);
  Attribute.info.info = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Probe.Bytes));
  // BTF info overlaps the map/program info prefix. The extra zero byte and
  // exact returned length distinguish it without interpreting shared fields.
  const long Result = RawBpf(BPF_OBJ_GET_INFO_BY_FD, &Attribute, sizeof(Attribute));
  if (Result < 0) {
    return Result;
  }
  if (Attribute.info.info_len != sizeof(Info)) {
    return -EINVAL;
  }
  std::memcpy(&Info, Probe.Bytes, sizeof(Info));
  return 0;
}

long CopyGuestOutput(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, const void* Source,
                     std::size_t Length, std::uint32_t GuestWordBits) noexcept;

long CopyGuestOutputPartial(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, const void* Source,
                            std::size_t Length, std::uint32_t GuestWordBits) noexcept {
  if (Length == 0) {
    return 0;
  }
  if (!IsNumericallyValidGuestRange(GuestAddress, Length, GuestWordBits) ||
      GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Wasm64CopyToUserPartial(MutableGuestPointer(GuestAddress), Source, Length) != 0) {
    return -EFAULT;
  }
  (void)Frame;
  return 0;
}

template<typename T>
long CopyTestRunOutputField(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                            std::size_t FieldOffset, const T& Value, std::uint32_t GuestWordBits) noexcept {
  static_assert(std::is_trivially_copyable_v<T>);
  if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - FieldOffset) {
    return -EFAULT;
  }
  return CopyGuestOutputPartial(Frame, GuestAttributeAddress + FieldOffset, &Value, sizeof(Value), GuestWordBits);
}

void InvalidateTestRunPointers(CapturedAttribute& Captured, const union bpf_attr& Original) noexcept {
  auto& Test = Captured.Attribute->test;
  Test.data_in = Original.test.data_in == 0 ? 0 : static_cast<std::uint64_t>(PointerWord(InvalidUserPointer()));
  Test.data_out = Original.test.data_out == 0 ? 0 : static_cast<std::uint64_t>(PointerWord(InvalidUserPointer()));
  Test.ctx_in = Original.test.ctx_in == 0 ? 0 : static_cast<std::uint64_t>(PointerWord(InvalidUserPointer()));
  Test.ctx_out = Original.test.ctx_out == 0 ? 0 : static_cast<std::uint64_t>(PointerWord(InvalidUserPointer()));
}

long HandleProgramTestRun(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                          CapturedAttribute& Captured, std::uint32_t GuestWordBits) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  // BPF_PROG_TEST_RUN checks the entire unused attr tail before checking the
  // context pointer/size pairs or acquiring the program fd.
  constexpr std::size_t TestAttributeEnd = offsetof(union bpf_attr, test.batch_size) +
    sizeof(OriginalAttribute.test.batch_size);
  const auto* AttributeBytes = reinterpret_cast<const unsigned char*>(Captured.Attribute);
  for (std::size_t Index = TestAttributeEnd; Index < sizeof(union bpf_attr); ++Index) {
    if (AttributeBytes[Index] != 0) {
      return -EINVAL;
    }
  }

  const auto& OriginalTest = OriginalAttribute.test;
  if ((OriginalTest.ctx_size_in != 0 && OriginalTest.ctx_in == 0) ||
      (OriginalTest.ctx_size_in == 0 && OriginalTest.ctx_in != 0) ||
      (OriginalTest.ctx_size_out != 0 && OriginalTest.ctx_out == 0) ||
      (OriginalTest.ctx_size_out == 0 && OriginalTest.ctx_out != 0)) {
    return -EINVAL;
  }

  const std::int32_t GuestProgramFD = std::bit_cast<std::int32_t>(OriginalTest.prog_fd);
  const long DuplicatedResult = DuplicateGuestFD(GuestProgramFD);
  if (DuplicatedResult < 0) {
    return DuplicatedResult;
  }
  const int DuplicatedFD = static_cast<int>(DuplicatedResult);
  ScopedFD ProgramFD {DuplicatedFD};

  struct bpf_prog_info ProgramInfo {};
  const long InfoResult = QueryProgramInfo(DuplicatedFD, ProgramInfo);
  if (InfoResult < 0) {
    return InfoResult;
  }
  if (ProgramInfo.type != BPF_PROG_TYPE_SOCKET_FILTER) {
    // Other program types have different test-run input, output and context
    // contracts. Do not hand their nested guest pointers to the host kernel.
    return -EOPNOTSUPP;
  }

  Captured.Attribute->test.prog_fd = static_cast<std::uint32_t>(DuplicatedFD);

  // The socket-filter handler checks these scalar arguments before touching
  // ctx_in, data_in, or any output pointer. Preserve that validation in the
  // real syscall while making every nested pointer safe.
  constexpr std::uint32_t AcceptedFlags = BPF_F_TEST_SKB_CHECKSUM_COMPLETE;
  if ((OriginalTest.flags & ~AcceptedFlags) != 0 || OriginalTest.cpu != 0 || OriginalTest.batch_size != 0 ||
      OriginalTest.data_size_in < ETH_HLEN) {
    InvalidateTestRunPointers(Captured, OriginalAttribute);
    return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
  }

  const long PageSize = CachedHostPageSize();
  if (PageSize <= 0) {
    return -EIO;
  }
  if (OriginalTest.ctx_size_in > static_cast<std::uint64_t>(PageSize)) {
    // bpf_check_uarg_tail_zero() returns E2BIG for this size before reading
    // ctx_in. Let it do so after its normal context allocation.
    InvalidateTestRunPointers(Captured, OriginalAttribute);
    return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
  }

  OwnedBuffer ContextInputStorage;
  OwnedBuffer ContextOutputStorage;
  OwnedBuffer PacketInputStorage;
  OwnedBuffer PacketOutputStorage;

  if (OriginalTest.ctx_in != 0) {
    std::size_t ContextInputSize {};
    if (!ToSize(OriginalTest.ctx_size_in, ContextInputSize)) {
      return -ENOMEM;
    }
    constexpr std::size_t KnownContextSize = sizeof(struct __sk_buff);
    if (ContextInputSize > KnownContextSize) {
      const std::size_t TailSize = ContextInputSize - KnownContextSize;
      if (OriginalTest.ctx_in > std::numeric_limits<std::uint64_t>::max() - KnownContextSize) {
        InvalidateTestRunPointers(Captured, OriginalAttribute);
        return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
      }
      const std::uint64_t TailAddress = OriginalTest.ctx_in + KnownContextSize;
      const TailCheckResult Tail = IsNumericallyValidGuestRange(TailAddress, TailSize, GuestWordBits) &&
          TailAddress <= std::numeric_limits<std::uintptr_t>::max() ?
        CheckGuestTailZero(Frame, TailAddress, TailSize, GuestWordBits) : TailCheckResult::Fault;
      if (Tail == TailCheckResult::Fault) {
        InvalidateTestRunPointers(Captured, OriginalAttribute);
        return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
      }
      if (Tail == TailCheckResult::NonZero) {
        // The real check stops at the first nonzero tail word. Recreate that
        // result in the owned input so the kernel keeps allocation/error order.
        if (!ContextInputStorage.Allocate(ContextInputSize)) {
          return -ENOMEM;
        }
        static_cast<std::byte*>(ContextInputStorage.Get())[KnownContextSize] = std::byte {1};
        InvalidateTestRunPointers(Captured, OriginalAttribute);
        Captured.Attribute->test.ctx_in = static_cast<std::uint64_t>(PointerWord(ContextInputStorage.Get()));
        return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
      }
    }
    const std::size_t ContextPrefixSize = std::min<std::size_t>(ContextInputSize, sizeof(struct __sk_buff));
    if (!IsNumericallyValidGuestRange(OriginalTest.ctx_in, ContextPrefixSize, GuestWordBits) ||
        OriginalTest.ctx_in > std::numeric_limits<std::uintptr_t>::max()) {
      InvalidateTestRunPointers(Captured, OriginalAttribute);
      return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
    }
    if (!ContextInputStorage.Allocate(ContextInputSize)) {
      return -ENOMEM;
    }
    if (Wasm64CopyFromUser(ContextInputStorage.Get(), GuestPointer(OriginalTest.ctx_in), ContextPrefixSize) != 0) {
      InvalidateTestRunPointers(Captured, OriginalAttribute);
      return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
    }
    Captured.Attribute->test.ctx_in =
      static_cast<std::uint64_t>(PointerWord(ContextInputStorage.Get()));
  }

  std::size_t PacketInputSize {};
  if (!ToSize(OriginalTest.data_size_in, PacketInputSize)) {
    return -ENOMEM;
  }
  if (OriginalTest.data_in == 0) {
    // The kernel reports this packet-input EFAULT before it can write any
    // output. Keep context input staged so its earlier validation still wins.
    InvalidateTestRunPointers(Captured, OriginalAttribute);
    if (OriginalTest.ctx_in != 0) {
      Captured.Attribute->test.ctx_in = static_cast<std::uint64_t>(PointerWord(ContextInputStorage.Get()));
    }
    return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
  }
  if (OriginalTest.data_in != 0) {
    if (!IsNumericallyValidGuestRange(OriginalTest.data_in, PacketInputSize, GuestWordBits) ||
        OriginalTest.data_in > std::numeric_limits<std::uintptr_t>::max()) {
      InvalidateTestRunPointers(Captured, OriginalAttribute);
      if (OriginalTest.ctx_in != 0) {
        Captured.Attribute->test.ctx_in = static_cast<std::uint64_t>(PointerWord(ContextInputStorage.Get()));
      }
      return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
    }
    if (!PacketInputStorage.Allocate(PacketInputSize)) {
      return -ENOMEM;
    }
    if (Wasm64CopyFromUser(PacketInputStorage.Get(), GuestPointer(OriginalTest.data_in), PacketInputSize) != 0) {
      InvalidateTestRunPointers(Captured, OriginalAttribute);
      if (OriginalTest.ctx_in != 0) {
        Captured.Attribute->test.ctx_in = static_cast<std::uint64_t>(PointerWord(ContextInputStorage.Get()));
      }
      return RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
    }
    Captured.Attribute->test.data_in = static_cast<std::uint64_t>(PointerWord(PacketInputStorage.Get()));
  }

  if (OriginalTest.ctx_out != 0) {
    if (!ContextOutputStorage.Allocate(sizeof(struct __sk_buff))) {
      return -ENOMEM;
    }
    Captured.Attribute->test.ctx_out =
      static_cast<std::uint64_t>(PointerWord(ContextOutputStorage.Get()));
  }

  std::size_t PacketOutputSize {};
  if (OriginalTest.data_out != 0) {
    const std::uint32_t RequestedOutputSize = OriginalTest.data_size_out;
    PacketOutputSize = RequestedOutputSize == 0 ? PacketInputSize :
      std::min<std::size_t>(PacketInputSize, RequestedOutputSize);
    if (!PacketOutputStorage.Allocate(PacketOutputSize)) {
      return -ENOMEM;
    }
    Captured.Attribute->test.data_out = static_cast<std::uint64_t>(PointerWord(PacketOutputStorage.Get()));
  }

  const long Result = RawBpf(BPF_PROG_TEST_RUN, Captured.Storage.Get(), Captured.Size);
  if (Result != 0 && Result != -ENOSPC) {
    return Result;
  }

  const std::uint32_t RequiredPacketSize = Captured.Attribute->test.data_size_out;
  const std::uint32_t RequestedPacketSize = OriginalTest.data_size_out;
  // The pinned socket-filter helper set has no skb length-changing helpers;
  // packet output must therefore fit the exact input-sized staging buffer.
  if (RequiredPacketSize > OriginalTest.data_size_in) {
    return -EOPNOTSUPP;
  }
  const bool PacketOutputTooSmall = RequestedPacketSize != 0 && RequiredPacketSize > RequestedPacketSize;
  const std::size_t PacketBytesToCopy = PacketOutputTooSmall ? RequestedPacketSize : RequiredPacketSize;

  // bpf_test_finish() copies packet bytes first, then data_size_out, retval,
  // and duration. A fault at any step stops later output writes.
  if (OriginalTest.data_out != 0 &&
      CopyGuestOutputPartial(Frame, OriginalTest.data_out, PacketOutputStorage.Get(), PacketBytesToCopy,
                             GuestWordBits) < 0) {
    return -EFAULT;
  }
  constexpr std::size_t DataSizeOutOffset = offsetof(union bpf_attr, test.data_size_out);
  constexpr std::size_t RetvalOffset = offsetof(union bpf_attr, test.retval);
  constexpr std::size_t DurationOffset = offsetof(union bpf_attr, test.duration);
  if (CopyTestRunOutputField(Frame, GuestAttributeAddress, DataSizeOutOffset, RequiredPacketSize, GuestWordBits) < 0 ||
      CopyTestRunOutputField(Frame, GuestAttributeAddress, RetvalOffset, Captured.Attribute->test.retval,
                             GuestWordBits) < 0 ||
      CopyTestRunOutputField(Frame, GuestAttributeAddress, DurationOffset, Captured.Attribute->test.duration,
                             GuestWordBits) < 0) {
    return -EFAULT;
  }

  if (PacketOutputTooSmall) {
    return -ENOSPC;
  }

  if (OriginalTest.ctx_out != 0) {
    const std::uint32_t RequiredContextSize = Captured.Attribute->test.ctx_size_out;
    const std::size_t ContextBytesToCopy = std::min<std::size_t>(sizeof(struct __sk_buff), OriginalTest.ctx_size_out);
    if (CopyGuestOutputPartial(Frame, OriginalTest.ctx_out, ContextOutputStorage.Get(), ContextBytesToCopy,
                               GuestWordBits) < 0) {
      return -EFAULT;
    }
    constexpr std::size_t ContextSizeOutOffset = offsetof(union bpf_attr, test.ctx_size_out);
    if (CopyTestRunOutputField(Frame, GuestAttributeAddress, ContextSizeOutOffset, RequiredContextSize,
                               GuestWordBits) < 0) {
      return -EFAULT;
    }
    if (OriginalTest.ctx_size_out < RequiredContextSize) {
      return -ENOSPC;
    }
  }

  return 0;
}

bool HasUnsupportedProgramInfoMetadata(const struct bpf_prog_info& Info) noexcept {
  return Info.jited_prog_len != 0 || Info.jited_prog_insns != 0 || Info.nr_jited_ksyms != 0 ||
    Info.nr_jited_func_lens != 0 || Info.jited_ksyms != 0 || Info.jited_func_lens != 0 ||
    Info.func_info_rec_size != 0 || Info.func_info != 0 || Info.nr_func_info != 0 ||
    Info.nr_line_info != 0 || Info.line_info != 0 || Info.jited_line_info != 0 ||
    Info.nr_jited_line_info != 0 || Info.line_info_rec_size != 0 || Info.jited_line_info_rec_size != 0 ||
    Info.nr_prog_tags != 0 || Info.prog_tags != 0;
}

long CopyGuestOutput(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, const void* Source,
                     std::size_t Length, std::uint32_t GuestWordBits) noexcept {
  if (Length == 0) {
    return 0;
  }
  if (!IsNumericallyValidGuestRange(GuestAddress, Length, GuestWordBits) ||
      GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Wasm64CopyToUser(MutableGuestPointer(GuestAddress), Source, Length) != 0) {
    return -EFAULT;
  }
  return 0;
}

long HandleBTFLoad(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                   CapturedAttribute& Captured, std::uint32_t GuestWordBits) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::uint32_t BTFSize = OriginalAttribute.btf_size;
  const std::uint64_t GuestBTFAddress = OriginalAttribute.btf;
  char EmptyLogBuffer {};
  if (BTFSize > KernelBtfMaximumSize) {
    // The pinned kernel rejects this scalar size before setting up the log or
    // reading the BTF bytes. Keep both nested pointers out of the host call.
    Captured.Attribute->btf = PointerWord(InvalidUserPointer());
    Captured.Attribute->btf_log_buf = OriginalAttribute.btf_log_buf != 0
      ? PointerWord(&EmptyLogBuffer)
      : 0;
    return RawBpf(BPF_BTF_LOAD, Captured.Storage.Get(), Captured.Size);
  }

  OwnedBuffer BTFStorage;
  bool BTFInputReadable = true;
  if (BTFSize != 0) {
    if (!BTFStorage.Allocate(BTFSize)) {
      return -ENOMEM;
    }
    BTFInputReadable = IsNumericallyValidGuestRange(GuestBTFAddress, BTFSize, GuestWordBits) &&
      GuestBTFAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestBTFAddress, BTFSize, PROT_READ) == 0 &&
      Wasm64CopyFromUser(BTFStorage.Get(), GuestPointer(GuestBTFAddress), BTFSize) == 0;
    Captured.Attribute->btf = BTFInputReadable
      ? PointerWord(BTFStorage.Get())
      : PointerWord(InvalidUserPointer());
  } else {
    Captured.Attribute->btf = 0;
  }

  const std::uint64_t GuestLogAddress = OriginalAttribute.btf_log_buf;
  const std::uint32_t LogSize = OriginalAttribute.btf_log_size;
  const std::uint32_t LogLevel = OriginalAttribute.btf_log_level;
  const bool LogArgumentsValid = ((GuestLogAddress != 0) == (LogSize != 0)) &&
    (GuestLogAddress == 0 || LogLevel != 0) &&
    (LogLevel & ~(KernelBpfLogMask | KernelBpfLogKernel)) == 0 &&
    LogSize <= KernelBpfLogSizeMax;
  const bool KernelLog = LogLevel == KernelBpfLogKernel;
  OwnedBuffer LogStorage;
  bool GuestLogBufferWritable = false;
  if (GuestLogAddress != 0 && LogSize != 0 && LogArgumentsValid && !KernelLog) {
    GuestLogBufferWritable = IsNumericallyValidGuestRange(GuestLogAddress, LogSize, GuestWordBits) &&
      GuestLogAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestLogAddress, LogSize, PROT_WRITE) == 0;
    if (GuestLogBufferWritable && !LogStorage.Allocate(LogSize)) {
      return -ENOMEM;
    }
  }

  if (GuestLogAddress == 0) {
    Captured.Attribute->btf_log_buf = 0;
  } else if (GuestLogBufferWritable && LogStorage.Get() != nullptr) {
    Captured.Attribute->btf_log_buf = PointerWord(LogStorage.Get());
  } else if (LogArgumentsValid && !KernelLog && LogSize != 0) {
    Captured.Attribute->btf_log_buf = PointerWord(InvalidUserPointer());
  } else {
    // Invalid log scalars are checked by bpf_vlog_init before any access.
    // Retain the original non-nullness without forwarding the guest pointer.
    Captured.Attribute->btf_log_buf = PointerWord(&EmptyLogBuffer);
  }

  const bool LogTrueSizeFieldPresent = AttributeFieldPresent(
    Captured.Size, offsetof(union bpf_attr, btf_log_true_size),
    sizeof(OriginalAttribute.btf_log_true_size));
  if (LogTrueSizeFieldPresent) {
    Captured.Attribute->btf_log_true_size = UnwrittenLogTrueSize;
  }

  const long Result = RawBpf(BPF_BTF_LOAD, Captured.Storage.Get(), Captured.Size);
  bool OutputFault = false;

  const std::uint32_t LogTrueSize = Captured.Attribute->btf_log_true_size;
  const bool LogTrueSizeWritten = LogTrueSizeFieldPresent &&
    (LogTrueSize != UnwrittenLogTrueSize || Result >= 0);
  std::size_t LogBytesToCopy {};
  if (LogStorage.Get() != nullptr && LogSize != 0) {
    if (LogTrueSizeWritten) {
      const auto ActualLogBufferLength = FindCapturedLogLength(LogStorage.Get(), LogSize);
      const auto MinimumWrittenLength = LogTrueSize != 0 ? std::size_t {1} : std::size_t {0};
      LogBytesToCopy = std::min<std::size_t>(std::max(ActualLogBufferLength, MinimumWrittenLength),
                                             std::min<std::size_t>(LogTrueSize, LogSize));
    } else if (!LogTrueSizeFieldPresent) {
      LogBytesToCopy = FindCapturedLogLength(LogStorage.Get(), LogSize);
    }
    if (LogBytesToCopy != 0 &&
        CopyGuestOutput(Frame, GuestLogAddress, LogStorage.Get(), LogBytesToCopy, GuestWordBits) < 0) {
      OutputFault = true;
    }
  }

  if (LogTrueSizeWritten) {
    constexpr std::size_t LogTrueSizeOffset = offsetof(union bpf_attr, btf_log_true_size);
    if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - LogTrueSizeOffset ||
        CopyGuestOutput(Frame, GuestAttributeAddress + LogTrueSizeOffset, &LogTrueSize, sizeof(LogTrueSize),
                        GuestWordBits) < 0) {
      OutputFault = true;
    }
  }

  if (OutputFault) {
    if (Result >= 0) {
      const int SavedErrno = errno;
      (void)::close(static_cast<int>(Result));
      errno = SavedErrno;
    }
    return -EFAULT;
  }
  return Result;
}

long HandleProgramGetInfo(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                          CapturedAttribute& Captured, std::uint32_t GuestWordBits, int ProgramFD,
                          const struct bpf_prog_info& ProbeInfo) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::uint64_t GuestInfoAddress = OriginalAttribute.info.info;
  const std::uint32_t RequestedInfoLength = OriginalAttribute.info.info_len;
  Captured.Attribute->info.bpf_fd = static_cast<std::uint32_t>(ProgramFD);

  const long PageSize = CachedHostPageSize();
  if (PageSize <= 0) {
    return -EIO;
  }
  if (RequestedInfoLength > static_cast<std::uint64_t>(PageSize)) {
    // The pinned handler rejects this before reading the nested info pointer.
    Captured.Attribute->info.info = 0;
    return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
  }

  constexpr std::size_t KnownProgramInfoLength = offsetof(struct bpf_prog_info, attach_btf_id) +
    sizeof(((struct bpf_prog_info*)nullptr)->attach_btf_id);
  if (RequestedInfoLength > KnownProgramInfoLength) {
    if (GuestInfoAddress > std::numeric_limits<std::uint64_t>::max() - KnownProgramInfoLength) {
      Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
      return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
    }

    const auto TailResult = CheckGuestTailZero(Frame, GuestInfoAddress + KnownProgramInfoLength,
                                               RequestedInfoLength - KnownProgramInfoLength, GuestWordBits);
    if (TailResult == TailCheckResult::NonZero) {
      return -E2BIG;
    }
    if (TailResult == TailCheckResult::Fault) {
      Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
      return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
    }
  }

  const std::size_t InfoInputLength = std::min<std::size_t>(sizeof(struct bpf_prog_info), RequestedInfoLength);
  struct bpf_prog_info InputInfo {};
  if (InfoInputLength != 0 &&
      (!IsNumericallyValidGuestRange(GuestInfoAddress, InfoInputLength, GuestWordBits) ||
       GuestInfoAddress > std::numeric_limits<std::uintptr_t>::max() ||
       Wasm64CopyFromUser(&InputInfo, GuestPointer(GuestInfoAddress), InfoInputLength) != 0)) {
    // Keep the guest pointer out of the host syscall while allowing the real
    // BPF command to retain its own descriptor/permission/error ordering.
    Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
    return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
  }

  if (HasUnsupportedProgramInfoMetadata(InputInfo)) {
    return -EOPNOTSUPP;
  }

  OwnedBuffer InfoStorage;
  const std::size_t InfoStorageLength = std::max<std::size_t>(sizeof(struct bpf_prog_info), RequestedInfoLength);
  if (!InfoStorage.Allocate(InfoStorageLength)) {
    return -ENOMEM;
  }
  auto* StagedInfo = static_cast<struct bpf_prog_info*>(InfoStorage.Get());
  if (InfoInputLength != 0) {
    std::memcpy(StagedInfo, &InputInfo, InfoInputLength);
  }

  const std::uint32_t RequestedMapIDCount = InputInfo.nr_map_ids;
  const std::uint64_t GuestMapIDsAddress = InputInfo.map_ids;
  const bool MapIDsPointerFullyPresent = AttributeFieldPresent(
    static_cast<std::uint32_t>(InfoInputLength), offsetof(struct bpf_prog_info, map_ids), sizeof(InputInfo.map_ids));
  if (RequestedMapIDCount != 0 && GuestMapIDsAddress != 0 && !MapIDsPointerFullyPresent) {
    return -EOPNOTSUPP;
  }

  const std::uint32_t RequestedXlatedLength = InputInfo.xlated_prog_len;
  const std::uint64_t GuestXlatedAddress = InputInfo.xlated_prog_insns;
  const bool XlatedPointerFullyPresent = AttributeFieldPresent(
    static_cast<std::uint32_t>(InfoInputLength), offsetof(struct bpf_prog_info, xlated_prog_insns),
    sizeof(InputInfo.xlated_prog_insns));
  if (RequestedXlatedLength != 0 && GuestXlatedAddress != 0 && !XlatedPointerFullyPresent) {
    return -EOPNOTSUPP;
  }

  const std::size_t MapIDCountToStage = std::min<std::size_t>(RequestedMapIDCount, ProbeInfo.nr_map_ids);
  OwnedBuffer MapIDStorage;
  if (GuestMapIDsAddress != 0) {
    if (!MapIDStorage.Allocate(MapIDCountToStage * sizeof(std::uint32_t))) {
      return -ENOMEM;
    }
    std::memset(MapIDStorage.Get(), 0xff, MapIDCountToStage * sizeof(std::uint32_t));
    StagedInfo->map_ids = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(MapIDStorage.Get()));
  } else {
    StagedInfo->map_ids = 0;
  }

  const std::size_t XlatedBytesToStage = std::min<std::size_t>(RequestedXlatedLength, ProbeInfo.xlated_prog_len);
  OwnedBuffer XlatedStorage;
  if (GuestXlatedAddress != 0) {
    if (!XlatedStorage.Allocate(XlatedBytesToStage)) {
      return -ENOMEM;
    }
    StagedInfo->xlated_prog_insns = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(XlatedStorage.Get()));
  } else {
    StagedInfo->xlated_prog_insns = 0;
  }

  Captured.Attribute->info.info = RequestedInfoLength == 0
    ? 0
    : static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(InfoStorage.Get()));
  const long Result = RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);

  std::size_t WrittenMapIDCount {};
  if (GuestMapIDsAddress != 0 && RequestedMapIDCount != 0) {
    const auto* MapIDs = static_cast<const std::uint32_t*>(MapIDStorage.Get());
    while (WrittenMapIDCount < MapIDCountToStage && MapIDs[WrittenMapIDCount] != UINT32_MAX) {
      ++WrittenMapIDCount;
    }
  }

  // map_ids is the first nested output in the pinned kernel. Preserve any
  // complete prefix it produced even if a later field causes the syscall to
  // fail. The UINT32_MAX sentinel is outside the kernel's valid ID range.
  if (WrittenMapIDCount != 0) {
    const long CopyResult = CopyGuestOutput(Frame, GuestMapIDsAddress, MapIDStorage.Get(),
                                            WrittenMapIDCount * sizeof(std::uint32_t), GuestWordBits);
    if (CopyResult < 0) {
      return CopyResult;
    }
  }
  if (Result < 0) {
    return Result;
  }

  if (GuestMapIDsAddress != 0 && RequestedMapIDCount != 0 && WrittenMapIDCount != MapIDCountToStage) {
    return -EIO;
  }

  if (GuestMapIDsAddress != 0) {
    StagedInfo->map_ids = GuestMapIDsAddress;
  }

  bool XlatedOutputProduced = false;
  const std::uint64_t HostXlatedAddress = GuestXlatedAddress != 0
    ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(XlatedStorage.Get()))
    : 0;
  if (StagedInfo->xlated_prog_insns == HostXlatedAddress && GuestXlatedAddress != 0) {
    XlatedOutputProduced = true;
    StagedInfo->xlated_prog_insns = GuestXlatedAddress;
  } else if (StagedInfo->xlated_prog_insns != 0) {
    // A nonzero value other than our private staging address is never a
    // guest pointer we may safely return or forward.
    return -EIO;
  }
  // A zero pointer is a real kernel result when raw instruction dumping is
  // not permitted. Do not replace it with the original guest address.
  const std::size_t OutputXlatedLength = std::min<std::size_t>(
    XlatedBytesToStage, std::min<std::size_t>(RequestedXlatedLength, StagedInfo->xlated_prog_len));
  if (XlatedOutputProduced && OutputXlatedLength != 0) {
    const long CopyResult = CopyGuestOutput(Frame, GuestXlatedAddress, XlatedStorage.Get(), OutputXlatedLength,
                                            GuestWordBits);
    if (CopyResult < 0) {
      return CopyResult;
    }
  }

  const std::uint32_t OutputInfoLength = Captured.Attribute->info.info_len;
  if (OutputInfoLength > InfoInputLength) {
    return -EIO;
  }
  if (OutputInfoLength != 0) {
    if (!IsNumericallyValidGuestRange(GuestInfoAddress, OutputInfoLength, GuestWordBits) ||
        GuestInfoAddress > std::numeric_limits<std::uintptr_t>::max()) {
      return -EFAULT;
    }
    if (Wasm64CopyToUser(MutableGuestPointer(GuestInfoAddress), StagedInfo, OutputInfoLength) != 0) {
      return -EFAULT;
    }
  }

  constexpr std::size_t InfoLengthOffset = offsetof(union bpf_attr, info.info_len);
  if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - InfoLengthOffset) {
    return -EFAULT;
  }
  const std::uint64_t GuestInfoLengthAddress = GuestAttributeAddress + InfoLengthOffset;
  const std::uint32_t ReturnedInfoLength = Captured.Attribute->info.info_len;
  if (CopyGuestOutput(Frame, GuestInfoLengthAddress, &ReturnedInfoLength, sizeof(ReturnedInfoLength), GuestWordBits) < 0) {
    return -EFAULT;
  }
  return Result;
}

long HandleBTFGetInfo(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                      CapturedAttribute& Captured, std::uint32_t GuestWordBits, int BTFFD,
                      const struct bpf_btf_info& ProbeInfo) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::uint64_t GuestInfoAddress = OriginalAttribute.info.info;
  const std::uint32_t RequestedInfoLength = OriginalAttribute.info.info_len;
  Captured.Attribute->info.bpf_fd = static_cast<std::uint32_t>(BTFFD);

  const long PageSize = CachedHostPageSize();
  if (PageSize <= 0) {
    return -EIO;
  }
  if (RequestedInfoLength > static_cast<std::uint64_t>(PageSize)) {
    Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
    return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
  }

  if (RequestedInfoLength > sizeof(struct bpf_btf_info)) {
    if (GuestInfoAddress > std::numeric_limits<std::uint64_t>::max() - sizeof(struct bpf_btf_info)) {
      Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
      return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
    }
    const auto TailResult = CheckGuestTailZero(Frame, GuestInfoAddress + sizeof(struct bpf_btf_info),
                                               RequestedInfoLength - sizeof(struct bpf_btf_info), GuestWordBits);
    if (TailResult == TailCheckResult::NonZero) {
      return -E2BIG;
    }
    if (TailResult == TailCheckResult::Fault) {
      Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
      return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
    }
  }

  const std::size_t InfoInputLength = std::min<std::size_t>(sizeof(struct bpf_btf_info), RequestedInfoLength);
  struct bpf_btf_info InputInfo {};
  if (InfoInputLength != 0 &&
      (!IsNumericallyValidGuestRange(GuestInfoAddress, InfoInputLength, GuestWordBits) ||
       GuestInfoAddress > std::numeric_limits<std::uintptr_t>::max() ||
       Wasm64CopyFromUser(&InputInfo, GuestPointer(GuestInfoAddress), InfoInputLength) != 0)) {
    Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
    return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
  }

  OwnedBuffer InfoStorage;
  auto* StagedInfo = static_cast<struct bpf_btf_info*>(nullptr);
  if (InfoInputLength != 0) {
    if (!InfoStorage.Allocate(sizeof(struct bpf_btf_info))) {
      return -ENOMEM;
    }
    StagedInfo = static_cast<struct bpf_btf_info*>(InfoStorage.Get());
    std::memcpy(StagedInfo, &InputInfo, InfoInputLength);
  }

  const std::uint64_t GuestBTFAddress = InputInfo.btf;
  const std::size_t BTFBytesToCopy = std::min<std::size_t>(InputInfo.btf_size, ProbeInfo.btf_size);
  OwnedBuffer BTFStorage;
  bool BTFOutputWritable = true;
  if (BTFBytesToCopy != 0) {
    BTFOutputWritable = IsNumericallyValidGuestRange(GuestBTFAddress, BTFBytesToCopy, GuestWordBits) &&
      GuestBTFAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestBTFAddress, BTFBytesToCopy, PROT_WRITE) == 0;
    if (BTFOutputWritable && !BTFStorage.Allocate(BTFBytesToCopy)) {
      return -ENOMEM;
    }
  }

  char EmptyNameBuffer {};
  const std::uint64_t GuestNameAddress = InputInfo.name;
  const std::uint32_t GuestNameCapacity = InputInfo.name_len;
  const bool NamePairValid = (GuestNameAddress != 0) == (GuestNameCapacity != 0);
  std::size_t NameBytesToCopy {};
  if (GuestNameAddress != 0 && GuestNameCapacity != 0) {
    const std::uint64_t KernelNameWithNUL = static_cast<std::uint64_t>(ProbeInfo.name_len) + 1;
    NameBytesToCopy = static_cast<std::size_t>(std::min<std::uint64_t>(GuestNameCapacity, KernelNameWithNUL));
  }
  OwnedBuffer NameStorage;
  bool NameOutputWritable = true;
  if (NameBytesToCopy != 0) {
    NameOutputWritable = IsNumericallyValidGuestRange(GuestNameAddress, NameBytesToCopy, GuestWordBits) &&
      GuestNameAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestNameAddress, NameBytesToCopy, PROT_WRITE) == 0;
    if (NameOutputWritable && !NameStorage.Allocate(NameBytesToCopy)) {
      return -ENOMEM;
    }
  }

  if (StagedInfo != nullptr) {
    if (BTFBytesToCopy != 0) {
      StagedInfo->btf = BTFOutputWritable
        ? PointerWord(BTFStorage.Get())
        : PointerWord(InvalidUserPointer());
    } else {
      StagedInfo->btf = GuestBTFAddress != 0 &&
          IsNumericallyValidGuestRange(GuestBTFAddress, 0, GuestWordBits)
        ? PointerWord(&EmptyNameBuffer)
        : GuestBTFAddress != 0 ? PointerWord(InvalidUserPointer()) : 0;
    }

    if (GuestNameAddress == 0) {
      StagedInfo->name = 0;
    } else if (GuestNameCapacity == 0 || NameBytesToCopy == 0) {
      // The kernel validates the pointer/length pair after copying BTF bytes.
      StagedInfo->name = PointerWord(&EmptyNameBuffer);
    } else {
      StagedInfo->name = NameOutputWritable
        ? PointerWord(NameStorage.Get())
        : PointerWord(InvalidUserPointer());
    }
  }

  Captured.Attribute->info.info = InfoInputLength == 0 ? 0 : PointerWord(InfoStorage.Get());
  const long Result = RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);

  // The kernel copies BTF bytes first. It can then fail on the name pointer or
  // return ENOSPC after writing the truncated name and info structure.
  const bool ResultMayHaveWrittenBTF = Result == 0 || Result == -ENOSPC ||
    Result == -EINVAL || Result == -EFAULT;
  if (BTFBytesToCopy != 0 && BTFOutputWritable && ResultMayHaveWrittenBTF) {
    if (CopyGuestOutput(Frame, GuestBTFAddress, BTFStorage.Get(), BTFBytesToCopy, GuestWordBits) < 0) {
      return -EFAULT;
    }
  }

  if (Result < 0 && Result != -ENOSPC) {
    return Result;
  }
  if (Result == -ENOSPC && !NamePairValid) {
    // A valid BTF response can only return ENOSPC for a short non-null name
    // buffer, so this is an unexpected kernel/result combination.
    return -EIO;
  }
  if (Result == -ENOSPC || Result == 0) {
    const std::uint32_t ReturnedNameLength = StagedInfo != nullptr ? StagedInfo->name_len : 0;
    const std::size_t NameOutputLength = std::min<std::size_t>(
      GuestNameCapacity, static_cast<std::size_t>(ReturnedNameLength) + 1);
    if (NameOutputLength != 0 && GuestNameAddress != 0) {
      if (NameOutputLength > NameBytesToCopy) {
        return -EIO;
      }
      if (!NameOutputWritable || NameStorage.Get() == nullptr ||
          CopyGuestOutput(Frame, GuestNameAddress, NameStorage.Get(), NameOutputLength, GuestWordBits) < 0) {
        return -EFAULT;
      }
    }
  }

  if (Result == -EINVAL || Result == -EFAULT) {
    return Result;
  }

  if (StagedInfo != nullptr) {
    // These fields are in/out in the UAPI. Never return our private staging
    // addresses in the guest's info record.
    StagedInfo->btf = GuestBTFAddress;
    StagedInfo->name = GuestNameAddress;
  }
  const std::uint32_t OutputInfoLength = Captured.Attribute->info.info_len;
  if (OutputInfoLength > InfoInputLength) {
    return -EIO;
  }
  if (OutputInfoLength != 0 &&
      CopyGuestOutput(Frame, GuestInfoAddress, StagedInfo, OutputInfoLength, GuestWordBits) < 0) {
    return -EFAULT;
  }

  constexpr std::size_t InfoLengthOffset = offsetof(union bpf_attr, info.info_len);
  if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - InfoLengthOffset ||
      CopyGuestOutput(Frame, GuestAttributeAddress + InfoLengthOffset, &OutputInfoLength, sizeof(OutputInfoLength),
                      GuestWordBits) < 0) {
    return -EFAULT;
  }
  return Result;
}

long HandleObjectGetInfo(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                         CapturedAttribute& Captured, std::uint32_t GuestWordBits) noexcept {
  // BPF_OBJ_GET_INFO_BY_FD checks bytes after its last UAPI field before
  // looking up the fd. Mirror that check before the map-only type query.
  constexpr std::size_t AttributeEnd = offsetof(union bpf_attr, info.info) + sizeof(std::uint64_t);
  const auto* AttributeBytes = reinterpret_cast<const unsigned char*>(Captured.Attribute);
  for (std::size_t Index = AttributeEnd; Index < sizeof(union bpf_attr); ++Index) {
    if (AttributeBytes[Index] != 0) {
      return -EINVAL;
    }
  }

  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::int32_t GuestFD = std::bit_cast<std::int32_t>(OriginalAttribute.info.bpf_fd);
  const int DuplicatedFD = static_cast<int>(DuplicateGuestFD(GuestFD));
  if (DuplicatedFD < 0) {
    return DuplicatedFD;
  }
  ScopedFD ObjectFD {DuplicatedFD};

  struct bpf_map_info MapInfo {};
  const long InfoQueryResult = QueryMapInfo(DuplicatedFD, MapInfo);
  if (InfoQueryResult < 0) {
    if (InfoQueryResult == -EINVAL) {
      struct bpf_prog_info ProgramInfo {};
      const long ProgramQueryResult = QueryProgramInfo(DuplicatedFD, ProgramInfo);
      if (ProgramQueryResult == 0) {
        if (ProgramInfo.type != BPF_PROG_TYPE_SOCKET_FILTER) {
          return -EOPNOTSUPP;
        }
        return HandleProgramGetInfo(Frame, GuestAttributeAddress, Captured, GuestWordBits, DuplicatedFD,
                                    ProgramInfo);
      }
      if (ProgramQueryResult == -EINVAL) {
        struct bpf_btf_info BTFInfo {};
        const long BTFQueryResult = QueryBTFInfo(DuplicatedFD, BTFInfo);
        if (BTFQueryResult == 0) {
          return HandleBTFGetInfo(Frame, GuestAttributeAddress, Captured, GuestWordBits, DuplicatedFD, BTFInfo);
        }
      }
    }
    // Do not interpret a non-map object as map-info unless the distinct
    // program-info structure and supported program type were confirmed.
    return InfoQueryResult;
  }

  const std::uint64_t GuestInfoAddress = OriginalAttribute.info.info;
  const std::uint32_t RequestedInfoLength = OriginalAttribute.info.info_len;
  Captured.Attribute->info.bpf_fd = static_cast<std::uint32_t>(DuplicatedFD);

  const long PageSize = CachedHostPageSize();
  if (PageSize <= 0) {
    return -EIO;
  }
  if (RequestedInfoLength > static_cast<std::uint64_t>(PageSize)) {
    // The real map-info handler rejects this before touching info. Passing a
    // null owned pointer keeps that kernel-side E2BIG check authoritative.
    Captured.Attribute->info.info = 0;
    return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
  }

  constexpr std::size_t KnownMapInfoLength = offsetof(struct bpf_map_info, hash_size) + sizeof(std::uint32_t);
  if (RequestedInfoLength > KnownMapInfoLength) {
    if (GuestInfoAddress > std::numeric_limits<std::uint64_t>::max() - KnownMapInfoLength) {
      Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
      return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
    }

    const auto TailResult = CheckGuestTailZero(Frame, GuestInfoAddress + KnownMapInfoLength,
                                               RequestedInfoLength - KnownMapInfoLength, GuestWordBits);
    if (TailResult == TailCheckResult::NonZero) {
      return -E2BIG;
    }
    if (TailResult == TailCheckResult::Fault) {
      Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
      return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
    }
  }

  const std::size_t InfoInputLength = std::min<std::size_t>(sizeof(struct bpf_map_info), RequestedInfoLength);
  struct bpf_map_info InputInfo {};
  if (InfoInputLength != 0 &&
      (!IsNumericallyValidGuestRange(GuestInfoAddress, InfoInputLength, GuestWordBits) ||
       GuestInfoAddress > std::numeric_limits<std::uintptr_t>::max() ||
       Wasm64CopyFromUser(&InputInfo, GuestPointer(GuestInfoAddress), InfoInputLength) != 0)) {
    Captured.Attribute->info.info = PointerWord(InvalidUserPointer());
    return RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
  }

  OwnedBuffer InfoStorage;
  if (RequestedInfoLength != 0) {
    if (!InfoStorage.Allocate(RequestedInfoLength)) {
      return -ENOMEM;
    }
    std::memcpy(InfoStorage.Get(), &InputInfo, InfoInputLength);
  }

  constexpr std::size_t MapHashBytes = 32;
  std::byte HashStorage[MapHashBytes] {};
  const std::uint64_t GuestHashAddress = InputInfo.hash;
  constexpr std::size_t HashOffset = offsetof(struct bpf_map_info, hash);
  const std::size_t CapturedHashBytes = InfoInputLength > HashOffset
    ? std::min<std::size_t>(sizeof(InputInfo.hash), InfoInputLength - HashOffset)
    : 0;
  if (GuestHashAddress != 0 && CapturedHashBytes != 0) {
    if (CapturedHashBytes == sizeof(InputInfo.hash)) {
      auto* StagedInfo = static_cast<struct bpf_map_info*>(InfoStorage.Get());
      StagedInfo->hash = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HashStorage));
    } else {
      // A partial hash pointer cannot have a copied hash_size field. Keep the
      // pointer nonzero without forwarding any guest pointer; the kernel will
      // preserve its native -EINVAL for the missing/short hash_size.
      static_cast<unsigned char*>(InfoStorage.Get())[HashOffset] = 1;
    }
  }

  Captured.Attribute->info.info = RequestedInfoLength == 0
    ? 0
    : static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(InfoStorage.Get()));
  const long Result = RawBpf(BPF_OBJ_GET_INFO_BY_FD, Captured.Storage.Get(), Captured.Size);
  if (Result < 0) {
    return Result;
  }

  if (GuestHashAddress != 0 && CapturedHashBytes == sizeof(InputInfo.hash)) {
    if (!IsNumericallyValidGuestRange(GuestHashAddress, MapHashBytes, GuestWordBits) ||
        GuestHashAddress > std::numeric_limits<std::uintptr_t>::max() ||
        Wasm64CopyToUser(MutableGuestPointer(GuestHashAddress), HashStorage, MapHashBytes) != 0) {
      return -EFAULT;
    }
    auto* StagedInfo = static_cast<struct bpf_map_info*>(InfoStorage.Get());
    StagedInfo->hash = GuestHashAddress;
  }

  const std::uint32_t OutputInfoLength = Captured.Attribute->info.info_len;
  if (OutputInfoLength > InfoInputLength) {
    return -EIO;
  }
  if (OutputInfoLength != 0 &&
      (!IsNumericallyValidGuestRange(GuestInfoAddress, OutputInfoLength, GuestWordBits) ||
       GuestInfoAddress > std::numeric_limits<std::uintptr_t>::max() ||
       Wasm64CopyToUser(MutableGuestPointer(GuestInfoAddress), InfoStorage.Get(), OutputInfoLength) != 0)) {
    return -EFAULT;
  }

  constexpr std::size_t InfoLengthOffset = offsetof(union bpf_attr, info.info_len);
  if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - InfoLengthOffset) {
    return -EFAULT;
  }
  const std::uint64_t GuestInfoLengthAddress = GuestAttributeAddress + InfoLengthOffset;
  if (!IsNumericallyValidGuestRange(GuestInfoLengthAddress, sizeof(OutputInfoLength), GuestWordBits) ||
      GuestInfoLengthAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Wasm64CopyToUser(MutableGuestPointer(GuestInfoLengthAddress), &OutputInfoLength, sizeof(OutputInfoLength)) != 0) {
    return -EFAULT;
  }
  return Result;
}

long HandleMapFreeze(CapturedAttribute& Captured) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::int32_t GuestFD = std::bit_cast<std::int32_t>(OriginalAttribute.map_fd);
  // Keep the same map object stable from descriptor capture through the one
  // real freeze operation. The kernel remains authoritative for permissions,
  // map type, and the map's current state.
  const int DuplicatedFD = static_cast<int>(DuplicateGuestFD(GuestFD));
  if (DuplicatedFD < 0) {
    return DuplicatedFD;
  }
  ScopedFD MapFD {DuplicatedFD};

  Captured.Attribute->map_fd = static_cast<std::uint32_t>(DuplicatedFD);
  return RawBpf(BPF_MAP_FREEZE, Captured.Storage.Get(), Captured.Size);
}

long HandleObjectPathCommand(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command,
                             CapturedAttribute& Captured) {
  char GuestPath[PATH_MAX];
  const int PathError = FEX::HLE::WafexCopyGuestPath(
    Frame, Captured.Attribute->pathname, GuestPath, sizeof(GuestPath));

  const char* HostPath {};
  fextl::string EmulatedPath;
  if (PathError == ENAMETOOLONG) {
    // Match getname_flags()'s PATH_MAX result while retaining the kernel's
    // validation ordering for command-specific flags and descriptors.
    std::memset(GuestPath, 'x', sizeof(GuestPath));
    HostPath = GuestPath;
  } else if (PathError != 0) {
    // The kernel validates the attr and, for BPF_OBJ_PIN, the BPF FD before
    // it dereferences pathname. Let its single real invocation decide which
    // earlier error takes precedence over this bad guest pointer.
    HostPath = static_cast<const char*>(InvalidUserPointer());
  } else {
    HostPath = GuestPath;
    if (FEX::HLE::_SyscallHandler != nullptr && GuestPath[0] == '/') {
      const bool FollowSymlink = Command == BPF_OBJ_GET;
      EmulatedPath = FEX::HLE::_SyscallHandler->FM.GetEmulatedPath(GuestPath, FollowSymlink);
      if (!EmulatedPath.empty()) {
        HostPath = EmulatedPath.c_str();
      }
    }
  }

  Captured.Attribute->pathname = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HostPath));
  return RawBpf(Command, Captured.Storage.Get(), Captured.Size);
}

bool IsGetNextIDCommand(std::int32_t Command) noexcept {
  return Command == BPF_PROG_GET_NEXT_ID || Command == BPF_MAP_GET_NEXT_ID || Command == BPF_BTF_GET_NEXT_ID;
}

bool IsGetFDByIDCommand(std::int32_t Command) noexcept {
  return Command == BPF_PROG_GET_FD_BY_ID || Command == BPF_MAP_GET_FD_BY_ID || Command == BPF_BTF_GET_FD_BY_ID;
}

long HandleIDCommand(std::uint64_t GuestAttributeAddress, std::int32_t Command,
                     CapturedAttribute& Captured, std::uint32_t GuestWordBits) noexcept {
  if (IsGetFDByIDCommand(Command)) {
    // These commands contain only scalar IDs/flags and return the newly
    // created descriptor directly; kernel ID lookup owns the object ref.
    return RawBpf(Command, Captured.Storage.Get(), Captured.Size);
  }

  if (!IsGetNextIDCommand(Command)) {
    return -EINVAL;
  }

  const long Result = RawBpf(Command, Captured.Storage.Get(), Captured.Size);
  if (Result < 0) {
    return Result;
  }

  // bpf_obj_get_next_id writes next_id only after a successful IDR lookup.
  // Reproduce that single put_user after the raw call, without copying other
  // attr bytes or validating the output before the kernel's checks.
  const std::uint32_t NextID = Captured.Attribute->next_id;
  constexpr std::size_t NextIDOffset = offsetof(union bpf_attr, next_id);
  if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - NextIDOffset) {
    return -EFAULT;
  }
  const std::uint64_t GuestNextIDAddress = GuestAttributeAddress + NextIDOffset;
  if (!IsNumericallyValidGuestRange(GuestNextIDAddress, sizeof(NextID), GuestWordBits) ||
      GuestNextIDAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Wasm64CopyToUser(MutableGuestPointer(GuestNextIDAddress), &NextID, sizeof(NextID)) != 0) {
    return -EFAULT;
  }
  return Result;
}

long HandleElementCommand(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, CapturedAttribute& Captured,
                          std::uint32_t GuestWordBits) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::int32_t GuestFD = std::bit_cast<std::int32_t>(OriginalAttribute.map_fd);
  // Retain a duplicate for the metadata query and final operation so
  // close/reuse of the guest descriptor cannot change the object midway.
  const int DuplicatedFD = static_cast<int>(DuplicateGuestFD(GuestFD));
  if (DuplicatedFD < 0) {
    return DuplicatedFD;
  }
  ScopedFD MapFD {DuplicatedFD};

  struct bpf_map_info Info {};
  const long InfoResult = QueryMapInfo(DuplicatedFD, Info);
  if (InfoResult < 0) {
    return InfoResult;
  }
  const bool QueueStackMap = IsQueueStackMapType(Info.type);
  if (QueueStackMap) {
    if (Command != BPF_MAP_UPDATE_ELEM && Command != BPF_MAP_LOOKUP_ELEM &&
        Command != BPF_MAP_LOOKUP_AND_DELETE_ELEM) {
      return -EOPNOTSUPP;
    }
  } else if (!IsSupportedElementMapType(Info.type)) {
    return -EOPNOTSUPP;
  }
  if ((QueueStackMap ? Info.key_size != 0 : Info.key_size == 0) || Info.value_size == 0) {
    return -EINVAL;
  }
  if ((Info.type == BPF_MAP_TYPE_ARRAY_OF_MAPS && Info.key_size != sizeof(std::uint32_t)) ||
      (IsMapInMapType(Info.type) && Info.value_size != sizeof(std::uint32_t))) {
    return -EINVAL;
  }

  Captured.Attribute->map_fd = static_cast<std::uint32_t>(DuplicatedFD);
  Captured.Attribute->key = 0;
  Captured.Attribute->value = 0;
  Captured.Attribute->next_key = 0;

  const std::uint64_t GuestKey = OriginalAttribute.key;
  const std::uint64_t GuestValue = OriginalAttribute.value;
  std::size_t KeySize {};
  std::size_t ValueSize {};
  if (!ToSize(Info.key_size, KeySize)) {
    return -ENOMEM;
  }
  const bool HasValue = Command == BPF_MAP_UPDATE_ELEM || Command == BPF_MAP_LOOKUP_ELEM ||
    Command == BPF_MAP_LOOKUP_AND_DELETE_ELEM;
  if (HasValue) {
    // LOOKUP_AND_DELETE only accepts BPF_F_LOCK. Other flags are rejected by
    // its syscall path before it consumes this staged value pointer; passing
    // them here avoids reading possible-CPU metadata for those invalid calls.
    const long ValueSizeResult = GetMapValueStorageSize(Info, OriginalAttribute.flags, ValueSize);
    if (ValueSizeResult < 0) {
      return ValueSizeResult;
    }
  }
  OwnedBuffer KeyStorage;
  OwnedBuffer ValueStorage;
  bool KeyInputValid = true;
  bool ValueInputValid = true;

  const bool HasKeyInput = Command != BPF_MAP_GET_NEXT_KEY || GuestKey != 0;
  if (QueueStackMap) {
    // Queue and stack maps have key_size == 0 and require an actually NULL key
    // pointer. A non-NULL key is rejected by the kernel before value copy-in,
    // so preserve that order without ever passing a guest pointer to the host.
    KeyInputValid = GuestKey == 0;
    Captured.Attribute->key = KeyInputValid ? 0 : PointerWord(InvalidUserPointer());
  } else if (Command == BPF_MAP_DELETE_ELEM || Command == BPF_MAP_UPDATE_ELEM || Command == BPF_MAP_LOOKUP_ELEM ||
             Command == BPF_MAP_LOOKUP_AND_DELETE_ELEM || (Command == BPF_MAP_GET_NEXT_KEY && HasKeyInput)) {
    if (!IsNumericallyValidGuestRange(GuestKey, KeySize, GuestWordBits) ||
        GuestKey > std::numeric_limits<std::uintptr_t>::max() ||
        WafexValidateGuestRange(Frame, GuestKey, KeySize, PROT_READ) != 0) {
      KeyInputValid = false;
      // NULL has a valid GET_NEXT_KEY meaning; use an invalid host pointer to
      // preserve EFAULT for a failed non-NULL guest key capture.
      Captured.Attribute->key = Command == BPF_MAP_GET_NEXT_KEY ? PointerWord(InvalidUserPointer()) : 0;
    } else if (!KeyStorage.Allocate(KeySize)) {
      return -ENOMEM;
    } else if (Wasm64CopyFromUser(KeyStorage.Get(), GuestPointer(GuestKey), KeySize) != 0) {
      KeyInputValid = false;
      Captured.Attribute->key = 0;
    } else {
      Captured.Attribute->key = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(KeyStorage.Get()));
    }
  } else {
    Captured.Attribute->key = 0;
  }

  if (KeyInputValid && Command == BPF_MAP_UPDATE_ELEM) {
    if (!IsNumericallyValidGuestRange(GuestValue, ValueSize, GuestWordBits) ||
        GuestValue > std::numeric_limits<std::uintptr_t>::max() ||
        WafexValidateGuestRange(Frame, GuestValue, ValueSize, PROT_READ) != 0) {
      ValueInputValid = false;
      Captured.Attribute->value = 0;
    } else if (!ValueStorage.Allocate(ValueSize)) {
      return -ENOMEM;
    } else if (Wasm64CopyFromUser(ValueStorage.Get(), GuestPointer(GuestValue), ValueSize) != 0) {
      ValueInputValid = false;
      Captured.Attribute->value = 0;
    } else {
      Captured.Attribute->value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ValueStorage.Get()));
    }
  }

  if (!KeyInputValid || !ValueInputValid) {
    return RawBpf(Command, Captured.Storage.Get(), Captured.Size);
  }

  if (Command == BPF_MAP_LOOKUP_ELEM || Command == BPF_MAP_LOOKUP_AND_DELETE_ELEM) {
    if (!ValueStorage.Allocate(ValueSize)) {
      return -ENOMEM;
    }
    Captured.Attribute->value = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ValueStorage.Get()));
    const bool CanCopyOut = IsNumericallyValidGuestRange(GuestValue, ValueSize, GuestWordBits) &&
      GuestValue <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestValue, ValueSize, PROT_WRITE) == 0;
    const long Result = RawBpf(Command, Captured.Storage.Get(), Captured.Size);
    if (Result < 0) {
      return Result;
    }
    if (!CanCopyOut || Wasm64CopyToUser(MutableGuestPointer(GuestValue), ValueStorage.Get(), ValueSize) != 0) {
      return -EFAULT;
    }
    return Result;
  }

  if (Command == BPF_MAP_GET_NEXT_KEY) {
    OwnedBuffer NextKeyStorage;
    if (!NextKeyStorage.Allocate(KeySize)) {
      return -ENOMEM;
    }
    Captured.Attribute->next_key = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(NextKeyStorage.Get()));
    const std::uint64_t GuestNextKey = OriginalAttribute.next_key;
    const bool CanCopyOut = IsNumericallyValidGuestRange(GuestNextKey, KeySize, GuestWordBits) &&
      GuestNextKey <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestNextKey, KeySize, PROT_WRITE) == 0;
    const long Result = RawBpf(Command, Captured.Storage.Get(), Captured.Size);
    if (Result < 0) {
      return Result;
    }
    if (!CanCopyOut || Wasm64CopyToUser(MutableGuestPointer(GuestNextKey), NextKeyStorage.Get(), KeySize) != 0) {
      return -EFAULT;
    }
    return Result;
  }

  return RawBpf(Command, Captured.Storage.Get(), Captured.Size);
}

long HandleLookupBatchCommand(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                              CapturedAttribute& Captured, std::uint32_t GuestWordBits,
                              std::int32_t Command) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::int32_t GuestFD = std::bit_cast<std::int32_t>(OriginalAttribute.batch.map_fd);
  const int DuplicatedFD = static_cast<int>(DuplicateGuestFD(GuestFD));
  if (DuplicatedFD < 0) {
    return DuplicatedFD;
  }
  ScopedFD MapFD {DuplicatedFD};

  struct bpf_map_info Info {};
  const long InfoResult = QueryMapInfo(DuplicatedFD, Info);
  if (InfoResult < 0) {
    return InfoResult;
  }
  if (!IsSupportedMapType(Info.type)) {
    return -EOPNOTSUPP;
  }
  if (Info.key_size == 0 || Info.value_size == 0) {
    return -EINVAL;
  }
  if (IsArrayMapType(Info.type) && Info.key_size != sizeof(std::uint32_t)) {
    return -EINVAL;
  }

  constexpr std::size_t CursorSize = sizeof(std::uint32_t);
  const std::uint32_t RequestedCount = OriginalAttribute.batch.count;
  if (RequestedCount == 0) {
    // The kernel validates the map, read permission, and element flags before
    // returning for count zero, but does not touch any nested pointer.
    Captured.Attribute->batch.in_batch = 0;
    Captured.Attribute->batch.out_batch = 0;
    Captured.Attribute->batch.keys = 0;
    Captured.Attribute->batch.values = 0;
    Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
    return RawBpf(Command, Captured.Storage.Get(), Captured.Size);
  }

  // For a nonzero request, the kernel validates the map and flags before it
  // writes zero to batch.count. Probe that same non-consuming prefix with
  // count zero before touching guest memory, preserving errors such as EBADF,
  // EPERM, and invalid batch flags ahead of a bad guest count pointer.
  Captured.Attribute->batch.count = 0;
  Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
  Captured.Attribute->batch.in_batch = 0;
  Captured.Attribute->batch.out_batch = 0;
  Captured.Attribute->batch.keys = 0;
  Captured.Attribute->batch.values = 0;
  const long ValidationResult = RawBpf(Command, Captured.Storage.Get(), Captured.Size);
  if (ValidationResult < 0) {
    return ValidationResult;
  }
  if (ValidationResult != 0) {
    return -EIO;
  }

  const std::uint64_t CountOffset = offsetof(union bpf_attr, batch.count);
  if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - CountOffset) {
    return -EFAULT;
  }
  const std::uint64_t GuestCountAddress = GuestAttributeAddress + CountOffset;
  auto CopyToGuest = [&](std::uint64_t Address, const void* Source, std::size_t Size) noexcept {
    return CopyGuestOutputPartial(Frame, Address, Source, Size, GuestWordBits) == 0;
  };

  // The positive-count kernel path clears batch.count before it reads
  // in_batch. Do the same before capturing the nested cursor so an in_batch
  // pointer that aliases this field observes zero, not RequestedCount.
  const std::uint32_t InitialCount = 0;
  if (!CopyToGuest(GuestCountAddress, &InitialCount, sizeof(InitialCount))) {
    return -EFAULT;
  }

  std::uint32_t InputCursor {};
  const std::uint64_t GuestInputCursor = OriginalAttribute.batch.in_batch;
  bool InputCursorValid = GuestInputCursor == 0;
  if (GuestInputCursor != 0) {
    InputCursorValid = IsNumericallyValidGuestRange(GuestInputCursor, CursorSize, GuestWordBits) &&
      GuestInputCursor <= std::numeric_limits<std::uintptr_t>::max() &&
      Wasm64CopyFromUser(&InputCursor, GuestPointer(GuestInputCursor), CursorSize) == 0;
  }

  std::size_t KeySize {};
  std::size_t ValueSize {};
  if (!ToSize(Info.key_size, KeySize)) {
    return -ENOMEM;
  }
  const long ValueSizeResult = GetMapValueStorageSize(Info, OriginalAttribute.batch.elem_flags, ValueSize);
  if (ValueSizeResult < 0) {
    return ValueSizeResult;
  }

  // Hash maps can change while the kernel walks buckets, so the total number
  // returned during one walk can exceed their instantaneous max_entries.
  // Arrays have a fixed index space and cannot return more than max_entries.
  const std::uint64_t AllocationCount64 = IsArrayMapType(Info.type) ?
    std::min<std::uint64_t>(RequestedCount, Info.max_entries) : RequestedCount;
  if (AllocationCount64 == 0 || KeySize == 0 || ValueSize == 0 ||
      AllocationCount64 > std::numeric_limits<std::size_t>::max() ||
      AllocationCount64 > std::numeric_limits<std::size_t>::max() / KeySize ||
      AllocationCount64 > std::numeric_limits<std::size_t>::max() / ValueSize) {
    return -ENOMEM;
  }
  const auto AllocationCount = static_cast<std::size_t>(AllocationCount64);
  const std::size_t KeyStorageSize = AllocationCount * KeySize;
  const std::size_t ValueStorageSize = AllocationCount * ValueSize;

  OwnedBuffer KeyStorage;
  OwnedBuffer ValueStorage;
  if (!KeyStorage.AllocateUninitialized(KeyStorageSize) || !ValueStorage.AllocateUninitialized(ValueStorageSize)) {
    return -ENOMEM;
  }

  std::uint32_t OutputCursor = std::numeric_limits<std::uint32_t>::max();
  Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
  Captured.Attribute->batch.count = RequestedCount;
  Captured.Attribute->batch.in_batch = GuestInputCursor == 0 ? 0 :
    (InputCursorValid ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&InputCursor)) :
                        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(InvalidUserPointer())));
  Captured.Attribute->batch.out_batch = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&OutputCursor));
  Captured.Attribute->batch.keys = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(KeyStorage.Get()));
  Captured.Attribute->batch.values = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ValueStorage.Get()));

  const long Result = RawBpf(Command, Captured.Storage.Get(), Captured.Size);
  const std::uint32_t OutputCount = Captured.Attribute->batch.count;
  const bool CursorWritten = OutputCursor != std::numeric_limits<std::uint32_t>::max();

  // A positive LOOKUP_AND_DELETE_BATCH has already removed the returned
  // entries by the time this real operation reaches copyout. If the guest
  // output mapping faults below, report EFAULT and preserve the cleared count;
  // there is no safe retry or rollback for the completed batch.
  // The host never receives guest pointers. If its call failed at an input
  // cursor or inside the map implementation, only the kernel's initial count
  // write is known to be valid; do not expose possibly unwritten staging.
  if (Result == -EFAULT) {
    return Result;
  }
  if (OutputCount > AllocationCount) {
    return -EIO;
  }

  const std::uint64_t GuestKeys = OriginalAttribute.batch.keys;
  const std::uint64_t GuestValues = OriginalAttribute.batch.values;
  for (std::uint32_t Index = 0; Index < OutputCount; ++Index) {
    const std::size_t KeyOffset = static_cast<std::size_t>(Index) * KeySize;
    const std::size_t ValueOffset = static_cast<std::size_t>(Index) * ValueSize;
    if (GuestKeys > std::numeric_limits<std::uint64_t>::max() - KeyOffset ||
        !CopyToGuest(GuestKeys + KeyOffset, static_cast<const std::byte*>(KeyStorage.Get()) + KeyOffset, KeySize) ||
        GuestValues > std::numeric_limits<std::uint64_t>::max() - ValueOffset ||
        !CopyToGuest(GuestValues + ValueOffset, static_cast<const std::byte*>(ValueStorage.Get()) + ValueOffset, ValueSize)) {
      return -EFAULT;
    }
  }

  const std::uint64_t GuestOutputCursor = OriginalAttribute.batch.out_batch;
  auto CopyCursor = [&]() noexcept {
    return CopyToGuest(GuestOutputCursor, &OutputCursor, CursorSize);
  };
  const bool IsHashMap = IsHashMapType(Info.type);
  const bool HasFinalCount = Result >= 0 || Result == -ENOENT || OutputCount != 0 || CursorWritten;
  if (IsHashMap) {
    // hashtab.c publishes the opaque bucket cursor before the final count.
    if (CursorWritten && !CopyCursor()) {
      return -EFAULT;
    }
    if (HasFinalCount && !CopyToGuest(GuestCountAddress, &OutputCount, sizeof(OutputCount))) {
      return -EFAULT;
    }
  } else {
    // arraymap.c's generic implementation writes count before out_batch.
    if (HasFinalCount && !CopyToGuest(GuestCountAddress, &OutputCount, sizeof(OutputCount))) {
      return -EFAULT;
    }
    if (CursorWritten && !CopyCursor()) {
      return -EFAULT;
    }
  }
  return Result;
}

long HandleUpdateBatchCommand(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                              CapturedAttribute& Captured, std::uint32_t GuestWordBits) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::int32_t GuestFD = std::bit_cast<std::int32_t>(OriginalAttribute.batch.map_fd);
  const int DuplicatedFD = static_cast<int>(DuplicateGuestFD(GuestFD));
  if (DuplicatedFD < 0) {
    return DuplicatedFD;
  }
  ScopedFD MapFD {DuplicatedFD};

  struct bpf_map_info Info {};
  const long InfoResult = QueryMapInfo(DuplicatedFD, Info);
  if (InfoResult < 0) {
    return InfoResult;
  }
  if (!IsSupportedMapType(Info.type)) {
    return -EOPNOTSUPP;
  }
  if (Info.key_size == 0 || Info.value_size == 0) {
    return -EINVAL;
  }
  if (IsArrayMapType(Info.type) && Info.key_size != sizeof(std::uint32_t)) {
    return -EINVAL;
  }

  const std::uint32_t RequestedCount = OriginalAttribute.batch.count;
  if (RequestedCount == 0) {
    // The kernel validates the map, write permission, and element flags before
    // returning for count zero, but does not touch either nested input array.
    Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
    Captured.Attribute->batch.in_batch = 0;
    Captured.Attribute->batch.out_batch = 0;
    Captured.Attribute->batch.keys = 0;
    Captured.Attribute->batch.values = 0;
    return RawBpf(BPF_MAP_UPDATE_BATCH, Captured.Storage.Get(), Captured.Size);
  }

  // For a nonzero request, validate the stable map and original flags before
  // writing the guest count or inspecting nested guest pointers. The generic
  // kernel update path returns for count zero immediately after this validation.
  Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
  Captured.Attribute->batch.count = 0;
  Captured.Attribute->batch.in_batch = 0;
  Captured.Attribute->batch.out_batch = 0;
  Captured.Attribute->batch.keys = 0;
  Captured.Attribute->batch.values = 0;
  const long ValidationResult = RawBpf(BPF_MAP_UPDATE_BATCH, Captured.Storage.Get(), Captured.Size);
  if (ValidationResult < 0) {
    return ValidationResult;
  }
  if (ValidationResult != 0) {
    return -EIO;
  }

  const std::uint64_t CountOffset = offsetof(union bpf_attr, batch.count);
  if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - CountOffset) {
    return -EFAULT;
  }
  const std::uint64_t GuestCountAddress = GuestAttributeAddress + CountOffset;
  auto CopyCountToGuest = [&](std::uint32_t Count) noexcept {
    return IsNumericallyValidGuestRange(GuestCountAddress, sizeof(Count), GuestWordBits) &&
      GuestCountAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      Wasm64CopyToUser(MutableGuestPointer(GuestCountAddress), &Count, sizeof(Count)) == 0;
  };

  // Linux publishes the initial zero before reading keys and values. Besides
  // matching error ordering, this preserves in-place aliases of batch.count.
  if (!CopyCountToGuest(0)) {
    return -EFAULT;
  }

  std::size_t KeySize {};
  std::size_t ValueSize {};
  if (!ToSize(Info.key_size, KeySize) || KeySize == 0 ||
      RequestedCount > std::numeric_limits<std::size_t>::max() / KeySize) {
    return -ENOMEM;
  }
  const long ValueSizeResult = GetMapValueStorageSize(Info, OriginalAttribute.batch.elem_flags, ValueSize);
  if (ValueSizeResult < 0) {
    return ValueSizeResult;
  }
  if (ValueSize == 0 || RequestedCount > std::numeric_limits<std::size_t>::max() / ValueSize) {
    return -ENOMEM;
  }
  const auto Count = static_cast<std::size_t>(RequestedCount);
  const std::size_t KeyStorageSize = Count * KeySize;
  const std::size_t ValueStorageSize = Count * ValueSize;

  OwnedBuffer KeyStorage;
  OwnedBuffer ValueStorage;
  if (!KeyStorage.AllocateUninitialized(KeyStorageSize) || !ValueStorage.AllocateUninitialized(ValueStorageSize)) {
    return -ENOMEM;
  }

  const std::uint64_t GuestKeys = OriginalAttribute.batch.keys;
  const std::uint64_t GuestValues = OriginalAttribute.batch.values;
  auto CaptureElement = [&](std::uint64_t GuestBase, std::size_t Offset, void* Destination,
                            std::size_t Size) noexcept {
    if (GuestBase > std::numeric_limits<std::uint64_t>::max() - Offset) {
      return false;
    }
    const std::uint64_t GuestAddress = GuestBase + Offset;
    return IsNumericallyValidGuestRange(GuestAddress, Size, GuestWordBits) &&
      GuestAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      WafexValidateGuestRange(Frame, GuestAddress, Size, PROT_READ) == 0 &&
      Wasm64CopyFromUser(Destination, GuestPointer(GuestAddress), Size) == 0;
  };

  // Keep the input capture order aligned with generic_map_update_batch: each
  // key is read before its value, and only a fully captured pair belongs to
  // the prefix that may be committed if a later guest read faults.
  std::uint32_t CapturedCount = 0;
  bool InputFault = false;
  for (; CapturedCount < RequestedCount; ++CapturedCount) {
    const std::size_t KeyOffset = static_cast<std::size_t>(CapturedCount) * KeySize;
    const std::size_t ValueOffset = static_cast<std::size_t>(CapturedCount) * ValueSize;
    if (!CaptureElement(GuestKeys, KeyOffset, static_cast<std::byte*>(KeyStorage.Get()) + KeyOffset, KeySize) ||
        !CaptureElement(GuestValues, ValueOffset, static_cast<std::byte*>(ValueStorage.Get()) + ValueOffset,
                        ValueSize)) {
      InputFault = true;
      break;
    }
  }

  if (CapturedCount == 0 && InputFault) {
    // The guest count is already zero. No positive host call is needed to
    // represent a fault before the first complete input pair.
    return -EFAULT;
  }

  // Submit the fully owned request, or the complete input prefix preceding a
  // guest-copy fault. A prefix remains one real UPDATE_BATCH operation; it is
  // not decomposed into element updates.
  Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
  Captured.Attribute->batch.count = CapturedCount;
  Captured.Attribute->batch.in_batch = 0;
  Captured.Attribute->batch.out_batch = 0;
  Captured.Attribute->batch.keys = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(KeyStorage.Get()));
  Captured.Attribute->batch.values = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(ValueStorage.Get()));
  const long Result = RawBpf(BPF_MAP_UPDATE_BATCH, Captured.Storage.Get(), Captured.Size);
  const std::uint32_t OutputCount = Captured.Attribute->batch.count;
  if (!CopyCountToGuest(OutputCount)) {
    return -EFAULT;
  }
  if (Result < 0) {
    return Result;
  }
  if (InputFault) {
    return -EFAULT;
  }
  return Result;
}

long HandleDeleteBatchCommand(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAttributeAddress,
                              CapturedAttribute& Captured, std::uint32_t GuestWordBits) noexcept {
  union bpf_attr OriginalAttribute {};
  std::memcpy(&OriginalAttribute, Captured.Attribute, sizeof(OriginalAttribute));

  const std::int32_t GuestFD = std::bit_cast<std::int32_t>(OriginalAttribute.batch.map_fd);
  const int DuplicatedFD = static_cast<int>(DuplicateGuestFD(GuestFD));
  if (DuplicatedFD < 0) {
    return DuplicatedFD;
  }
  ScopedFD MapFD {DuplicatedFD};

  struct bpf_map_info Info {};
  const long InfoResult = QueryMapInfo(DuplicatedFD, Info);
  if (InfoResult < 0) {
    return InfoResult;
  }
  if (!IsSupportedMapType(Info.type)) {
    return -EOPNOTSUPP;
  }
  if (Info.key_size == 0) {
    return -EINVAL;
  }
  if (IsArrayMapType(Info.type) && Info.key_size != sizeof(std::uint32_t)) {
    return -EINVAL;
  }

  const std::uint32_t RequestedCount = OriginalAttribute.batch.count;
  if (RequestedCount == 0) {
    // Some maps, including ARRAY, do not implement map_delete_batch. Keep the
    // real operation callback in the path so it returns its kernel error.
    Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
    Captured.Attribute->batch.in_batch = 0;
    Captured.Attribute->batch.out_batch = 0;
    Captured.Attribute->batch.keys = 0;
    Captured.Attribute->batch.values = 0;
    return RawBpf(BPF_MAP_DELETE_BATCH, Captured.Storage.Get(), Captured.Size);
  }

  // Preserve the kernel's map/permission/flag checks before writing guest
  // batch.count or reading the nested key array. A zero-count delete is
  // non-consuming for maps that implement the batch callback.
  Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
  Captured.Attribute->batch.count = 0;
  Captured.Attribute->batch.in_batch = 0;
  Captured.Attribute->batch.out_batch = 0;
  Captured.Attribute->batch.keys = 0;
  Captured.Attribute->batch.values = 0;
  const long ValidationResult = RawBpf(BPF_MAP_DELETE_BATCH, Captured.Storage.Get(), Captured.Size);
  if (ValidationResult < 0) {
    return ValidationResult;
  }
  if (ValidationResult != 0) {
    return -EIO;
  }

  const std::uint64_t CountOffset = offsetof(union bpf_attr, batch.count);
  if (GuestAttributeAddress > std::numeric_limits<std::uint64_t>::max() - CountOffset) {
    return -EFAULT;
  }
  const std::uint64_t GuestCountAddress = GuestAttributeAddress + CountOffset;
  auto CopyCountToGuest = [&](std::uint32_t Count) noexcept {
    return IsNumericallyValidGuestRange(GuestCountAddress, sizeof(Count), GuestWordBits) &&
      GuestCountAddress <= std::numeric_limits<std::uintptr_t>::max() &&
      Wasm64CopyToUser(MutableGuestPointer(GuestCountAddress), &Count, sizeof(Count)) == 0;
  };

  // The kernel clears the count before copying any key. This also preserves
  // a key-array pointer that aliases batch.count.
  if (!CopyCountToGuest(0)) {
    return -EFAULT;
  }

  std::size_t KeySize {};
  if (!ToSize(Info.key_size, KeySize) || KeySize == 0 ||
      RequestedCount > std::numeric_limits<std::size_t>::max() / KeySize) {
    return -ENOMEM;
  }
  const std::size_t KeyStorageSize = static_cast<std::size_t>(RequestedCount) * KeySize;
  OwnedBuffer KeyStorage;
  if (!KeyStorage.AllocateUninitialized(KeyStorageSize)) {
    return -ENOMEM;
  }

  const std::uint64_t GuestKeys = OriginalAttribute.batch.keys;
  std::uint32_t CapturedCount = 0;
  bool InputFault = false;
  for (; CapturedCount < RequestedCount; ++CapturedCount) {
    const std::size_t KeyOffset = static_cast<std::size_t>(CapturedCount) * KeySize;
    if (GuestKeys > std::numeric_limits<std::uint64_t>::max() - KeyOffset) {
      InputFault = true;
      break;
    }
    const std::uint64_t GuestKey = GuestKeys + KeyOffset;
    if (!IsNumericallyValidGuestRange(GuestKey, KeySize, GuestWordBits) ||
        GuestKey > std::numeric_limits<std::uintptr_t>::max() ||
        WafexValidateGuestRange(Frame, GuestKey, KeySize, PROT_READ) != 0 ||
        Wasm64CopyFromUser(static_cast<std::byte*>(KeyStorage.Get()) + KeyOffset, GuestPointer(GuestKey),
                            KeySize) != 0) {
      InputFault = true;
      break;
    }
  }

  if (CapturedCount == 0 && InputFault) {
    return -EFAULT;
  }

  // Submit the full owned array or its complete captured prefix with one real
  // batch delete. Per-element DELETE_ELEM calls would change batch semantics.
  Captured.Attribute->batch.map_fd = static_cast<std::uint32_t>(DuplicatedFD);
  Captured.Attribute->batch.count = CapturedCount;
  Captured.Attribute->batch.in_batch = 0;
  Captured.Attribute->batch.out_batch = 0;
  Captured.Attribute->batch.keys = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(KeyStorage.Get()));
  Captured.Attribute->batch.values = 0;
  const long Result = RawBpf(BPF_MAP_DELETE_BATCH, Captured.Storage.Get(), Captured.Size);
  const std::uint32_t OutputCount = Captured.Attribute->batch.count;
  if (!CopyCountToGuest(OutputCount)) {
    return -EFAULT;
  }
  if (Result < 0) {
    return Result;
  }
  if (InputFault) {
    return -EFAULT;
  }
  return Result;
}

std::uint64_t GuestBpf(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t GuestAttr,
                      std::uint32_t AttrSize, std::uint32_t GuestWordBits) noexcept {
  switch (Command) {
  case BPF_MAP_CREATE:
  case BPF_MAP_LOOKUP_ELEM:
  case BPF_MAP_UPDATE_ELEM:
  case BPF_MAP_DELETE_ELEM:
  case BPF_MAP_GET_NEXT_KEY:
  case BPF_MAP_LOOKUP_AND_DELETE_ELEM:
  case BPF_MAP_LOOKUP_BATCH:
  case BPF_MAP_LOOKUP_AND_DELETE_BATCH:
  case BPF_MAP_UPDATE_BATCH:
  case BPF_MAP_DELETE_BATCH:
  case BPF_MAP_FREEZE:
  case BPF_OBJ_PIN:
  case BPF_OBJ_GET:
  case BPF_OBJ_GET_INFO_BY_FD:
  case BPF_PROG_GET_NEXT_ID:
  case BPF_MAP_GET_NEXT_ID:
  case BPF_BTF_GET_NEXT_ID:
  case BPF_PROG_GET_FD_BY_ID:
  case BPF_MAP_GET_FD_BY_ID:
  case BPF_BTF_LOAD:
  case BPF_BTF_GET_FD_BY_ID:
  case BPF_PROG_LOAD:
  case BPF_PROG_TEST_RUN:
  case BPF_PROG_BIND_MAP:
    break;
  default:
    // Keep all commands outside this explicitly implemented subset on the
    // existing no-permission path.
    return EncodeResult(-EPERM);
  }

  CapturedAttribute Captured;
  const long CaptureResult = CaptureAttribute(Frame, Command, GuestAttr, AttrSize, GuestWordBits, Captured);
  if (CaptureResult < 0) {
    return EncodeResult(CaptureResult);
  }

  if (IsMapCreateCommand(Command)) {
    const std::uint32_t Type = Captured.Attribute->map_type;
    if (Type == 0) {
      // Preserve the kernel's ordinary invalid-type error.
      return EncodeResult(RawBpf(Command, Captured.Storage.Get(), AttrSize));
    }
    if (!IsSupportedMapCreateType(Type)) {
      return EncodeResult(-EOPNOTSUPP);
    }
    return EncodeResult(RawBpf(Command, Captured.Storage.Get(), AttrSize));
  }

  if (Command == BPF_PROG_LOAD) {
    return EncodeResult(HandleProgramLoad(Frame, GuestAttr, Captured, GuestWordBits));
  }

  if (Command == BPF_PROG_BIND_MAP) {
    // This fixed-width command contains only scalar descriptors and flags.
    // Preserve the captured-size and tail validation performed above, then let
    // the kernel validate descriptor types and retain the map reference.
    return EncodeResult(RawBpf(Command, Captured.Storage.Get(), Captured.Size));
  }

  if (Command == BPF_BTF_LOAD) {
    return EncodeResult(HandleBTFLoad(Frame, GuestAttr, Captured, GuestWordBits));
  }

  if (Command == BPF_PROG_TEST_RUN) {
    return EncodeResult(HandleProgramTestRun(Frame, GuestAttr, Captured, GuestWordBits));
  }

  if (Command == BPF_MAP_FREEZE) {
    return EncodeResult(HandleMapFreeze(Captured));
  }

  if (Command == BPF_OBJ_PIN || Command == BPF_OBJ_GET) {
    return EncodeResult(HandleObjectPathCommand(Frame, Command, Captured));
  }

  if (Command == BPF_MAP_LOOKUP_BATCH || Command == BPF_MAP_LOOKUP_AND_DELETE_BATCH) {
    return EncodeResult(HandleLookupBatchCommand(Frame, GuestAttr, Captured, GuestWordBits, Command));
  }

  if (Command == BPF_MAP_UPDATE_BATCH) {
    return EncodeResult(HandleUpdateBatchCommand(Frame, GuestAttr, Captured, GuestWordBits));
  }

  if (Command == BPF_MAP_DELETE_BATCH) {
    return EncodeResult(HandleDeleteBatchCommand(Frame, GuestAttr, Captured, GuestWordBits));
  }

  if (Command == BPF_OBJ_GET_INFO_BY_FD) {
    return EncodeResult(HandleObjectGetInfo(Frame, GuestAttr, Captured, GuestWordBits));
  }

  if (IsGetNextIDCommand(Command) || IsGetFDByIDCommand(Command)) {
    return EncodeResult(HandleIDCommand(GuestAttr, Command, Captured, GuestWordBits));
  }

  return EncodeResult(HandleElementCommand(Frame, Command, Captured, GuestWordBits));
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestBpf64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t GuestAttr,
                  std::uint32_t AttrSize) {
  if (Frame == nullptr) {
    return EncodeResult(-EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  return GuestBpf(Frame, Command, GuestAttr, AttrSize, GuestWordBits64);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestBpf32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint32_t GuestAttr,
                  std::uint32_t AttrSize) {
  if (Frame == nullptr) {
    return EncodeResult(-EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
  return GuestBpf(Frame, Command, GuestAttr, AttrSize, GuestWordBits32);
}
