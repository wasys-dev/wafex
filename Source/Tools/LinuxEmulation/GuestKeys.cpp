// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestKeys.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <linux/keyctl.h>
#include <sys/uio.h>
#include <sys/syscall.h>

#ifndef SYS_add_key
#error "Wasm guest-key support requires SYS_add_key"
#endif
#ifndef SYS_request_key
#error "Wasm guest-key support requires SYS_request_key"
#endif
#ifndef SYS_keyctl
#error "Wasm guest-key support requires SYS_keyctl"
#endif

namespace {
constexpr std::size_t KeyTypeNameSize = 32;
constexpr std::size_t KeyDescriptionMax = 4096;
constexpr std::size_t KeyCalloutMax = 4096;
constexpr std::size_t GuestPageSize = 4096;
constexpr std::uint64_t AddKeyPayloadMax = 1024 * 1024 - 1;
constexpr std::size_t UpdatePayloadMax = GuestPageSize;
constexpr std::uint64_t DhUserKeyPayloadMax = 32767;
constexpr std::uint64_t KeyctlKDFMaxOutputLength = 1024;
constexpr std::size_t KeyctlKDFMaxOtherInfoLength = 64;
constexpr std::size_t CryptoMaxAlgorithmName = 128;
constexpr std::uint64_t LinuxMaxIOVec = 1024;
constexpr std::uint64_t LinuxMaxRWCount = static_cast<std::uint64_t>(INT_MAX) & ~(GuestPageSize - 1);
constexpr std::uintptr_t InvalidHostPointerValue = std::numeric_limits<std::uintptr_t>::max();
constexpr std::uint32_t GuestWordBits64 = 64;
constexpr std::uint32_t GuestWordBits32 = 32;
constexpr std::uint64_t GuestAddressLimit32 = std::uint64_t {1} << 32;

static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::uintptr_t) == sizeof(std::uint64_t));
static_assert(sizeof(struct iovec) == 16);
static_assert(offsetof(struct iovec, iov_base) == 0);
static_assert(offsetof(struct iovec, iov_len) == 8);
static_assert(IOV_MAX == LinuxMaxIOVec);

struct GuestIOVectorEntry {
  std::uint64_t Base;
  std::uint64_t Length;
};
struct GuestIOVectorEntry32 {
  std::uint32_t Base;
  std::uint32_t Length;
};
struct GuestDHParams {
  std::int32_t PrivateKey;
  std::int32_t Prime;
  std::int32_t Base;
};
struct GuestKeyctlKDFParams64 {
  std::uint64_t HashName;
  std::uint64_t OtherInfo;
  std::uint32_t OtherInfoLength;
  std::uint32_t Spare[8];
  std::uint32_t TailPadding;
};
struct GuestKeyctlKDFParams32 {
  std::uint32_t HashName;
  std::uint32_t OtherInfo;
  std::uint32_t OtherInfoLength;
  std::uint32_t Spare[8];
};
static_assert(sizeof(GuestIOVectorEntry) == sizeof(struct iovec));
static_assert(sizeof(GuestIOVectorEntry32) == 8);
static_assert(sizeof(GuestDHParams) == 12);
static_assert(offsetof(GuestDHParams, PrivateKey) == 0);
static_assert(offsetof(GuestDHParams, Prime) == 4);
static_assert(offsetof(GuestDHParams, Base) == 8);
static_assert(sizeof(GuestKeyctlKDFParams64) == 56);
static_assert(offsetof(GuestKeyctlKDFParams64, HashName) == 0);
static_assert(offsetof(GuestKeyctlKDFParams64, OtherInfo) == 8);
static_assert(offsetof(GuestKeyctlKDFParams64, OtherInfoLength) == 16);
static_assert(offsetof(GuestKeyctlKDFParams64, Spare) == 20);
static_assert(offsetof(GuestKeyctlKDFParams64, TailPadding) == 52);
static_assert(sizeof(GuestKeyctlKDFParams32) == 44);
static_assert(offsetof(GuestKeyctlKDFParams32, HashName) == 0);
static_assert(offsetof(GuestKeyctlKDFParams32, OtherInfo) == 4);
static_assert(offsetof(GuestKeyctlKDFParams32, OtherInfoLength) == 8);
static_assert(offsetof(GuestKeyctlKDFParams32, Spare) == 12);
static_assert(sizeof(struct keyctl_kdf_params) == 56);
static_assert(offsetof(struct keyctl_kdf_params, hashname) == 0);
static_assert(offsetof(struct keyctl_kdf_params, otherinfo) == 8);
static_assert(offsetof(struct keyctl_kdf_params, otherinfolen) == 16);
static_assert(offsetof(struct keyctl_kdf_params, __spare) == 20);
static_assert(sizeof(struct keyctl_pkey_query) == 56);
static_assert(offsetof(struct keyctl_pkey_query, supported_ops) == 0);
static_assert(offsetof(struct keyctl_pkey_query, key_size) == 4);
static_assert(offsetof(struct keyctl_pkey_query, max_data_size) == 8);
static_assert(offsetof(struct keyctl_pkey_query, max_sig_size) == 10);
static_assert(offsetof(struct keyctl_pkey_query, max_enc_size) == 12);
static_assert(offsetof(struct keyctl_pkey_query, max_dec_size) == 14);
static_assert(offsetof(struct keyctl_pkey_query, __spare) == 16);
static_assert(sizeof(struct keyctl_pkey_params) == 40);
static_assert(offsetof(struct keyctl_pkey_params, key_id) == 0);
static_assert(offsetof(struct keyctl_pkey_params, in_len) == 4);
static_assert(offsetof(struct keyctl_pkey_params, in2_len) == 8);
static_assert(offsetof(struct keyctl_pkey_params, __spare) == 12);

enum class StringStatus : std::uint8_t {
  Null,
  Complete,
  Fault,
  TooLong,
};

struct CapturedString {
  const char* HostPointer {};
  StringStatus Status {StringStatus::Fault};
};

bool IsNumericallyValidGuestRange(std::uint64_t Base, std::uint64_t Length, std::uint32_t GuestWordBits) noexcept {
  if (GuestWordBits == GuestWordBits32) {
    return Base < GuestAddressLimit32 && Length <= GuestAddressLimit32 - Base;
  }

  constexpr std::uint64_t TaskMaximum = FEX::HLE::SyscallHandler::TASK_MAX_64BIT;
  return Base <= TaskMaximum && Length <= TaskMaximum - Base;
}

template<std::size_t Size>
CapturedString CaptureGuestString(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, std::array<char, Size>& Storage,
                                  std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  if (GuestAddress == 0) {
    return {nullptr, StringStatus::Null};
  }
  if (GuestAddress > std::numeric_limits<std::uintptr_t>::max()) {
    return {reinterpret_cast<const char*>(InvalidHostPointerValue), StringStatus::Fault};
  }

  for (std::size_t Index = 0; Index < Size; ++Index) {
    if (Index > std::numeric_limits<std::uint64_t>::max() - GuestAddress) {
      return {reinterpret_cast<const char*>(InvalidHostPointerValue), StringStatus::Fault};
    }
    const auto CurrentAddress = GuestAddress + Index;
    if (!IsNumericallyValidGuestRange(GuestAddress, Index + 1, GuestWordBits)) {
      return {reinterpret_cast<const char*>(InvalidHostPointerValue), StringStatus::Fault};
    }
    const auto* GuestPointer = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(CurrentAddress));
    if (Wasm64CopyFromUser(&Storage[Index], GuestPointer, sizeof(Storage[Index])) != 0) {
      return {reinterpret_cast<const char*>(InvalidHostPointerValue), StringStatus::Fault};
    }
    if (Storage[Index] == '\0') {
      return {Storage.data(), StringStatus::Complete};
    }
  }

  // Pass a complete, unterminated max-length buffer to the kernel so it
  // returns the pinned syscall's real too-long error at the right point.
  return {Storage.data(), StringStatus::TooLong};
}

long Word(std::uint64_t Value) noexcept {
  return std::bit_cast<long>(Value);
}

long PointerWord(const void* Pointer) noexcept {
  return Word(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Pointer)));
}

const void* InvalidHostPointer() noexcept {
  return reinterpret_cast<const void*>(InvalidHostPointerValue);
}

long FinishSyscall(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno != 0 ? errno : EIO;
    return -static_cast<long>(Error);
  }
  return Result;
}

long RawAddKey(const void* Type, const void* Description, const void* Payload, std::uint64_t PayloadLength, std::int32_t KeyringID) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_add_key, PointerWord(Type), PointerWord(Description), PointerWord(Payload),
                                           Word(PayloadLength), KeyringID);
  return FinishSyscall(Result);
}

long RawRequestKey(const void* Type, const void* Description, const void* CalloutInfo, std::int32_t DestinationKeyringID) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_request_key, PointerWord(Type), PointerWord(Description), PointerWord(CalloutInfo),
                                           DestinationKeyringID);
  return FinishSyscall(Result);
}

long RawKeyctl(std::int32_t Command, long Arg2, long Arg3, long Arg4, long Arg5) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_keyctl, Command, Arg2, Arg3, Arg4, Arg5);
  return FinishSyscall(Result);
}

std::uint64_t EncodeResult(long Result) noexcept {
  return static_cast<std::uint64_t>(static_cast<std::int64_t>(Result));
}

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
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
    if (UsingHeap) {
      std::free(Data);
      Data = nullptr;
      UsingHeap = false;
    }
    if (Size <= sizeof(StackStorage)) {
      Data = StackStorage;
      Capacity = Size;
      return true;
    }
    Data = std::malloc(Size);
    UsingHeap = Data != nullptr;
    Capacity = Size;
    return Data != nullptr;
  }

  void* Get() const noexcept {
    return Data;
  }

  std::size_t GetCapacity() const noexcept {
    return Capacity;
  }

private:
  static constexpr std::size_t kStackBytes = 512;
  alignas(8) std::byte StackStorage[kStackBytes];
  void* Data {};
  std::size_t Capacity {};
  bool UsingHeap {false};
};

std::uint64_t AddKeyPayload(FEXCore::Core::CpuStateFrame* Frame, const void* Type, const void* Description, std::uint64_t GuestPayload,
                            std::uint64_t PayloadLength, std::int32_t KeyringID, std::uint32_t GuestWordBits) noexcept {
  if (PayloadLength > AddKeyPayloadMax) {
    // The kernel rejects this length before looking at any user pointer.
    return EncodeResult(RawAddKey(InvalidHostPointer(), InvalidHostPointer(), InvalidHostPointer(), PayloadLength, KeyringID));
  }
  if (PayloadLength == 0) {
    return EncodeResult(RawAddKey(Type, Description, nullptr, 0, KeyringID));
  }
  if (PayloadLength > std::numeric_limits<std::size_t>::max()) {
    return ErrorResult(ENOMEM);
  }

  OwnedBuffer Payload;
  if (!Payload.Allocate(static_cast<std::size_t>(PayloadLength))) {
    // Do not issue a mutating syscall after a failed userspace allocation.
    return ErrorResult(ENOMEM);
  }

  const void* PayloadPointer = Payload.Get();
  if (!IsNumericallyValidGuestRange(GuestPayload, PayloadLength, GuestWordBits) || GuestPayload > std::numeric_limits<std::uintptr_t>::max() ||
      Wasm64CopyFromUser(Payload.Get(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestPayload)),
                          static_cast<std::size_t>(PayloadLength)) != 0) {
    PayloadPointer = InvalidHostPointer();
  }
  return EncodeResult(RawAddKey(Type, Description, PayloadPointer, PayloadLength, KeyringID));
}

std::uint64_t AddKey(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestType, std::uint64_t GuestDescription, std::uint64_t GuestPayload,
                     std::uint64_t PayloadLength, std::int32_t KeyringID, std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  if (PayloadLength > AddKeyPayloadMax) {
    return EncodeResult(RawAddKey(InvalidHostPointer(), InvalidHostPointer(), InvalidHostPointer(), PayloadLength, KeyringID));
  }

  std::array<char, KeyTypeNameSize> TypeStorage {};
  const CapturedString Type = CaptureGuestString(Frame, GuestType, TypeStorage, GuestWordBits);
  if (Type.Status != StringStatus::Complete || TypeStorage[0] == '\0' || TypeStorage[0] == '.') {
    return EncodeResult(RawAddKey(Type.HostPointer, InvalidHostPointer(), InvalidHostPointer(), PayloadLength, KeyringID));
  }

  std::array<char, KeyDescriptionMax> DescriptionStorage {};
  const CapturedString Description = CaptureGuestString(Frame, GuestDescription, DescriptionStorage, GuestWordBits);
  if (Description.Status == StringStatus::Fault || Description.Status == StringStatus::TooLong) {
    return EncodeResult(RawAddKey(Type.HostPointer, Description.HostPointer, InvalidHostPointer(), PayloadLength, KeyringID));
  }

  if (Description.Status == StringStatus::Complete && DescriptionStorage[0] == '.' && std::strncmp(TypeStorage.data(), "keyring", 7) == 0) {
    return EncodeResult(RawAddKey(Type.HostPointer, Description.HostPointer, InvalidHostPointer(), PayloadLength, KeyringID));
  }

  return AddKeyPayload(Frame, Type.HostPointer, Description.HostPointer, GuestPayload, PayloadLength, KeyringID, GuestWordBits);
}

std::uint64_t RequestKey(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestType, std::uint64_t GuestDescription,
                         std::uint64_t GuestCallout, std::int32_t DestinationKeyringID, std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  std::array<char, KeyTypeNameSize> TypeStorage {};
  const CapturedString Type = CaptureGuestString(Frame, GuestType, TypeStorage, GuestWordBits);
  if (Type.Status != StringStatus::Complete || TypeStorage[0] == '.') {
    return EncodeResult(RawRequestKey(Type.HostPointer, InvalidHostPointer(), InvalidHostPointer(), DestinationKeyringID));
  }

  std::array<char, KeyDescriptionMax> DescriptionStorage {};
  const CapturedString Description = CaptureGuestString(Frame, GuestDescription, DescriptionStorage, GuestWordBits);
  if (Description.Status == StringStatus::Fault || Description.Status == StringStatus::TooLong || Description.Status == StringStatus::Null) {
    return EncodeResult(RawRequestKey(Type.HostPointer, Description.HostPointer, InvalidHostPointer(), DestinationKeyringID));
  }

  std::array<char, KeyCalloutMax> CalloutStorage {};
  const CapturedString Callout = CaptureGuestString(Frame, GuestCallout, CalloutStorage, GuestWordBits);
  if (Callout.Status == StringStatus::Fault || Callout.Status == StringStatus::TooLong) {
    return EncodeResult(RawRequestKey(Type.HostPointer, Description.HostPointer, Callout.HostPointer, DestinationKeyringID));
  }

  return EncodeResult(RawRequestKey(Type.HostPointer, Description.HostPointer, Callout.HostPointer, DestinationKeyringID));
}

std::uint64_t UpdateKey(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t KeyID, std::uint64_t GuestPayload,
                        std::uint64_t PayloadLength, std::uint64_t Arg5, std::uint32_t GuestWordBits) noexcept {
  if (PayloadLength > UpdatePayloadMax) {
    return EncodeResult(RawKeyctl(Command, Word(KeyID), PointerWord(InvalidHostPointer()), Word(PayloadLength), Word(Arg5)));
  }
  if (PayloadLength == 0) {
    return EncodeResult(RawKeyctl(Command, Word(KeyID), 0, 0, Word(Arg5)));
  }
  if (PayloadLength > std::numeric_limits<std::size_t>::max()) {
    return ErrorResult(ENOMEM);
  }

  OwnedBuffer Payload;
  if (!Payload.Allocate(static_cast<std::size_t>(PayloadLength))) {
    return ErrorResult(ENOMEM);
  }

  long PayloadWord = PointerWord(Payload.Get());
  if (!IsNumericallyValidGuestRange(GuestPayload, PayloadLength, GuestWordBits) || GuestPayload > std::numeric_limits<std::uintptr_t>::max() ||
      Wasm64CopyFromUser(Payload.Get(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestPayload)),
                          static_cast<std::size_t>(PayloadLength)) != 0) {
    PayloadWord = PointerWord(InvalidHostPointer());
  }
  return EncodeResult(RawKeyctl(Command, Word(KeyID), PayloadWord, Word(PayloadLength), Word(Arg5)));
}

std::uint64_t InstantiateKey(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t KeyID, std::uint64_t GuestPayload,
                             std::uint64_t PayloadLength, std::uint64_t RingID, std::uint32_t GuestWordBits) noexcept {
  // keyctl_instantiate_key() skips import_ubuf when either argument is zero.
  if (GuestPayload == 0 || PayloadLength == 0) {
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE, Word(KeyID), 0, Word(PayloadLength), Word(RingID)));
  }

  const std::uint64_t ImportedLength = std::min(PayloadLength, LinuxMaxRWCount);
  if (!IsNumericallyValidGuestRange(GuestPayload, ImportedLength, GuestWordBits)) {
    // import_ubuf checks access_ok before key lookup and before the 1 MiB
    // key payload limit. Preserve that order for numerically invalid pointers.
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE, Word(KeyID), PointerWord(InvalidHostPointer()), Word(PayloadLength), Word(RingID)));
  }

  if (PayloadLength > AddKeyPayloadMax) {
    // import_ubuf clamps to MAX_RW_COUNT; keyctl then rejects the resulting
    // payload length before checking authorization or reading these bytes.
    static const std::byte UnreadPayload {};
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE, Word(KeyID), PointerWord(&UnreadPayload), Word(PayloadLength), Word(RingID)));
  }

  if (ImportedLength > std::numeric_limits<std::size_t>::max()) {
    return ErrorResult(ENOMEM);
  }

  OwnedBuffer Payload;
  if (!Payload.Allocate(static_cast<std::size_t>(ImportedLength))) {
    return ErrorResult(ENOMEM);
  }

  std::uint64_t HostPayload = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Payload.Get()));
  if (Wasm64CopyFromUser(Payload.Get(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestPayload)),
                          static_cast<std::size_t>(ImportedLength)) != 0) {
    // A page/mapping fault is later than key lookup in keyctl_instantiate_key_common.
    // Wasm user_prefix guarantees that a nonzero copy from address zero faults
    // after authorization, while the architecture's access_ok accepts the
    // numeric range. The plain and IOV commands share the same instantiate
    // implementation; use a private one-entry descriptor only on this fault
    // path so the original non-NULL/positive-length import is not skipped.
    const GuestIOVectorEntry FaultingPayload {0, ImportedLength};
    (void)Frame;
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE_IOV, Word(KeyID), PointerWord(&FaultingPayload), 1, Word(RingID)));
  }
  (void)Frame;
  return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE, Word(KeyID), Word(HostPayload), Word(PayloadLength), Word(RingID)));
}

std::uint64_t InstantiateKeyIOV(std::uint64_t KeyID, std::uint64_t GuestIOV, std::uint64_t GuestCount, std::uint64_t RingID,
                                std::uint32_t GuestWordBits) noexcept {
  const std::uint32_t Count = static_cast<std::uint32_t>(GuestCount);
  if (GuestIOV == 0 || Count == 0) {
    // A null iovec pointer forces ioc=0 in the pinned kernel, irrespective of
    // the supplied count. A non-null pointer with count zero is also empty.
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE_IOV, Word(KeyID), 0, Word(Count), Word(RingID)));
  }

  if (Count > LinuxMaxIOVec) {
    // import_iovec checks UIO_MAXIOV before copying the user descriptor array.
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE_IOV, Word(KeyID), PointerWord(InvalidHostPointer()), Word(Count), Word(RingID)));
  }

  constexpr std::size_t EntrySize64 = sizeof(GuestIOVectorEntry);
  constexpr std::size_t EntrySize32 = sizeof(GuestIOVectorEntry32);
  const std::size_t EntrySize = GuestWordBits == GuestWordBits32 ? EntrySize32 : EntrySize64;
  const std::uint64_t DescriptorBytes = static_cast<std::uint64_t>(Count) * EntrySize;
  if (!IsNumericallyValidGuestRange(GuestIOV, DescriptorBytes, GuestWordBits)) {
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE_IOV, Word(KeyID), PointerWord(InvalidHostPointer()), Word(Count), Word(RingID)));
  }

  std::array<GuestIOVectorEntry, LinuxMaxIOVec> Entries {};
  std::array<std::byte, LinuxMaxIOVec * EntrySize64> GuestDescriptors {};
  std::array<std::uint64_t, LinuxMaxIOVec> GuestBases {};
  if (Wasm64CopyFromUser(GuestDescriptors.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestIOV)),
                          static_cast<std::size_t>(DescriptorBytes)) != 0) {
    // Descriptor copying is part of import_iovec, before key authorization.
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE_IOV, Word(KeyID), PointerWord(InvalidHostPointer()), Word(Count), Word(RingID)));
  }

  for (std::uint32_t Index = 0; Index < Count; ++Index) {
    const std::byte* Descriptor = GuestDescriptors.data() + static_cast<std::size_t>(Index) * EntrySize;
    if (GuestWordBits == GuestWordBits32) {
      GuestIOVectorEntry32 CompatEntry {};
      std::memcpy(&CompatEntry, Descriptor, sizeof(CompatEntry));
      Entries[Index] = {CompatEntry.Base, CompatEntry.Length};
    } else {
      std::memcpy(&Entries[Index], Descriptor, sizeof(Entries[Index]));
    }
  }

  std::uint64_t TotalLength {};
  bool HasBadNumericRange = false;
  for (std::uint32_t Index = 0; Index < Count; ++Index) {
    GuestBases[Index] = Entries[Index].Base;
    const std::uint64_t GuestLength = Entries[Index].Length;
    std::uint64_t ImportedLength {};
    Entries[Index].Base = 0;

    const std::int64_t SignedLength = GuestWordBits == GuestWordBits32 ? std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(GuestLength)) :
                                                                         std::bit_cast<std::int64_t>(GuestLength);
    if (Count == 1) {
      // import_iovec's single-entry fast path uses import_ubuf, which clamps
      // the length before checking access_ok. However, copy_iovec_from_user
      // rejects a negative ssize_t before entering that fast path.
      if (SignedLength < 0) {
        HasBadNumericRange = true;
        Entries[Index].Base = 0;
        // Native import_iovec sees the compat_ssize_t negative value as an
        // equivalent negative ssize_t and returns EINVAL before key lookup.
        ImportedLength = std::numeric_limits<std::uint64_t>::max();
      } else {
        ImportedLength = std::min(GuestLength, LinuxMaxRWCount);
        if (!IsNumericallyValidGuestRange(GuestBases[Index], ImportedLength, GuestWordBits)) {
          HasBadNumericRange = true;
          Entries[Index].Base = InvalidHostPointerValue;
        }
      }
    } else {
      // The multi-entry import path interprets iov_len as ssize_t and calls
      // access_ok before clamping each entry to the remaining MAX_RW_COUNT.
      if (SignedLength < 0 || !IsNumericallyValidGuestRange(GuestBases[Index], GuestLength, GuestWordBits)) {
        HasBadNumericRange = true;
        Entries[Index].Base = InvalidHostPointerValue;
      }
      const std::uint64_t Remaining = LinuxMaxRWCount - TotalLength;
      ImportedLength = SignedLength < 0 ? std::numeric_limits<std::uint64_t>::max() : std::min(GuestLength, Remaining);
    }

    if (Count == 1) {
      TotalLength = ImportedLength;
    } else if (ImportedLength <= LinuxMaxRWCount - TotalLength) {
      TotalLength += ImportedLength;
    }
    Entries[Index].Length = ImportedLength;
  }

  if (HasBadNumericRange) {
    // The kernel will inspect the copied descriptors in order and return the
    // same import-stage EFAULT before looking up the request-key authority.
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE_IOV, Word(KeyID), PointerWord(Entries.data()), Word(Count), Word(RingID)));
  }

  if (TotalLength > AddKeyPayloadMax) {
    // The common keyctl path returns EINVAL for this aggregate before key
    // lookup or payload copying. Null bases are numerically valid to
    // access_ok; no payload bytes are read on this path.
    for (std::uint32_t Index = 0; Index < Count; ++Index) {
      Entries[Index].Base = 0;
    }
    return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE_IOV, Word(KeyID), PointerWord(Entries.data()), Word(Count), Word(RingID)));
  }

  if (TotalLength > std::numeric_limits<std::size_t>::max()) {
    return ErrorResult(ENOMEM);
  }

  OwnedBuffer Payload;
  if (TotalLength != 0 && !Payload.Allocate(static_cast<std::size_t>(TotalLength))) {
    return ErrorResult(ENOMEM);
  }

  auto* PayloadBytes = static_cast<std::byte*>(Payload.Get());
  std::uint64_t PayloadOffset {};
  bool PayloadFaulted = false;
  for (std::uint32_t Index = 0; Index < Count; ++Index) {
    const std::uint64_t Length = Entries[Index].Length;
    if (Length == 0) {
      Entries[Index].Base = 0;
      continue;
    }

    if (PayloadFaulted) {
      Entries[Index].Base = 0;
      PayloadOffset += Length;
      continue;
    }

    if (GuestBases[Index] > std::numeric_limits<std::uintptr_t>::max() ||
        Wasm64CopyFromUser(PayloadBytes + PayloadOffset, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestBases[Index])),
                            static_cast<std::size_t>(Length)) != 0) {
      // The Linux Wasm usercopy shim treats a nonzero copy from address zero
      // as a deferred user fault after key authorization. Keep the imported
      // length so keyctl reaches copy_from_iter_full only at the real point.
      Entries[Index].Base = 0;
      PayloadFaulted = true;
    } else {
      Entries[Index].Base = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(PayloadBytes + PayloadOffset));
    }
    PayloadOffset += Length;
  }

  return EncodeResult(RawKeyctl(KEYCTL_INSTANTIATE_IOV, Word(KeyID), PointerWord(Entries.data()), Word(Count), Word(RingID)));
}

std::uint64_t ReadOutputKeyctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t KeyID, std::uint64_t GuestBuffer,
                               std::uint64_t GuestLength, std::uint64_t Arg5, std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  const long Required = RawKeyctl(Command, Word(KeyID), 0, 0, Word(Arg5));
  if (Required < 0) {
    return EncodeResult(Required);
  }
  const auto RequiredSize = static_cast<std::uint64_t>(Required);
  if (GuestBuffer == 0 || GuestLength == 0 || RequiredSize > GuestLength || RequiredSize == 0) {
    return EncodeResult(Required);
  }

  std::uint64_t Capacity = RequiredSize;
  for (;;) {
    if (Capacity > std::numeric_limits<std::size_t>::max()) {
      return ErrorResult(ENOMEM);
    }
    OwnedBuffer Output;
    if (!Output.Allocate(static_cast<std::size_t>(Capacity))) {
      return ErrorResult(ENOMEM);
    }

    const long Result = RawKeyctl(Command, Word(KeyID), PointerWord(Output.Get()), Word(Capacity), Word(Arg5));
    if (Result < 0) {
      return EncodeResult(Result);
    }
    const auto ResultSize = static_cast<std::uint64_t>(Result);
    if (ResultSize > GuestLength) {
      return EncodeResult(Result);
    }
    if (ResultSize != 0 && !IsNumericallyValidGuestRange(GuestBuffer, ResultSize, GuestWordBits)) {
      return ErrorResult(EFAULT);
    }
    if (ResultSize > Capacity) {
      Capacity = ResultSize;
      continue;
    }
    if (ResultSize != 0 && Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer)), Output.Get(),
                                             static_cast<std::size_t>(ResultSize)) != 0) {
      return ErrorResult(EFAULT);
    }
    return EncodeResult(Result);
  }
}

std::uint64_t GetKeySecurity(std::uint64_t KeyID, std::uint64_t GuestBuffer, std::uint64_t GuestLength,
                             std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  // keyctl_get_security looks up the key and checks KEY_NEED_VIEW before it
  // touches the output buffer. A NULL-buffer query preserves those permission
  // errors before guest copyout is attempted.
  const long Required = RawKeyctl(KEYCTL_GET_SECURITY, Word(KeyID), 0, 0, 0);
  if (Required < 0) {
    return EncodeResult(Required);
  }
  const std::uint64_t RequiredSize = static_cast<std::uint64_t>(Required);
  if (GuestBuffer == 0 || GuestLength == 0 || RequiredSize == 0) {
    return EncodeResult(Required);
  }

  // The kernel returns the full required length, but copies only
  // min(buflen, required) bytes. Start with that prefix; if the label grows
  // between the query and copy call, retry with the new required size while
  // the guest buffer still has room.
  std::uint64_t Capacity = std::min(RequiredSize, GuestLength);
  for (;;) {
    if (Capacity > std::numeric_limits<std::size_t>::max()) {
      return ErrorResult(ENOMEM);
    }
    OwnedBuffer Output;
    if (!Output.Allocate(static_cast<std::size_t>(Capacity))) {
      return ErrorResult(ENOMEM);
    }

    const long Result = RawKeyctl(KEYCTL_GET_SECURITY, Word(KeyID), PointerWord(Output.Get()), Word(Capacity), 0);
    if (Result < 0) {
      return EncodeResult(Result);
    }
    const std::uint64_t ResultSize = static_cast<std::uint64_t>(Result);
    if (ResultSize > Capacity && Capacity < GuestLength) {
      Capacity = std::min(ResultSize, GuestLength);
      continue;
    }

    const std::uint64_t CopySize = std::min(ResultSize, Capacity);
    if (CopySize != 0 && !IsNumericallyValidGuestRange(GuestBuffer, CopySize, GuestWordBits)) {
      return ErrorResult(EFAULT);
    }
    if (CopySize != 0 && Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer)), Output.Get(),
                                           static_cast<std::size_t>(CopySize)) != 0) {
      return ErrorResult(EFAULT);
    }
    return EncodeResult(Result);
  }
}

std::uint64_t Capabilities(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestBuffer, std::uint64_t GuestLength,
                           std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  const long Required = RawKeyctl(KEYCTL_CAPABILITIES, 0L, 0L, 0L, 0L);
  if (Required < 0) {
    return EncodeResult(Required);
  }
  if (GuestLength == 0) {
    return EncodeResult(Required);
  }
  if (GuestBuffer == 0) {
    return EncodeResult(RawKeyctl(KEYCTL_CAPABILITIES, PointerWord(InvalidHostPointer()), Word(GuestLength), 0, 0));
  }

  std::uint64_t Capacity = std::min(GuestLength, static_cast<std::uint64_t>(Required));
  if (Capacity == 0) {
    return EncodeResult(Required);
  }
  for (;;) {
    if (Capacity > std::numeric_limits<std::size_t>::max()) {
      return ErrorResult(ENOMEM);
    }
    OwnedBuffer Output;
    if (!Output.Allocate(static_cast<std::size_t>(Capacity))) {
      return ErrorResult(ENOMEM);
    }

    const long Result = RawKeyctl(KEYCTL_CAPABILITIES, PointerWord(Output.Get()), Word(Capacity), 0, 0);
    if (Result < 0) {
      return EncodeResult(Result);
    }
    const auto ResultSize = static_cast<std::uint64_t>(Result);
    if (ResultSize > Capacity && Capacity < GuestLength) {
      Capacity = std::min(GuestLength, ResultSize);
      continue;
    }

    const auto PrefixSize = std::min(GuestLength, ResultSize);
    if (PrefixSize != 0 && !IsNumericallyValidGuestRange(GuestBuffer, PrefixSize, GuestWordBits)) {
      return ErrorResult(EFAULT);
    }
    if (PrefixSize != 0 && Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer)), Output.Get(),
                                             static_cast<std::size_t>(PrefixSize)) != 0) {
      return ErrorResult(EFAULT);
    }

    // The pinned kernel's capabilities syscall clears the user buffer tail
    // after the returned capability bytes.
    std::array<std::uint8_t, 256> Zeroes {};
    std::uint64_t Offset = PrefixSize;
    while (Offset < GuestLength) {
      const std::size_t Chunk = static_cast<std::size_t>(std::min<std::uint64_t>(Zeroes.size(), GuestLength - Offset));
      if (GuestBuffer > std::numeric_limits<std::uint64_t>::max() - Offset) {
        return ErrorResult(EFAULT);
      }
      const auto CurrentGuestAddress = GuestBuffer + Offset;
      if (!IsNumericallyValidGuestRange(CurrentGuestAddress, Chunk, GuestWordBits)) {
        return ErrorResult(EFAULT);
      }
      if (Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(CurrentGuestAddress)), Zeroes.data(), Chunk) != 0) {
        return ErrorResult(EFAULT);
      }
      Offset += Chunk;
    }
    return EncodeResult(Result);
  }
}

std::uint64_t DHComputeWithKDF(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestParams, std::uint64_t GuestBuffer,
                               std::uint64_t GuestBufferLength, std::uint64_t GuestKDF,
                               std::uint32_t GuestWordBits) noexcept {
  std::uint64_t GuestHashName {};
  std::uint64_t GuestOtherInfo {};
  std::uint32_t GuestOtherInfoLength {};
  std::array<std::uint32_t, 8> GuestSpare {};
  const std::size_t GuestKDFSize = GuestWordBits == GuestWordBits32 ? sizeof(GuestKeyctlKDFParams32) : sizeof(GuestKeyctlKDFParams64);

  if (!IsNumericallyValidGuestRange(GuestKDF, GuestKDFSize, GuestWordBits) ||
      GuestKDF > std::numeric_limits<std::uintptr_t>::max()) {
    return EncodeResult(RawKeyctl(KEYCTL_DH_COMPUTE, 0, 0, Word(GuestBufferLength), PointerWord(InvalidHostPointer())));
  }

  if (GuestWordBits == GuestWordBits32) {
    GuestKeyctlKDFParams32 KDF32 {};
    if (Wasm64CopyFromUser(&KDF32, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestKDF)), sizeof(KDF32)) != 0) {
      return EncodeResult(RawKeyctl(KEYCTL_DH_COMPUTE, 0, 0, Word(GuestBufferLength), PointerWord(InvalidHostPointer())));
    }
    GuestHashName = KDF32.HashName;
    GuestOtherInfo = KDF32.OtherInfo;
    GuestOtherInfoLength = KDF32.OtherInfoLength;
    std::copy(std::begin(KDF32.Spare), std::end(KDF32.Spare), GuestSpare.begin());
  } else {
    GuestKeyctlKDFParams64 KDF64 {};
    if (Wasm64CopyFromUser(&KDF64, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestKDF)), sizeof(KDF64)) != 0) {
      return EncodeResult(RawKeyctl(KEYCTL_DH_COMPUTE, 0, 0, Word(GuestBufferLength), PointerWord(InvalidHostPointer())));
    }
    GuestHashName = KDF64.HashName;
    GuestOtherInfo = KDF64.OtherInfo;
    GuestOtherInfoLength = KDF64.OtherInfoLength;
    std::copy(std::begin(KDF64.Spare), std::end(KDF64.Spare), GuestSpare.begin());
  }

  struct keyctl_kdf_params HostKDF {};
  HostKDF.otherinfolen = GuestOtherInfoLength;
  std::copy(GuestSpare.begin(), GuestSpare.end(), std::begin(HostKDF.__spare));

  GuestDHParams Params {};
  std::byte DummyOutput {};
  const auto EarlyOutput = [&]() -> void* {
    if (GuestBuffer == 0 || GuestBufferLength == 0) {
      return nullptr;
    }
    return &DummyOutput;
  };
  const auto CallHost = [&](const void* HostParams, void* HostOutput) -> std::uint64_t {
    return EncodeResult(RawKeyctl(KEYCTL_DH_COMPUTE, PointerWord(HostParams), PointerWord(HostOutput), Word(GuestBufferLength),
                                  PointerWord(&HostKDF)));
  };

  // The kernel checks the params/output pointer pair before copying params.
  // The KDF outer structure has already been copied by keyctl_dh_compute.
  if (GuestParams == 0 || (GuestBuffer == 0 && GuestBufferLength != 0)) {
    return CallHost(GuestParams == 0 ? nullptr : &Params, EarlyOutput());
  }

  const bool ParamsRangeValid = IsNumericallyValidGuestRange(GuestParams, sizeof(Params), GuestWordBits) &&
                                GuestParams <= std::numeric_limits<std::uintptr_t>::max();
  if (!ParamsRangeValid ||
      Wasm64CopyFromUser(&Params, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestParams)), sizeof(Params)) != 0) {
    return CallHost(InvalidHostPointer(), EarlyOutput());
  }

  // Keep the kernel's spare-before-length validation order and let it return
  // the real errno without reading later nested guest pointers.
  if (std::any_of(GuestSpare.begin(), GuestSpare.end(), [](std::uint32_t Value) { return Value != 0; }) ||
      GuestBufferLength > KeyctlKDFMaxOutputLength || GuestOtherInfoLength > KeyctlKDFMaxOtherInfoLength) {
    return CallHost(&Params, EarlyOutput());
  }

  std::array<char, CryptoMaxAlgorithmName> HashNameStorage {};
  const CapturedString HashName = CaptureGuestString(Frame, GuestHashName, HashNameStorage, GuestWordBits);
  if (HashName.Status == StringStatus::Fault) {
    HostKDF.hashname = reinterpret_cast<char*>(InvalidHostPointerValue);
  } else {
    HostKDF.hashname = const_cast<char*>(HashName.HostPointer);
  }
  if (HashName.Status == StringStatus::Fault || HashName.Status == StringStatus::Null || HashName.Status == StringStatus::TooLong) {
    // strndup_user executes before key lookup; the owned fault/unterminated
    // name lets the single host syscall return its actual validation error
    // (the pinned kernel returns -EINVAL when the 128-byte limit is reached).
    return CallHost(&Params, EarlyOutput());
  }

  std::array<std::byte, KeyctlKDFMaxOtherInfoLength> OtherInfoStorage {};
  if (GuestOtherInfoLength != 0) {
    const bool OtherInfoRangeValid = IsNumericallyValidGuestRange(GuestOtherInfo, GuestOtherInfoLength, GuestWordBits) &&
                                     GuestOtherInfo <= std::numeric_limits<std::uintptr_t>::max();
    if (!OtherInfoRangeValid ||
        Wasm64CopyFromUser(OtherInfoStorage.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestOtherInfo)),
                            GuestOtherInfoLength) != 0) {
      // The host kernel reads otherinfo only after the DH operation. Preserve
      // that error point with a sentinel; this owned snapshot can still read a
      // grow-down range earlier than the original host syscall would.
      HostKDF.otherinfo = reinterpret_cast<char*>(InvalidHostPointerValue);
    } else {
      HostKDF.otherinfo = reinterpret_cast<char*>(OtherInfoStorage.data());
    }
  }

  std::array<std::byte, KeyctlKDFMaxOutputLength> Output {};
  const std::uint64_t Capacity64 = std::min(GuestBufferLength, KeyctlKDFMaxOutputLength);
  void* HostOutput = GuestBufferLength == 0 ? nullptr : Output.data();
  const long Result = RawKeyctl(KEYCTL_DH_COMPUTE, PointerWord(&Params), PointerWord(HostOutput), Word(GuestBufferLength),
                                PointerWord(&HostKDF));
  if (Result < 0) {
    return EncodeResult(Result);
  }

  const auto ResultSize = static_cast<std::uint64_t>(Result);
  if (ResultSize > Capacity64) {
    return ErrorResult(EIO);
  }
  if (ResultSize != 0) {
    if (!IsNumericallyValidGuestRange(GuestBuffer, ResultSize, GuestWordBits) ||
        GuestBuffer > std::numeric_limits<std::uintptr_t>::max()) {
      return ErrorResult(EFAULT);
    }
    if (Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer)), Output.data(),
                                 static_cast<std::size_t>(ResultSize)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return EncodeResult(Result);
}

std::uint64_t DHCompute(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestParams, std::uint64_t GuestBuffer,
                        std::uint64_t GuestBufferLength, std::uint64_t GuestKDF,
                        std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  if (GuestKDF != 0) {
    return DHComputeWithKDF(Frame, GuestParams, GuestBuffer, GuestBufferLength, GuestKDF, GuestWordBits);
  }

  if (GuestParams == 0 || (GuestBuffer == 0 && GuestBufferLength != 0)) {
    // __keyctl_dh_compute checks this pointer pair before it copies params.
    // Pass only null host pointers, so no guest address crosses the boundary.
    return EncodeResult(RawKeyctl(KEYCTL_DH_COMPUTE, 0, 0, Word(GuestBufferLength), 0));
  }

  GuestDHParams Params {};
  const bool ParamsRangeValid = IsNumericallyValidGuestRange(GuestParams, sizeof(Params), GuestWordBits) &&
                                GuestParams <= std::numeric_limits<std::uintptr_t>::max();
  if (!ParamsRangeValid ||
      Wasm64CopyFromUser(&Params, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestParams)), sizeof(Params)) != 0) {
    // The kernel checks the non-null output/length pair before copying params.
    // A valid local byte is sufficient because the sentinel params pointer
    // faults first whenever that pair is valid.
    std::byte DummyOutput {};
    const void* HostOutput = GuestBufferLength == 0 ? nullptr : &DummyOutput;
    return EncodeResult(RawKeyctl(KEYCTL_DH_COMPUTE, PointerWord(InvalidHostPointer()), PointerWord(HostOutput),
                                  Word(GuestBufferLength), 0));
  }

  if (GuestBufferLength == 0) {
    // The kernel uses a NULL output with buflen=0 to report the exact required
    // public-value size after key lookup and DH parameter validation.
    return EncodeResult(RawKeyctl(KEYCTL_DH_COMPUTE, PointerWord(&Params), 0, 0, 0));
  }

  // User-key payloads are limited to 32767 bytes by user_preparse(). The DH
  // implementation parses the prime from such a payload and reports
  // mpi_get_size(p) as its maximum output size. Therefore a successful
  // no-KDF operation cannot write more than this owned capacity even when the
  // guest supplies a larger buflen; the original buflen still reaches the
  // kernel so its EOVERFLOW behavior is preserved.
  const std::uint64_t Capacity64 = std::min(GuestBufferLength, DhUserKeyPayloadMax);
  OwnedBuffer Output;
  if (!Output.Allocate(static_cast<std::size_t>(Capacity64))) {
    return ErrorResult(ENOMEM);
  }

  const long Result = RawKeyctl(KEYCTL_DH_COMPUTE, PointerWord(&Params), PointerWord(Output.Get()), Word(GuestBufferLength), 0);
  if (Result < 0) {
    return EncodeResult(Result);
  }

  const auto ResultSize = static_cast<std::uint64_t>(Result);
  if (ResultSize > Capacity64) {
    // This contradicts the pinned user-key and DH max-size bounds above.
    return ErrorResult(EIO);
  }
  if (ResultSize != 0) {
    if (!IsNumericallyValidGuestRange(GuestBuffer, ResultSize, GuestWordBits) ||
        GuestBuffer > std::numeric_limits<std::uintptr_t>::max()) {
      return ErrorResult(EFAULT);
    }
    if (Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer)), Output.Get(),
                                 static_cast<std::size_t>(ResultSize)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  (void)Frame;
  return EncodeResult(Result);
}

std::uint64_t PkeyQuery(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t KeyID, std::uint64_t Arg3, std::uint64_t GuestInfo,
                        std::uint64_t GuestOutput, std::uint32_t GuestWordBits) noexcept {
  // keyctl() checks this reserved argument before it reads either pointer.
  if (Arg3 != 0) {
    return EncodeResult(RawKeyctl(KEYCTL_PKEY_QUERY, Word(KeyID), Word(Arg3), 0, 0));
  }

  std::array<char, GuestPageSize> InfoStorage {};
  const CapturedString Info = CaptureGuestString(Frame, GuestInfo, InfoStorage, GuestWordBits);
  if (Info.Status == StringStatus::TooLong) {
    // x86 guests use 4 KiB pages, while the Wasm host kernel can use 64 KiB.
    // strndup_user() therefore needs this guest-side length result to avoid
    // accepting bytes beyond the guest's PAGE_SIZE boundary.
    return ErrorResult(EINVAL);
  }

  struct keyctl_pkey_query Output {};
  const long Result = RawKeyctl(KEYCTL_PKEY_QUERY, Word(KeyID), 0, PointerWord(Info.HostPointer), PointerWord(&Output));
  if (Result < 0) {
    return EncodeResult(Result);
  }

  constexpr std::size_t QueryPrefixSize = offsetof(struct keyctl_pkey_query, __spare);
  if (GuestOutput == 0 || !IsNumericallyValidGuestRange(GuestOutput, QueryPrefixSize, GuestWordBits) ||
      GuestOutput > std::numeric_limits<std::uintptr_t>::max()) {
    return ErrorResult(EFAULT);
  }
  if (Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), &Output, QueryPrefixSize) != 0) {
    return ErrorResult(EFAULT);
  }

  if (GuestOutput > std::numeric_limits<std::uint64_t>::max() - QueryPrefixSize) {
    return ErrorResult(EFAULT);
  }
  const std::uint64_t GuestSpare = GuestOutput + QueryPrefixSize;
  constexpr std::size_t QuerySpareSize = sizeof(Output.__spare);
  if (!IsNumericallyValidGuestRange(GuestSpare, QuerySpareSize, GuestWordBits) ||
      GuestSpare > std::numeric_limits<std::uintptr_t>::max()) {
    return ErrorResult(EFAULT);
  }
  std::array<std::byte, QuerySpareSize> ZeroSpare {};
  if (Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestSpare)), ZeroSpare.data(), ZeroSpare.size()) != 0) {
    return ErrorResult(EFAULT);
  }
  return EncodeResult(Result);
}

enum class PkeyInputCaptureResult : std::uint8_t {
  Success,
  Fault,
  OutOfMemory,
};

PkeyInputCaptureResult CapturePkeyInput(std::uint64_t GuestAddress, std::uint32_t Length, std::uint32_t GuestWordBits,
                                        OwnedBuffer& Storage, const void*& HostPointer) noexcept {
  if (Length == 0) {
    // memdup_user() does not inspect its pointer when the requested length is
    // zero, so preserve that behavior for null and otherwise bad pointers.
    HostPointer = nullptr;
    return PkeyInputCaptureResult::Success;
  }

  if (!Storage.Allocate(Length)) {
    return PkeyInputCaptureResult::OutOfMemory;
  }

  if (!IsNumericallyValidGuestRange(GuestAddress, Length, GuestWordBits) ||
      GuestAddress > std::numeric_limits<std::uintptr_t>::max() ||
      Wasm64CopyFromUser(Storage.Get(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Length) != 0) {
    HostPointer = InvalidHostPointer();
    return PkeyInputCaptureResult::Fault;
  }

  HostPointer = Storage.Get();
  return PkeyInputCaptureResult::Success;
}

struct PkeyOperationPrefix {
  struct keyctl_pkey_params Params {};
  std::array<char, GuestPageSize> InfoStorage {};
  CapturedString Info {};
  struct keyctl_pkey_query Query {};
};

long PreparePkeyOperationPrefix(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestParams, std::uint64_t GuestInfo,
                                std::uint32_t GuestWordBits, PkeyOperationPrefix& Prefix) noexcept {
  if (!IsNumericallyValidGuestRange(GuestParams, sizeof(Prefix.Params), GuestWordBits) ||
      GuestParams > std::numeric_limits<std::uintptr_t>::max() ||
      Wasm64CopyFromUser(&Prefix.Params, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestParams)),
                          sizeof(Prefix.Params)) != 0) {
    // keyctl_pkey_params_get_2 copies this fixed wire object before touching
    // the info string or looking up its signed key serial.
    return -EFAULT;
  }

  Prefix.Info = CaptureGuestString(Frame, GuestInfo, Prefix.InfoStorage, GuestWordBits);
  if (Prefix.Info.Status == StringStatus::TooLong) {
    // x86 guests use 4 KiB PAGE_SIZE. strndup_user() reports EINVAL when
    // that full guest-sized range contains no NUL.
    return -EINVAL;
  }

  const auto SignedKeyID = static_cast<std::uint64_t>(static_cast<std::int64_t>(Prefix.Params.key_id));
  const long QueryResult = RawKeyctl(KEYCTL_PKEY_QUERY, Word(SignedKeyID), 0, PointerWord(Prefix.Info.HostPointer),
                                     PointerWord(&Prefix.Query));
  if (QueryResult < 0) {
    // QUERY preserves info parsing, key lookup, and asym_query errors before
    // the operation-specific length checks.
    return QueryResult;
  }
  if (Prefix.Info.Status != StringStatus::Complete) {
    return -EFAULT;
  }
  return 0;
}

std::uint64_t PkeyVerify(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestParams, std::uint64_t GuestInfo,
                         std::uint64_t GuestInput, std::uint64_t GuestInput2, std::uint32_t GuestWordBits) noexcept {
  PkeyOperationPrefix Prefix {};
  const long PrefixResult = PreparePkeyOperationPrefix(Frame, GuestParams, GuestInfo, GuestWordBits, Prefix);
  if (PrefixResult < 0) {
    return EncodeResult(PrefixResult);
  }
  const auto& Params = Prefix.Params;
  const auto& Info = Prefix.Info;
  const auto& Query = Prefix.Query;

  if (Params.in_len > Query.max_data_size || Params.in2_len > Query.max_sig_size) {
    // The successful QUERY already performed the key lookup and reports the
    // limits used by this operation. Preserve the original params for the
    // successful VERIFY call; do not issue a second lookup with fabricated
    // lengths when this query has already established EINVAL.
    return ErrorResult(EINVAL);
  }

  OwnedBuffer InputStorage;
  const void* HostInput {};
  const auto InputResult = CapturePkeyInput(GuestInput, Params.in_len, GuestWordBits, InputStorage, HostInput);
  if (InputResult == PkeyInputCaptureResult::OutOfMemory) {
    const long PrefixResult = RawKeyctl(KEYCTL_PKEY_VERIFY, PointerWord(&Params), PointerWord(Info.HostPointer),
                                        PointerWord(InvalidHostPointer()), PointerWord(InvalidHostPointer()));
    // The kernel checks for a verifier before memdup_user(). If that check
    // succeeds, the sentinel produces EFAULT at the allocation/copy stage;
    // report the local staging allocation failure as ENOMEM instead.
    return EncodeResult(PrefixResult == -EFAULT ? -ENOMEM : PrefixResult);
  }
  if (InputResult == PkeyInputCaptureResult::Fault) {
    // The kernel copies the first input before the signature. Do not touch
    // the second guest range after this failure.
    return EncodeResult(RawKeyctl(KEYCTL_PKEY_VERIFY, PointerWord(&Params), PointerWord(Info.HostPointer),
                                  PointerWord(InvalidHostPointer()), PointerWord(nullptr)));
  }

  OwnedBuffer SignatureStorage;
  constexpr std::size_t SignatureStorageCapacity = std::numeric_limits<std::uint16_t>::max();
  const void* HostSignature {};
  if (Query.max_sig_size != 0) {
    if (!SignatureStorage.Allocate(SignatureStorageCapacity)) {
      const long PrefixResult = RawKeyctl(KEYCTL_PKEY_VERIFY, PointerWord(&Params), PointerWord(Info.HostPointer),
                                          PointerWord(HostInput), PointerWord(InvalidHostPointer()));
      return EncodeResult(PrefixResult == -EFAULT ? -ENOMEM : PrefixResult);
    }
    std::memset(SignatureStorage.Get(), 0, SignatureStorageCapacity);
    HostSignature = SignatureStorage.Get();
  }
  // In this pinned kernel kernel_pkey_params uses an out_len/in2_len union;
  // keyctl_pkey_params_get_2 stores max_sig_size there before VERIFY's
  // memdup_user(), so the effective read length is max_sig_size. Keep the
  // original UAPI in2_len in Params for the preceding size validation. The
  // second host lookup can observe a concurrently replaced key with a larger
  // max_sig_size, so keep an owned buffer at the full u16 bound while only
  // importing the first query's actual length.
  if (Query.max_sig_size != 0 &&
      (!IsNumericallyValidGuestRange(GuestInput2, Query.max_sig_size, GuestWordBits) ||
       GuestInput2 > std::numeric_limits<std::uintptr_t>::max() ||
       Wasm64CopyFromUser(SignatureStorage.Get(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestInput2)),
                           Query.max_sig_size) != 0)) {
    HostSignature = InvalidHostPointer();
  }

  return EncodeResult(RawKeyctl(KEYCTL_PKEY_VERIFY, PointerWord(&Params), PointerWord(Info.HostPointer), PointerWord(HostInput),
                                PointerWord(HostSignature)));
}

std::uint64_t PkeyEncrypt(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestParams, std::uint64_t GuestInfo,
                          std::uint64_t GuestInput, std::uint64_t GuestOutput, std::uint32_t GuestWordBits) noexcept {
  PkeyOperationPrefix Prefix {};
  const long PrefixResult = PreparePkeyOperationPrefix(Frame, GuestParams, GuestInfo, GuestWordBits, Prefix);
  if (PrefixResult < 0) {
    return EncodeResult(PrefixResult);
  }
  const auto& Params = Prefix.Params;
  const auto& Info = Prefix.Info;
  const auto& Query = Prefix.Query;

  if (Params.in_len > Query.max_dec_size || Params.out_len > Query.max_enc_size) {
    // The successful QUERY establishes this operation's length-validation
    // prefix. Do not rewrite the guest params or issue a second lookup with
    // fabricated lengths when that prefix has already determined EINVAL.
    return ErrorResult(EINVAL);
  }

  OwnedBuffer InputStorage;
  const void* HostInput {};
  const auto InputResult = CapturePkeyInput(GuestInput, Params.in_len, GuestWordBits, InputStorage, HostInput);
  if (InputResult == PkeyInputCaptureResult::OutOfMemory) {
    // This is the same allocation stage as memdup_user(), after the successful
    // QUERY/length prefix and before the kernel attempts to read the input.
    return ErrorResult(ENOMEM);
  }
  if (InputResult == PkeyInputCaptureResult::Fault) {
    // Let the real kernel retain operation/key errors before its input copy.
    return EncodeResult(RawKeyctl(KEYCTL_PKEY_ENCRYPT, PointerWord(&Params), PointerWord(Info.HostPointer),
                                  PointerWord(InvalidHostPointer()), PointerWord(InvalidHostPointer())));
  }

  OwnedBuffer OutputStorage;
  constexpr std::size_t OutputStorageCapacity = std::numeric_limits<std::uint16_t>::max();
  if (!OutputStorage.Allocate(OutputStorageCapacity)) {
    // The kernel allocates its output buffer after importing input, so this
    // local allocation failure corresponds to its later kmalloc failure.
    return ErrorResult(ENOMEM);
  }

  const long Result = RawKeyctl(KEYCTL_PKEY_ENCRYPT, PointerWord(&Params), PointerWord(Info.HostPointer), PointerWord(HostInput),
                                PointerWord(OutputStorage.Get()));
  if (Result < 0) {
    return EncodeResult(Result);
  }

  const auto ResultSize = static_cast<std::uint64_t>(Result);
  if (ResultSize > OutputStorageCapacity) {
    // The pinned kernel stores max_enc_size as u16 and passes it as the
    // akcipher destination capacity. A larger result contradicts that ABI.
    return ErrorResult(EIO);
  }
  if (ResultSize != 0) {
    if (GuestOutput == 0 || !IsNumericallyValidGuestRange(GuestOutput, ResultSize, GuestWordBits) ||
        GuestOutput > std::numeric_limits<std::uintptr_t>::max()) {
      return ErrorResult(EFAULT);
    }
    if (Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), OutputStorage.Get(),
                                 static_cast<std::size_t>(ResultSize)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return EncodeResult(Result);
}

std::uint64_t PkeyDecrypt(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestParams, std::uint64_t GuestInfo,
                          std::uint64_t GuestInput, std::uint64_t GuestOutput, std::uint32_t GuestWordBits) noexcept {
  PkeyOperationPrefix Prefix {};
  const long PrefixResult = PreparePkeyOperationPrefix(Frame, GuestParams, GuestInfo, GuestWordBits, Prefix);
  if (PrefixResult < 0) {
    return EncodeResult(PrefixResult);
  }
  const auto& Params = Prefix.Params;
  const auto& Info = Prefix.Info;
  const auto& Query = Prefix.Query;

  if (Params.in_len > Query.max_enc_size || Params.out_len > Query.max_dec_size) {
    // The successful QUERY establishes this operation's length-validation
    // prefix. Keep the original params for the successful DECRYPT syscall.
    return ErrorResult(EINVAL);
  }

  OwnedBuffer InputStorage;
  const void* HostInput {};
  const auto InputResult = CapturePkeyInput(GuestInput, Params.in_len, GuestWordBits, InputStorage, HostInput);
  if (InputResult == PkeyInputCaptureResult::OutOfMemory) {
    // Let the real operation-availability check precede the input import. If
    // the key has an implementation, the sentinel reaches memdup_user().
    const long PrefixResult = RawKeyctl(KEYCTL_PKEY_DECRYPT, PointerWord(&Params), PointerWord(Info.HostPointer),
                                        PointerWord(InvalidHostPointer()), PointerWord(InvalidHostPointer()));
    return EncodeResult(PrefixResult == -EFAULT ? -ENOMEM : PrefixResult);
  }
  if (InputResult == PkeyInputCaptureResult::Fault) {
    // keyctl_pkey_e_d_s() verifies that the key has an asymmetric operation
    // before importing input. Keep that kernel result ahead of this fault.
    return EncodeResult(RawKeyctl(KEYCTL_PKEY_DECRYPT, PointerWord(&Params), PointerWord(Info.HostPointer),
                                  PointerWord(InvalidHostPointer()), PointerWord(InvalidHostPointer())));
  }

  OwnedBuffer OutputStorage;
  constexpr std::size_t OutputStorageCapacity = std::numeric_limits<std::uint16_t>::max();
  if (!OutputStorage.Allocate(OutputStorageCapacity)) {
    // The kernel imports input before allocating its output. Preserve any
    // operation error; a successful decrypt reaches the sentinel copyout.
    const long PrefixResult = RawKeyctl(KEYCTL_PKEY_DECRYPT, PointerWord(&Params), PointerWord(Info.HostPointer), PointerWord(HostInput),
                                        PointerWord(InvalidHostPointer()));
    return EncodeResult(PrefixResult == -EFAULT ? -ENOMEM : PrefixResult);
  }

  const long Result = RawKeyctl(KEYCTL_PKEY_DECRYPT, PointerWord(&Params), PointerWord(Info.HostPointer), PointerWord(HostInput),
                                PointerWord(OutputStorage.Get()));
  if (Result < 0) {
    return EncodeResult(Result);
  }

  const auto ResultSize = static_cast<std::uint64_t>(Result);
  if (ResultSize > OutputStorageCapacity) {
    // max_dec_size is a u16 in the kernel query result and bounds the actual
    // output allocation even if a concurrent key replacement changes it.
    return ErrorResult(EIO);
  }
  if (ResultSize != 0) {
    if (GuestOutput == 0 || !IsNumericallyValidGuestRange(GuestOutput, ResultSize, GuestWordBits) ||
        GuestOutput > std::numeric_limits<std::uintptr_t>::max()) {
      return ErrorResult(EFAULT);
    }
    if (Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), OutputStorage.Get(),
                                 static_cast<std::size_t>(ResultSize)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return EncodeResult(Result);
}

std::uint64_t PkeySign(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestParams, std::uint64_t GuestInfo,
                       std::uint64_t GuestInput, std::uint64_t GuestOutput, std::uint32_t GuestWordBits) noexcept {
  PkeyOperationPrefix Prefix {};
  const long PrefixResult = PreparePkeyOperationPrefix(Frame, GuestParams, GuestInfo, GuestWordBits, Prefix);
  if (PrefixResult < 0) {
    return EncodeResult(PrefixResult);
  }
  const auto& Params = Prefix.Params;
  const auto& Info = Prefix.Info;
  const auto& Query = Prefix.Query;

  if (Params.in_len > Query.max_data_size || Params.out_len > Query.max_sig_size) {
    // This successful QUERY establishes the SIGN length-validation prefix.
    // Keep the original params for the final host syscall.
    return ErrorResult(EINVAL);
  }

  OwnedBuffer InputStorage;
  const void* HostInput {};
  const auto InputResult = CapturePkeyInput(GuestInput, Params.in_len, GuestWordBits, InputStorage, HostInput);
  if (InputResult == PkeyInputCaptureResult::OutOfMemory) {
    // Let the real operation-availability check precede the input import.
    const long PrefixResult = RawKeyctl(KEYCTL_PKEY_SIGN, PointerWord(&Params), PointerWord(Info.HostPointer),
                                        PointerWord(InvalidHostPointer()), PointerWord(InvalidHostPointer()));
    return EncodeResult(PrefixResult == -EFAULT ? -ENOMEM : PrefixResult);
  }
  if (InputResult == PkeyInputCaptureResult::Fault) {
    // The kernel checks for an asymmetric operation before memdup_user().
    return EncodeResult(RawKeyctl(KEYCTL_PKEY_SIGN, PointerWord(&Params), PointerWord(Info.HostPointer),
                                  PointerWord(InvalidHostPointer()), PointerWord(InvalidHostPointer())));
  }

  OwnedBuffer OutputStorage;
  constexpr std::size_t OutputStorageCapacity = std::numeric_limits<std::uint16_t>::max();
  if (!OutputStorage.Allocate(OutputStorageCapacity)) {
    // Input import precedes the kernel output allocation and signing call.
    const long PrefixResult = RawKeyctl(KEYCTL_PKEY_SIGN, PointerWord(&Params), PointerWord(Info.HostPointer), PointerWord(HostInput),
                                        PointerWord(InvalidHostPointer()));
    return EncodeResult(PrefixResult == -EFAULT ? -ENOMEM : PrefixResult);
  }

  const long Result = RawKeyctl(KEYCTL_PKEY_SIGN, PointerWord(&Params), PointerWord(Info.HostPointer), PointerWord(HostInput),
                                PointerWord(OutputStorage.Get()));
  if (Result < 0) {
    return EncodeResult(Result);
  }

  const auto ResultSize = static_cast<std::uint64_t>(Result);
  if (ResultSize > OutputStorageCapacity) {
    // max_sig_size is a u16 in the kernel query result, bounding the actual
    // output allocation even if a concurrent key replacement changes it.
    return ErrorResult(EIO);
  }
  if (ResultSize != 0) {
    if (GuestOutput == 0 || !IsNumericallyValidGuestRange(GuestOutput, ResultSize, GuestWordBits) ||
        GuestOutput > std::numeric_limits<std::uintptr_t>::max()) {
      return ErrorResult(EFAULT);
    }
    if (Wasm64CopyToUserPartial(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestOutput)), OutputStorage.Get(),
                                 static_cast<std::size_t>(ResultSize)) != 0) {
      return ErrorResult(EFAULT);
    }
  }
  return EncodeResult(Result);
}

std::uint64_t Keyctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t Arg2, std::uint64_t Arg3, std::uint64_t Arg4,
                     std::uint64_t Arg5, std::uint32_t GuestWordBits = GuestWordBits64) noexcept {
  switch (Command) {
  case KEYCTL_GET_KEYRING_ID:
  case KEYCTL_REVOKE:
  case KEYCTL_CHOWN:
  case KEYCTL_SETPERM:
  case KEYCTL_CLEAR:
  case KEYCTL_LINK:
  case KEYCTL_UNLINK:
  case KEYCTL_INVALIDATE:
  case KEYCTL_GET_PERSISTENT:
  case KEYCTL_WATCH_KEY: return EncodeResult(RawKeyctl(Command, Word(Arg2), Word(Arg3), Word(Arg4), Word(Arg5)));

  case KEYCTL_MOVE: return EncodeResult(RawKeyctl(Command, Word(Arg2), Word(Arg3), Word(Arg4), Word(Arg5)));

  case KEYCTL_ASSUME_AUTHORITY: return EncodeResult(RawKeyctl(Command, Word(Arg2), 0, 0, 0));

  case KEYCTL_NEGATE:
  case KEYCTL_REJECT:
    return EncodeResult(
      RawKeyctl(Command, Word(Arg2), Word(static_cast<std::uint32_t>(Arg3)), Word(static_cast<std::uint32_t>(Arg4)), Word(Arg5)));

  case KEYCTL_JOIN_SESSION_KEYRING: {
    std::array<char, KeyDescriptionMax> NameStorage {};
    const CapturedString Name = CaptureGuestString(Frame, Arg2, NameStorage, GuestWordBits);
    return EncodeResult(RawKeyctl(Command, PointerWord(Name.HostPointer), Word(Arg3), Word(Arg4), Word(Arg5)));
  }

  case KEYCTL_UPDATE: return UpdateKey(Frame, Command, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_INSTANTIATE: return InstantiateKey(Frame, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_INSTANTIATE_IOV: return InstantiateKeyIOV(Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_DESCRIBE: return ReadOutputKeyctl(Frame, Command, Arg2, Arg3, static_cast<std::uint32_t>(Arg4), Arg5, GuestWordBits);

  case KEYCTL_GET_SECURITY: return GetKeySecurity(Arg2, Arg3, Arg4, GuestWordBits);

  case KEYCTL_SEARCH: {
    std::array<char, KeyTypeNameSize> TypeStorage {};
    const CapturedString Type = CaptureGuestString(Frame, Arg3, TypeStorage, GuestWordBits);
    if (Type.Status != StringStatus::Complete || TypeStorage[0] == '.') {
      return EncodeResult(RawKeyctl(Command, Word(Arg2), PointerWord(Type.HostPointer), PointerWord(InvalidHostPointer()), Word(Arg5)));
    }

    std::array<char, KeyDescriptionMax> DescriptionStorage {};
    const CapturedString Description = CaptureGuestString(Frame, Arg4, DescriptionStorage, GuestWordBits);
    return EncodeResult(RawKeyctl(Command, Word(Arg2), PointerWord(Type.HostPointer), PointerWord(Description.HostPointer), Word(Arg5)));
  }

  case KEYCTL_READ: return ReadOutputKeyctl(Frame, Command, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_SET_TIMEOUT:
    return EncodeResult(RawKeyctl(Command, Word(Arg2), Word(static_cast<std::uint32_t>(Arg3)), Word(Arg4), Word(Arg5)));

  case KEYCTL_RESTRICT_KEYRING: {
    // The kernel looks up the key before validating this pointer pair.
    if ((Arg3 == 0) != (Arg4 == 0)) {
      const long TypePointer = Arg3 == 0 ? 0 : PointerWord(InvalidHostPointer());
      const long RestrictionPointer = Arg4 == 0 ? 0 : PointerWord(InvalidHostPointer());
      return EncodeResult(RawKeyctl(Command, Word(Arg2), TypePointer, RestrictionPointer, Word(Arg5)));
    }
    if (Arg3 == 0) {
      return EncodeResult(RawKeyctl(Command, Word(Arg2), 0, 0, Word(Arg5)));
    }

    std::array<char, KeyTypeNameSize> TypeStorage {};
    const CapturedString Type = CaptureGuestString(Frame, Arg3, TypeStorage, GuestWordBits);
    if (Type.Status != StringStatus::Complete || TypeStorage[0] == '.') {
      return EncodeResult(RawKeyctl(Command, Word(Arg2), PointerWord(Type.HostPointer), PointerWord(InvalidHostPointer()), Word(Arg5)));
    }

    std::array<char, GuestPageSize> RestrictionStorage {};
    const CapturedString Restriction = CaptureGuestString(Frame, Arg4, RestrictionStorage, GuestWordBits);
    return EncodeResult(RawKeyctl(Command, Word(Arg2), PointerWord(Type.HostPointer), PointerWord(Restriction.HostPointer), Word(Arg5)));
  }

  case KEYCTL_CAPABILITIES: return Capabilities(Frame, Arg2, Arg3, GuestWordBits);

  case KEYCTL_DH_COMPUTE: return DHCompute(Frame, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_PKEY_QUERY: return PkeyQuery(Frame, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_PKEY_ENCRYPT: return PkeyEncrypt(Frame, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_PKEY_DECRYPT: return PkeyDecrypt(Frame, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_PKEY_SIGN: return PkeySign(Frame, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  case KEYCTL_PKEY_VERIFY: return PkeyVerify(Frame, Arg2, Arg3, Arg4, Arg5, GuestWordBits);

  default:
    // Other PKEY and polymorphic commands are not passed through with guest addresses.
    return ErrorResult(EOPNOTSUPP);
  }
}

std::uint64_t SignExtendGuest32(std::uint32_t Value) noexcept {
  return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::bit_cast<std::int32_t>(Value)));
}

std::uint64_t Keyctl32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Command, std::uint32_t RawArg2, std::uint32_t RawArg3,
                       std::uint32_t RawArg4, std::uint32_t RawArg5) noexcept {
  // The compat syscall receives machine-word u32 values. Pointer and size
  // arguments stay zero-extended; key_serial_t arguments are sign-extended
  // before forwarding to the native 64-bit syscall ABI.
  std::uint64_t Arg2 = RawArg2;
  std::uint64_t Arg3 = RawArg3;
  std::uint64_t Arg4 = RawArg4;
  std::uint64_t Arg5 = RawArg5;

  switch (Command) {
  case KEYCTL_GET_KEYRING_ID:
  case KEYCTL_REVOKE:
  case KEYCTL_CHOWN:
  case KEYCTL_SETPERM:
  case KEYCTL_CLEAR:
  case KEYCTL_INVALIDATE:
  case KEYCTL_ASSUME_AUTHORITY:
  case KEYCTL_UPDATE:
  case KEYCTL_INSTANTIATE:
  case KEYCTL_INSTANTIATE_IOV:
  case KEYCTL_DESCRIBE:
  case KEYCTL_GET_SECURITY:
  case KEYCTL_PKEY_QUERY:
  case KEYCTL_WATCH_KEY:
  case KEYCTL_SET_TIMEOUT:
  case KEYCTL_RESTRICT_KEYRING: Arg2 = SignExtendGuest32(RawArg2); break;
  case KEYCTL_LINK:
  case KEYCTL_UNLINK:
    Arg2 = SignExtendGuest32(RawArg2);
    Arg3 = SignExtendGuest32(RawArg3);
    break;
  case KEYCTL_GET_PERSISTENT: Arg3 = SignExtendGuest32(RawArg3); break;
  case KEYCTL_NEGATE:
    Arg2 = SignExtendGuest32(RawArg2);
    Arg4 = SignExtendGuest32(RawArg4);
    break;
  case KEYCTL_REJECT:
    Arg2 = SignExtendGuest32(RawArg2);
    Arg5 = SignExtendGuest32(RawArg5);
    break;
  case KEYCTL_MOVE:
    Arg2 = SignExtendGuest32(RawArg2);
    Arg3 = SignExtendGuest32(RawArg3);
    Arg4 = SignExtendGuest32(RawArg4);
    break;
  case KEYCTL_SEARCH:
    Arg2 = SignExtendGuest32(RawArg2);
    Arg5 = SignExtendGuest32(RawArg5);
    break;
  default: break;
  }

  return Keyctl(Frame, static_cast<std::int32_t>(Command), Arg2, Arg3, Arg4, Arg5, GuestWordBits32);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestAddKey64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Type,
                                                                     std::uint64_t Description, std::uint64_t Payload,
                                                                     std::uint64_t PayloadLength, std::int32_t KeyringID) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return AddKey(Frame, Type, Description, Payload, PayloadLength, KeyringID);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestRequestKey64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Type,
                                                                         std::uint64_t Description, std::uint64_t CalloutInfo,
                                                                         std::int32_t DestinationKeyringID) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RequestKey(Frame, Type, Description, CalloutInfo, DestinationKeyringID);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestKeyctl64(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Command, std::uint64_t Arg2, std::uint64_t Arg3, std::uint64_t Arg4, std::uint64_t Arg5) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return Keyctl(Frame, Command, Arg2, Arg3, Arg4, Arg5);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestAddKey32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Type,
                                                                     std::uint32_t Description, std::uint32_t Payload,
                                                                     std::uint32_t PayloadLength, std::int32_t KeyringID) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return AddKey(Frame, Type, Description, Payload, PayloadLength, KeyringID, GuestWordBits32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestRequestKey32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Type,
                                                                         std::uint32_t Description, std::uint32_t CalloutInfo,
                                                                         std::int32_t DestinationKeyringID) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RequestKey(Frame, Type, Description, CalloutInfo, DestinationKeyringID, GuestWordBits32);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestKeyctl32(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Command, std::uint32_t Arg2, std::uint32_t Arg3, std::uint32_t Arg4, std::uint32_t Arg5) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return Keyctl32(Frame, Command, Arg2, Arg3, Arg4, Arg5);
}
