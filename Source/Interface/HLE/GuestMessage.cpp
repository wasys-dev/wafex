// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "FEXWasm/GuestMessage.h"
#include "GuestMessageInternal.h"

#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/GuestIOBounce.h"
#include "FEXWasm/GuestMappingSync.h"
#include "FEXWasm/HostSyscall.h"
#include "FEXWasm/UserMemory.h"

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
#include <limits>
#include <memory>
#include <new>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#ifndef SO_TIMESTAMP_OLD
#define SO_TIMESTAMP_OLD 29
#endif
#ifndef SO_TIMESTAMPNS_OLD
#define SO_TIMESTAMPNS_OLD 35
#endif
#ifndef SO_TIMESTAMPING_OLD
#define SO_TIMESTAMPING_OLD 37
#endif
#ifndef SO_TIMESTAMP_NEW
#define SO_TIMESTAMP_NEW 63
#endif
#ifndef SO_TIMESTAMPNS_NEW
#define SO_TIMESTAMPNS_NEW 64
#endif
#ifndef SO_TIMESTAMPING_NEW
#define SO_TIMESTAMPING_NEW 65
#endif

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void FEXWasmFlushDeferredHostSignalMask();
}
#endif

namespace FEXWasm::GuestMessageInternal {

void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::FEXWasmFlushDeferredHostSignalMask();
#endif
}

constexpr uint64_t GuestPageSize = 4096;
constexpr uint64_t GuestMaxRWCount = static_cast<uint64_t>(INT_MAX) & ~(GuestPageSize - 1);
constexpr uint32_t MsgCmsgCompat = 0x80000000U;
constexpr uint32_t MsgBatch = MSG_BATCH;
constexpr int32_t ScmPidfdType = 0x04;
constexpr std::size_t GuestSockaddrStorageSize = 128;
constexpr std::uint64_t Guest32AddressSpaceSize = std::uint64_t {1} << 32;
static_assert(sizeof(std::size_t) == sizeof(uint64_t));
static_assert(MsgBatch == 0x40000);

// Linux x86-64 ancillary headers have a 64-bit cmsg_len. Some libc headers
// spell this member as socklen_t and add padding, so parse the ABI bytes with
// this explicit layout instead of reading cmsghdr::cmsg_len.
struct GuestCmsghdr64 {
  uint64_t Length;
  int32_t Level;
  int32_t Type;
};
static_assert(sizeof(GuestCmsghdr64) == 16);
static_assert(offsetof(GuestCmsghdr64, Length) == 0);
static_assert(offsetof(GuestCmsghdr64, Level) == 8);
static_assert(offsetof(GuestCmsghdr64, Type) == 12);
static_assert(sizeof(cmsghdr) == sizeof(GuestCmsghdr64));
static_assert(offsetof(cmsghdr, cmsg_level) == offsetof(GuestCmsghdr64, Level));
static_assert(offsetof(cmsghdr, cmsg_type) == offsetof(GuestCmsghdr64, Type));
constexpr std::size_t KernelControlStackSize = 256;

struct RawKernelTimeVal64 {
  std::int64_t Seconds;
  std::int64_t Microseconds;
};
struct RawKernelTimeSpec64 {
  std::int64_t Seconds;
  std::int64_t Nanoseconds;
};
static_assert(sizeof(RawKernelTimeVal64) == 16);
static_assert(sizeof(RawKernelTimeSpec64) == 16);
static_assert(sizeof(struct timespec) == 16);

static_assert(sizeof(iovec) == 16);
static_assert(sizeof(sockaddr_storage) == GuestSockaddrStorageSize);

struct PreparedSendMessage {
  sockaddr_storage HostAddress {};
  alignas(uint64_t) std::array<std::byte, KernelControlStackSize> ControlStack {};
  std::array<iovec, FEX::HLE::kGuestIOVectorStackCount> StackHostIOVs {};
  std::byte DummyPayload {};
  FEX::HLE::GuestIOHeapAlloc<iovec> HostIOVsHeap {nullptr};
  iovec* HostIOVsPtr {};
  FEX::HLE::GuestIOBounceBuffer PayloadHeap {nullptr};
  std::byte* PayloadPtr {};
  std::byte* ControlHeap {};
  uint64_t GuestMessageLengthAddress {};
  bool GuestMessageLengthWritable {};

  PreparedSendMessage() = default;
  PreparedSendMessage(const PreparedSendMessage&) = delete;
  PreparedSendMessage& operator=(const PreparedSendMessage&) = delete;

  ~PreparedSendMessage() {
    std::free(ControlHeap);
  }
};

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

bool IsNumericallyValidRange(uint64_t Address, uint64_t Length) noexcept {
  return Length <= std::numeric_limits<uint64_t>::max() - Address;
}

bool IsNumericallyValidGuestRange(uint64_t Address, uint64_t Length, GuestMessageABI ABI) noexcept {
  if (!IsNumericallyValidRange(Address, Length)) {
    return false;
  }
  if (ABI == GuestMessageABI::X86_32) {
    return Address < Guest32AddressSpaceSize && Length <= Guest32AddressSpaceSize - Address;
  }
  return Address <= UINTPTR_MAX && Length <= UINTPTR_MAX - Address;
}

bool CopyFromGuestABI(void* HostBuffer, uint64_t GuestAddress, std::size_t Size, GuestMessageABI ABI) noexcept {
  if (ABI == GuestMessageABI::X86_32) {
    if (GuestAddress > UINT32_MAX || !IsNumericallyValidGuestRange(GuestAddress, Size, ABI)) {
      return false;
    }
    return CopyFromGuest(HostBuffer, GuestAddress, Size);
  }
  return CopyFromGuest(HostBuffer, GuestAddress, Size);
}

bool CopyToGuestABI(uint64_t GuestAddress, const void* HostBuffer, std::size_t Size, GuestMessageABI ABI) noexcept {
  if (ABI == GuestMessageABI::X86_32) {
    if (GuestAddress > UINT32_MAX || !IsNumericallyValidGuestRange(GuestAddress, Size, ABI)) {
      return false;
    }
    return CopyToGuest(GuestAddress, HostBuffer, Size);
  }
  return CopyToGuest(GuestAddress, HostBuffer, Size);
}

bool ValidateGuestWriteRangeABI(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size, GuestMessageABI ABI) noexcept {
  if (!IsNumericallyValidGuestRange(Address, Size, ABI)) {
    return false;
  }
  // These ABI-aware checks preflight ranges whose results are copied through
  // FEXWasmCopyToUser, which can write explicitly typed auxiliary mappings.
  // Keep pointer-only validation strict for callers that hand guest addresses
  // directly to a host syscall.
  return FEXCore::CPU::ValidateWasmCopyToGuestRange(Frame, Address, Size) == 0;
}

bool CopyFromGuest32(void* HostBuffer, std::uint32_t GuestAddress, std::size_t Size) noexcept {
  return CopyFromGuestABI(HostBuffer, GuestAddress, Size, GuestMessageABI::X86_32);
}

bool CopyToGuest32(std::uint32_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept {
  return CopyToGuestABI(GuestAddress, HostBuffer, Size, GuestMessageABI::X86_32);
}

bool ValidateGuestWriteRange32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Address, std::size_t Size) noexcept {
  return ValidateGuestWriteRangeABI(Frame, Address, Size, GuestMessageABI::X86_32);
}

int ReadGuestMsghdr(uint64_t GuestAddress, GuestMessageABI ABI, GuestMsghdr64& Normalized, GuestMsghdr32* Original32 = nullptr) noexcept {
  if (ABI == GuestMessageABI::X86_32) {
    GuestMsghdr32 Guest32 {};
    if (!CopyFromGuestABI(&Guest32, GuestAddress, sizeof(Guest32), ABI)) {
      return EFAULT;
    }
    if (Original32 != nullptr) {
      *Original32 = Guest32;
    }
    Normalized = {};
    Normalized.Name = Guest32.Name;
    Normalized.NameLength = Guest32.NameLength;
    Normalized.IOV = Guest32.IOV;
    Normalized.IOVLength = Guest32.IOVLength;
    Normalized.Control = Guest32.Control;
    Normalized.ControlLength = Guest32.ControlLength;
    Normalized.Flags = static_cast<std::uint32_t>(Guest32.Flags);
    return 0;
  }
  return CopyFromGuest(&Normalized, GuestAddress, sizeof(Normalized)) ? 0 : EFAULT;
}

int ReadGuestIOVs(uint64_t GuestAddress, uint32_t Count, GuestMessageABI ABI, GuestIOVec64* Output) noexcept {
  if (ABI == GuestMessageABI::X86_32) {
    const std::size_t Bytes = static_cast<std::size_t>(Count) * sizeof(GuestIOVec32);
    GuestIOVec32 Stack32[FEX::HLE::kGuestIOVectorStackCount];
    FEX::HLE::GuestIOHeapAlloc<GuestIOVec32> Heap32 {nullptr};
    GuestIOVec32* const Guest32 = FEX::HLE::SelectGuestIOBuffer(Count, Stack32, FEX::HLE::kGuestIOVectorStackCount, Heap32);
    if (Guest32 == nullptr) {
      return ENOMEM;
    }
    if (!CopyFromGuestABI(Guest32, GuestAddress, Bytes, ABI)) {
      return EFAULT;
    }
    for (uint32_t Index = 0; Index < Count; ++Index) {
      Output[Index] = {Guest32[Index].Base, Guest32[Index].Length};
    }
    return 0;
  }

  const std::size_t Bytes = static_cast<std::size_t>(Count) * sizeof(GuestIOVec64);
  return CopyFromGuest(Output, GuestAddress, Bytes) ? 0 : EFAULT;
}

std::size_t AlignCompatControl(std::size_t Length) noexcept {
  return (Length + sizeof(std::uint32_t) - 1) & ~(sizeof(std::uint32_t) - 1);
}

std::size_t AlignNativeControl(std::size_t Length) noexcept {
  return (Length + sizeof(std::uint64_t) - 1) & ~(sizeof(std::uint64_t) - 1);
}

bool TryAlignNativeControl(std::size_t Length, std::size_t& AlignedLength) noexcept {
  constexpr std::size_t Alignment = sizeof(std::uint64_t);
  if (Length > std::numeric_limits<std::size_t>::max() - (Alignment - 1)) {
    return false;
  }
  AlignedLength = AlignNativeControl(Length);
  return true;
}

int MeasureCompatControl(uint32_t GuestAddress, std::size_t GuestLength, std::size_t& NativeLength) noexcept {
  NativeLength = 0;
  if (GuestAddress == 0 || GuestLength < sizeof(GuestCmsghdr32)) {
    return EINVAL;
  }

  std::size_t Offset = 0;
  while (Offset < GuestLength) {
    uint32_t CmsgLength32 {};
    if (!CopyFromGuestABI(&CmsgLength32, static_cast<std::uint64_t>(GuestAddress) + Offset, sizeof(CmsgLength32), GuestMessageABI::X86_32)) {
      return EFAULT;
    }
    if (CmsgLength32 < sizeof(GuestCmsghdr32) || CmsgLength32 > GuestLength - Offset) {
      return EINVAL;
    }

    const std::size_t NativeCmsgLength = sizeof(GuestCmsghdr64) + (CmsgLength32 - sizeof(GuestCmsghdr32));
    const std::size_t NativeAlignedLength = AlignNativeControl(NativeCmsgLength);
    if (NativeAlignedLength > std::numeric_limits<std::size_t>::max() - NativeLength) {
      return EINVAL;
    }
    NativeLength += NativeAlignedLength;

    const std::size_t NextOffset = Offset + AlignCompatControl(CmsgLength32);
    if (NextOffset <= Offset || NextOffset >= GuestLength) {
      break;
    }
    Offset = NextOffset;
  }
  return NativeLength == 0 ? EINVAL : 0;
}

int ConvertCompatControlToHost(uint32_t GuestAddress, std::size_t GuestLength, std::byte* NativeControl, std::size_t NativeCapacity) noexcept {
  std::size_t GuestOffset = 0;
  std::size_t NativeOffset = 0;
  while (GuestLength - GuestOffset >= sizeof(GuestCmsghdr32)) {
    GuestCmsghdr32 GuestHeader {};
    if (!CopyFromGuestABI(&GuestHeader, static_cast<std::uint64_t>(GuestAddress) + GuestOffset, sizeof(GuestHeader), GuestMessageABI::X86_32)) {
      return EFAULT;
    }
    if (GuestHeader.Length < sizeof(GuestCmsghdr32) || GuestHeader.Length > GuestLength - GuestOffset) {
      return EINVAL;
    }

    const std::size_t PayloadLength = GuestHeader.Length - sizeof(GuestCmsghdr32);
    const std::size_t NativeCmsgLength = sizeof(GuestCmsghdr64) + PayloadLength;
    const std::size_t NativeAlignedLength = AlignNativeControl(NativeCmsgLength);
    if (NativeOffset > NativeCapacity || NativeAlignedLength > NativeCapacity - NativeOffset) {
      return EINVAL;
    }

    GuestCmsghdr64 NativeHeader {};
    NativeHeader.Length = NativeCmsgLength;
    NativeHeader.Level = GuestHeader.Level;
    NativeHeader.Type = GuestHeader.Type;
    std::memcpy(NativeControl + NativeOffset, &NativeHeader, sizeof(NativeHeader));
    if (PayloadLength != 0 && !CopyFromGuestABI(NativeControl + NativeOffset + sizeof(NativeHeader),
                                                static_cast<std::uint64_t>(GuestAddress) + GuestOffset + sizeof(GuestCmsghdr32),
                                                PayloadLength, GuestMessageABI::X86_32)) {
      return EFAULT;
    }

    NativeOffset += NativeAlignedLength;
    const std::size_t NextOffset = GuestOffset + AlignCompatControl(GuestHeader.Length);
    if (NextOffset <= GuestOffset || NextOffset >= GuestLength) {
      break;
    }
    GuestOffset = NextOffset;
  }
  return NativeOffset == NativeCapacity ? 0 : EINVAL;
}

bool CopyFromGuest(void* HostBuffer, uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || !IsNumericallyValidRange(GuestAddress, Size) || GuestAddress > UINTPTR_MAX ||
      Size > UINTPTR_MAX - GuestAddress) {
    return false;
  }
  return FEXWasmCopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(uint64_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || !IsNumericallyValidRange(GuestAddress, Size) || GuestAddress > UINTPTR_MAX ||
      Size > UINTPTR_MAX - GuestAddress) {
    return false;
  }
  return FEXWasmCopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress)), HostBuffer, Size) == 0;
}

int ValidateSocketFD(int32_t FD) noexcept {
  if (FD < 0) {
    return EBADF;
  }
  int Type {};
  socklen_t Length = sizeof(Type);
  errno = 0;
  if (::getsockopt(FD, SOL_SOCKET, SO_TYPE, &Type, &Length) < 0) {
    const int HostError = errno;
    return HostError == 0 ? EIO : HostError;
  }
  return 0;
}

int PrepareSendMessage(uint64_t GuestMsghdrAddress, GuestMessageABI ABI, GuestMMsgHdr64& HostMessage, PreparedSendMessage& Prepared,
                       uint64_t& SelectedTotalOutput, std::byte* StackPayload = nullptr, std::size_t StackPayloadCapacity = 0) {
  GuestMsghdr64 GuestMessage {};
  const int HeaderError = ReadGuestMsghdr(GuestMsghdrAddress, ABI, GuestMessage);
  if (HeaderError != 0) {
    return HeaderError;
  }

  socklen_t HostAddressLength = 0;
  sockaddr* HostAddressPointer = nullptr;
  if (GuestMessage.Name != 0) {
    if (GuestMessage.NameLength < 0) {
      return EINVAL;
    }
    HostAddressLength = static_cast<socklen_t>(std::min<std::size_t>(GuestMessage.NameLength, GuestSockaddrStorageSize));
    HostAddressPointer = reinterpret_cast<sockaddr*>(&Prepared.HostAddress);
    if (HostAddressLength != 0) {
      if (!CopyFromGuestABI(&Prepared.HostAddress, GuestMessage.Name, HostAddressLength, ABI)) {
        return EFAULT;
      }
    }
  }

  if (GuestMessage.IOVLength > GuestIovMax) {
    return ABI == GuestMessageABI::X86_32 ? EMSGSIZE : EINVAL;
  }
  const uint32_t IOVCount = static_cast<uint32_t>(GuestMessage.IOVLength);

  GuestIOVec64 StackGuestIOVs[FEX::HLE::kGuestIOVectorStackCount];
  GuestIOVectorEntry StackEntries[FEX::HLE::kGuestIOVectorStackCount];
  FEX::HLE::GuestIOHeapAlloc<GuestIOVec64> GuestIOVsHeap {nullptr};
  FEX::HLE::GuestIOHeapAlloc<GuestIOVectorEntry> EntriesHeap {nullptr};
  GuestIOVec64* GuestIOVs = nullptr;
  GuestIOVectorEntry* Entries = nullptr;
  if (IOVCount != 0) {
    GuestIOVs = FEX::HLE::SelectGuestIOBuffer(IOVCount, StackGuestIOVs, FEX::HLE::kGuestIOVectorStackCount, GuestIOVsHeap);
    Entries = FEX::HLE::SelectGuestIOBuffer(IOVCount, StackEntries, FEX::HLE::kGuestIOVectorStackCount, EntriesHeap);
    Prepared.HostIOVsPtr = FEX::HLE::SelectGuestIOBuffer(
      IOVCount, Prepared.StackHostIOVs.data(), Prepared.StackHostIOVs.size(), Prepared.HostIOVsHeap);
    if (!GuestIOVs || !Entries || !Prepared.HostIOVsPtr) {
      return ENOMEM;
    }
    const int IOVError = ReadGuestIOVs(GuestMessage.IOV, IOVCount, ABI, GuestIOVs);
    if (IOVError != 0) {
      return IOVError;
    }
  }

  // Linux validates each full iovec address/length, then caps the running
  // transfer length in descriptor order to MAX_RW_COUNT.
  uint64_t SelectedTotal = 0;
  for (uint32_t Index = 0; Index < IOVCount; ++Index) {
    const GuestIOVec64 GuestIOV = GuestIOVs[Index];
    if (std::bit_cast<int64_t>(GuestIOV.Length) < 0) {
      return EINVAL;
    }
    if (!IsNumericallyValidGuestRange(GuestIOV.Base, GuestIOV.Length, ABI)) {
      return EFAULT;
    }

    const uint64_t Remaining = GuestMaxRWCount - SelectedTotal;
    const uint64_t SelectedLength = std::min(GuestIOV.Length, Remaining);
    Entries[Index] = {GuestIOV.Base, static_cast<std::size_t>(SelectedLength)};
    SelectedTotal += SelectedLength;
  }
  SelectedTotalOutput = SelectedTotal;

  // ____sys_sendmsg rejects an oversized control buffer after importing the
  // iovecs but before copying the ancillary bytes.
  if (GuestMessage.ControlLength > INT_MAX) {
    return ENOBUFS;
  }

  std::byte* HostControl = nullptr;
  const std::size_t ControlLength = static_cast<std::size_t>(GuestMessage.ControlLength);
  std::size_t NativeControlLength = ControlLength;
  if (ControlLength != 0) {
    NativeControlLength = ControlLength;
    if (ABI == GuestMessageABI::X86_32) {
      const int ControlError = MeasureCompatControl(static_cast<uint32_t>(GuestMessage.Control), ControlLength, NativeControlLength);
      if (ControlError != 0) {
        return ControlError;
      }
    }

    if (NativeControlLength <= Prepared.ControlStack.size()) {
      HostControl = Prepared.ControlStack.data();
    } else {
      Prepared.ControlHeap = static_cast<std::byte*>(std::malloc(NativeControlLength));
      if (Prepared.ControlHeap == nullptr) {
        // Linux reports ENOBUFS when its per-socket control buffer allocation
        // fails in ____sys_sendmsg.
        return ABI == GuestMessageABI::X86_32 ? ENOMEM : ENOBUFS;
      }
      HostControl = Prepared.ControlHeap;
    }
    if (ABI == GuestMessageABI::X86_32) {
      const int ConvertError =
        ConvertCompatControlToHost(static_cast<uint32_t>(GuestMessage.Control), ControlLength, HostControl, NativeControlLength);
      if (ConvertError != 0) {
        return ConvertError;
      }
    } else if (!CopyFromGuest(HostControl, GuestMessage.Control, ControlLength)) {
      return EFAULT;
    }
  }

  const std::size_t PayloadSize = static_cast<std::size_t>(SelectedTotal);
  Prepared.PayloadPtr = FEX::HLE::SelectGuestIOBounceBuffer(
    PayloadSize, &Prepared.DummyPayload, StackPayload, StackPayloadCapacity, Prepared.PayloadHeap);
  if (Prepared.PayloadPtr == nullptr) {
    return ENOMEM;
  }
  std::byte* PayloadBase = Prepared.PayloadPtr;

  std::size_t PayloadOffset = 0;
  for (uint32_t Index = 0; Index < IOVCount; ++Index) {
    const auto& Entry = Entries[Index];
    Prepared.HostIOVsPtr[Index].iov_base = PayloadBase + PayloadOffset;
    Prepared.HostIOVsPtr[Index].iov_len = Entry.SelectedLength;
    PayloadOffset += Entry.SelectedLength;
  }

  // Snapshot all input payload before the potentially blocking host syscall.
  // The control buffer is copied first, matching the kernel sendmsg import path.
  PayloadOffset = 0;
  for (uint32_t Index = 0; Index < IOVCount; ++Index) {
    const auto& Entry = Entries[Index];
    if (Entry.SelectedLength != 0) {
      if (!CopyFromGuestABI(PayloadBase + PayloadOffset, Entry.Base, Entry.SelectedLength, ABI)) {
        return EFAULT;
      }
      PayloadOffset += Entry.SelectedLength;
    }
  }

  HostMessage = {};
  HostMessage.Header.Name = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(HostAddressPointer));
  HostMessage.Header.NameLength = HostAddressLength;
  HostMessage.Header.IOV = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IOVCount == 0 ? nullptr : Prepared.HostIOVsPtr));
  HostMessage.Header.IOVLength = IOVCount;
  HostMessage.Header.Control = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(HostControl));
  HostMessage.Header.ControlLength = NativeControlLength;
  HostMessage.Header.Flags = 0;
  return 0;
}

uint64_t SendMessage(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMsghdrAddress, int32_t Flags, GuestMessageABI ABI) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (ABI == GuestMessageABI::X86_64 && (static_cast<uint32_t>(Flags) & MsgCmsgCompat) != 0) {
    // The x86-64 sendmsg syscall rejects the private compat-cmsg flag before
    // looking up the descriptor.
    return ErrorResult(EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  PreparedSendMessage Prepared;
  std::byte StackPayload[FEX::HLE::kGuestIOStackBounceSize];
  GuestMMsgHdr64 HostMessage {};
  uint64_t SelectedTotal {};
  const int PrepareError =
    PrepareSendMessage(GuestMsghdrAddress, ABI, HostMessage, Prepared, SelectedTotal, StackPayload, sizeof(StackPayload));
  if (PrepareError != 0) {
    const int SocketError = ValidateSocketFD(FD);
    return ErrorResult(SocketError != 0 ? SocketError : PrepareError);
  }

  // The SDK libc msghdr stores iovlen/controllen in 32-bit C fields even
  // though the wasm64 kernel ABI uses 64-bit fields. Pass an explicit x64
  // user_msghdr to the real Linux syscall instead of that lossy wrapper.
  const int32_t HostFlags = ABI == GuestMessageABI::X86_32 ? static_cast<int32_t>(static_cast<uint32_t>(Flags) & ~MsgCmsgCompat) : Flags;
  FEXWasmSyncSharedMappingsForIpcSend(Frame);
  errno = 0;
  const long Result =
    FEXWasm::HostSyscall(SYS_sendmsg, static_cast<long>(FD), static_cast<long>(reinterpret_cast<uintptr_t>(&HostMessage.Header)),
                         static_cast<long>(HostFlags));
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (static_cast<uint64_t>(Result) > SelectedTotal) {
    return ErrorResult(EIO);
  }
  return static_cast<uint64_t>(Result);
}

void CloseReceivedDescriptors(const std::byte* Control, std::size_t ControlLength) noexcept {
  if (Control == nullptr) {
    return;
  }

  constexpr std::size_t HeaderSize = sizeof(GuestCmsghdr64);
  std::size_t Offset = 0;
  while (Offset <= ControlLength && ControlLength - Offset >= HeaderSize) {
    GuestCmsghdr64 Header {};
    std::memcpy(&Header, Control + Offset, sizeof(Header));
    if (Header.Length < HeaderSize || Header.Length > ControlLength - Offset) {
      break;
    }

    bool CarriesDescriptors = Header.Level == SOL_SOCKET && Header.Type == SCM_RIGHTS;
    CarriesDescriptors |= Header.Level == SOL_SOCKET && Header.Type == ScmPidfdType;
#ifdef SCM_PIDFD_THREAD
    CarriesDescriptors |= Header.Level == SOL_SOCKET && Header.Type == SCM_PIDFD_THREAD;
#endif
    if (CarriesDescriptors) {
      const std::size_t PayloadBytes = static_cast<std::size_t>(Header.Length - HeaderSize);
      for (std::size_t DataOffset = 0; DataOffset + sizeof(int32_t) <= PayloadBytes; DataOffset += sizeof(int32_t)) {
        int32_t ReceivedFD {};
        std::memcpy(&ReceivedFD, Control + Offset + HeaderSize + DataOffset, sizeof(ReceivedFD));
        if (ReceivedFD >= 0) {
          (void)::close(ReceivedFD);
        }
      }
    }

    const std::size_t MessageLength = static_cast<std::size_t>(Header.Length);
    if (MessageLength > std::numeric_limits<std::size_t>::max() - (sizeof(uint64_t) - 1)) {
      break;
    }
    const std::size_t AlignedLength = (MessageLength + sizeof(uint64_t) - 1) & ~(sizeof(uint64_t) - 1);
    if (AlignedLength > ControlLength - Offset) {
      break;
    }
    Offset += AlignedLength;
  }
}

struct TranslatedCompatPayload {
  const std::byte* Data {};
  std::size_t Length {};
  std::array<std::byte, 48> Storage {};
};

bool TranslateCompatTimestamp(const GuestCmsghdr64& Header, const std::byte* Payload, std::size_t PayloadLength,
                              TranslatedCompatPayload& Translated) noexcept {
  Translated.Data = Payload;
  Translated.Length = PayloadLength;
  if (Header.Level != SOL_SOCKET) {
    return true;
  }

  if (Header.Type == SO_TIMESTAMP_OLD) {
    if (PayloadLength < sizeof(RawKernelTimeVal64)) {
      return false;
    }
    RawKernelTimeVal64 Value {};
    std::memcpy(&Value, Payload, sizeof(Value));
    const GuestTimeVal32 GuestValue {static_cast<std::int32_t>(Value.Seconds), static_cast<std::int32_t>(Value.Microseconds)};
    std::memcpy(Translated.Storage.data(), &GuestValue, sizeof(GuestValue));
    Translated.Data = Translated.Storage.data();
    Translated.Length = sizeof(GuestValue);
    return true;
  }

  if (Header.Type == SO_TIMESTAMPNS_OLD || Header.Type == SO_TIMESTAMPING_OLD) {
    const std::size_t Count = Header.Type == SO_TIMESTAMPNS_OLD ? 1 : 3;
    if (PayloadLength < Count * sizeof(RawKernelTimeSpec64)) {
      return false;
    }
    for (std::size_t Index = 0; Index < Count; ++Index) {
      RawKernelTimeSpec64 Value {};
      std::memcpy(&Value, Payload + Index * sizeof(Value), sizeof(Value));
      const GuestTimeSpec32 GuestValue {static_cast<std::int32_t>(Value.Seconds), static_cast<std::int32_t>(Value.Nanoseconds)};
      std::memcpy(Translated.Storage.data() + Index * sizeof(GuestValue), &GuestValue, sizeof(GuestValue));
    }
    Translated.Data = Translated.Storage.data();
    Translated.Length = Count * sizeof(GuestTimeSpec32);
  }
  // NEW timestamp CMSGs use 64-bit time fields on both x86 ABIs. Other
  // payloads follow Linux's compat implementation and are copied as bytes.
  return true;
}

int ConvertHostControlToCompat(PreparedReceiveMessage& Prepared, std::size_t ReturnedControlLength) noexcept {
  Prepared.GuestControlUsed = 0;
  if (ReturnedControlLength == 0) {
    return 0;
  }
  if (Prepared.ControlPtr == nullptr || ReturnedControlLength > Prepared.ControlCapacity) {
    return EIO;
  }

  std::size_t HostOffset = 0;
  std::size_t GuestOffset = 0;
  bool GuestOutputTruncated = false;
  while (HostOffset < ReturnedControlLength) {
    if (ReturnedControlLength - HostOffset < sizeof(GuestCmsghdr64)) {
      return EIO;
    }
    GuestCmsghdr64 Header {};
    std::memcpy(&Header, Prepared.ControlPtr + HostOffset, sizeof(Header));
    if (Header.Length < sizeof(Header) || Header.Length > ReturnedControlLength - HostOffset) {
      return EIO;
    }

    const std::size_t HostPayloadLength = static_cast<std::size_t>(Header.Length - sizeof(Header));
    TranslatedCompatPayload Translated {};
    if (!TranslateCompatTimestamp(Header, Prepared.ControlPtr + HostOffset + sizeof(Header), HostPayloadLength, Translated)) {
      return EIO;
    }

    if (!GuestOutputTruncated) {
      const std::size_t GuestRemaining = Prepared.GuestControlCapacity - GuestOffset;
      const bool IsRights = Header.Level == SOL_SOCKET && Header.Type == SCM_RIGHTS;
      if (IsRights) {
        const std::size_t DescriptorCount = HostPayloadLength / sizeof(std::int32_t);
        if (GuestRemaining < sizeof(GuestCmsghdr32)) {
          Prepared.HostMessage.Flags |= MSG_CTRUNC;
          GuestOutputTruncated = true;
        } else {
          const std::size_t DescriptorCapacity = (GuestRemaining - sizeof(GuestCmsghdr32)) / sizeof(std::int32_t);
          const std::size_t CopiedDescriptors = std::min(DescriptorCount, DescriptorCapacity);
          if (CopiedDescriptors != 0) {
            const std::size_t CopiedPayloadLength = CopiedDescriptors * sizeof(std::int32_t);
            const GuestCmsghdr32 GuestHeader {static_cast<std::uint32_t>(sizeof(GuestCmsghdr32) + CopiedPayloadLength), Header.Level, Header.Type};
            std::memcpy(Prepared.GuestControlPtr + GuestOffset, &GuestHeader, sizeof(GuestHeader));
            std::memcpy(Prepared.GuestControlPtr + GuestOffset + sizeof(GuestHeader),
                        Prepared.ControlPtr + HostOffset + sizeof(Header), CopiedPayloadLength);
            const std::size_t GuestConsumed = AlignCompatControl(sizeof(GuestCmsghdr32) + CopiedPayloadLength);
            GuestOffset += GuestConsumed;
          }
          if (CopiedDescriptors != DescriptorCount) {
            Prepared.HostMessage.Flags |= MSG_CTRUNC;
            if (CopiedDescriptors != 0 || GuestRemaining < sizeof(GuestCmsghdr32)) {
              GuestOutputTruncated = true;
            }
          }
        }
      } else if (GuestRemaining < sizeof(GuestCmsghdr32)) {
        Prepared.HostMessage.Flags |= MSG_CTRUNC;
        GuestOutputTruncated = true;
      } else {
        const std::size_t FullGuestLength = sizeof(GuestCmsghdr32) + Translated.Length;
        const std::size_t CopyPayloadLength = std::min(Translated.Length, GuestRemaining - sizeof(GuestCmsghdr32));
        const GuestCmsghdr32 GuestHeader {static_cast<std::uint32_t>(sizeof(GuestCmsghdr32) + CopyPayloadLength), Header.Level, Header.Type};
        std::memcpy(Prepared.GuestControlPtr + GuestOffset, &GuestHeader, sizeof(GuestHeader));
        if (CopyPayloadLength != 0) {
          std::memcpy(Prepared.GuestControlPtr + GuestOffset + sizeof(GuestHeader), Translated.Data, CopyPayloadLength);
        }

        const std::size_t FullAlignedLength = AlignCompatControl(FullGuestLength);
        const std::size_t GuestConsumed = std::min(FullAlignedLength, GuestRemaining);
        GuestOffset += GuestConsumed;
        if (CopyPayloadLength != Translated.Length || GuestConsumed != FullAlignedLength) {
          Prepared.HostMessage.Flags |= MSG_CTRUNC;
          GuestOutputTruncated = true;
        }
      }
    }

    const std::size_t HostRemaining = ReturnedControlLength - HostOffset;
    if (Header.Length == HostRemaining) {
      HostOffset = ReturnedControlLength;
    } else {
      std::size_t HostAlignedLength {};
      if (!TryAlignNativeControl(static_cast<std::size_t>(Header.Length), HostAlignedLength) || HostAlignedLength > HostRemaining) {
        return EIO;
      }
      HostOffset += HostAlignedLength;
    }
  }
  Prepared.GuestControlUsed = GuestOffset;
  return 0;
}

void CloseUnpublishedCompatDescriptors(const PreparedReceiveMessage& Prepared, std::size_t ReturnedControlLength) noexcept {
  if (Prepared.ControlPtr == nullptr) {
    return;
  }
  std::size_t HostOffset = 0;
  std::size_t GuestOffset = 0;
  bool OutputStopped = false;
  while (HostOffset < ReturnedControlLength && ReturnedControlLength - HostOffset >= sizeof(GuestCmsghdr64)) {
    GuestCmsghdr64 Header {};
    std::memcpy(&Header, Prepared.ControlPtr + HostOffset, sizeof(Header));
    if (Header.Length < sizeof(Header) || Header.Length > ReturnedControlLength - HostOffset) {
      return;
    }

    TranslatedCompatPayload Translated {};
    const std::size_t HostPayloadLength = static_cast<std::size_t>(Header.Length - sizeof(Header));
    if (!TranslateCompatTimestamp(Header, Prepared.ControlPtr + HostOffset + sizeof(Header), HostPayloadLength, Translated)) {
      return;
    }

    std::size_t PublishedPayloadLength = 0;
    const bool IsRights = Header.Level == SOL_SOCKET && Header.Type == SCM_RIGHTS;
    if (!OutputStopped) {
      const std::size_t GuestRemaining = Prepared.GuestControlCapacity - GuestOffset;
      if (IsRights) {
        if (GuestRemaining < sizeof(GuestCmsghdr32)) {
          OutputStopped = true;
        } else {
          const std::size_t DescriptorCount = HostPayloadLength / sizeof(std::int32_t);
          const std::size_t DescriptorCapacity = (GuestRemaining - sizeof(GuestCmsghdr32)) / sizeof(std::int32_t);
          const std::size_t PublishedDescriptors = std::min(DescriptorCount, DescriptorCapacity);
          PublishedPayloadLength = PublishedDescriptors * sizeof(std::int32_t);
          if (PublishedDescriptors != 0) {
            const std::size_t GuestConsumed = AlignCompatControl(sizeof(GuestCmsghdr32) + PublishedPayloadLength);
            GuestOffset += GuestConsumed;
          }
          if (PublishedDescriptors != DescriptorCount && (PublishedDescriptors != 0 || GuestRemaining < sizeof(GuestCmsghdr32))) {
            OutputStopped = true;
          }
        }
      } else if (GuestRemaining < sizeof(GuestCmsghdr32)) {
        OutputStopped = true;
      } else {
        PublishedPayloadLength = std::min(Translated.Length, GuestRemaining - sizeof(GuestCmsghdr32));
        const std::size_t FullAlignedLength = AlignCompatControl(sizeof(GuestCmsghdr32) + Translated.Length);
        const std::size_t GuestConsumed = std::min(FullAlignedLength, GuestRemaining);
        GuestOffset += GuestConsumed;
        if (PublishedPayloadLength != Translated.Length || GuestConsumed != FullAlignedLength) {
          OutputStopped = true;
        }
      }
    }

    const bool HasFDs = Header.Level == SOL_SOCKET && (Header.Type == SCM_RIGHTS || Header.Type == ScmPidfdType
#ifdef SCM_PIDFD_THREAD
                                                       || Header.Type == SCM_PIDFD_THREAD
#endif
                                                      );
    if (HasFDs) {
      const std::size_t DescriptorCount = HostPayloadLength / sizeof(std::int32_t);
      const std::byte* HostPayload = Prepared.ControlPtr + HostOffset + sizeof(Header);
      for (std::size_t Index = 0; Index < DescriptorCount; ++Index) {
        if ((Index + 1) * sizeof(std::int32_t) <= PublishedPayloadLength) {
          continue;
        }
        std::int32_t Descriptor {};
        std::memcpy(&Descriptor, HostPayload + Index * sizeof(Descriptor), sizeof(Descriptor));
        if (Descriptor >= 0) {
          (void)::close(Descriptor);
        }
      }
    }

    const std::size_t HostRemaining = ReturnedControlLength - HostOffset;
    if (Header.Length == HostRemaining) {
      break;
    }
    std::size_t HostAlignedLength {};
    if (!TryAlignNativeControl(static_cast<std::size_t>(Header.Length), HostAlignedLength) || HostAlignedLength > HostRemaining) {
      return;
    }
    HostOffset += HostAlignedLength;
  }
}

PreparedReceiveMessage::~PreparedReceiveMessage() {
  if (!Received || ControlPublished) {
    return;
  }
  const std::size_t ReturnedControlLength = static_cast<std::size_t>(HostMessage.ControlLength);
  CloseReceivedDescriptors(ControlPtr, std::min(ReturnedControlLength, ControlCapacity));
}

int PrepareReceiveMessage(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestMsghdrAddress, PreparedReceiveMessage& Prepared,
                          GuestMessageABI ABI) noexcept {
  Prepared.GuestMsghdrAddress = GuestMsghdrAddress;
  Prepared.ABI = ABI;
  const int HeaderError =
    ReadGuestMsghdr(GuestMsghdrAddress, ABI, Prepared.GuestMessage, ABI == GuestMessageABI::X86_32 ? &Prepared.GuestMessage32 : nullptr);
  if (HeaderError != 0) {
    return HeaderError;
  }

  if (Prepared.GuestMessage.Name != 0) {
    if (Prepared.GuestMessage.NameLength < 0) {
      return EINVAL;
    }
    Prepared.GuestNameCapacity = Prepared.GuestMessage.NameLength;
  }

  if (Prepared.GuestMessage.IOVLength > GuestIovMax) {
    return ABI == GuestMessageABI::X86_32 ? EMSGSIZE : EINVAL;
  }
  Prepared.IOVCount = static_cast<uint32_t>(Prepared.GuestMessage.IOVLength);

  GuestIOVec64 StackGuestIOVs[FEX::HLE::kGuestIOVectorStackCount];
  FEX::HLE::GuestIOHeapAlloc<GuestIOVec64> GuestIOVsHeap {nullptr};
  GuestIOVec64* GuestIOVs = nullptr;
  if (Prepared.IOVCount != 0) {
    GuestIOVs = FEX::HLE::SelectGuestIOBuffer(Prepared.IOVCount, StackGuestIOVs, FEX::HLE::kGuestIOVectorStackCount, GuestIOVsHeap);
    Prepared.EntriesPtr = FEX::HLE::SelectGuestIOBuffer(
      Prepared.IOVCount, Prepared.StackEntries.data(), Prepared.StackEntries.size(), Prepared.Entries);
    Prepared.HostIOVsPtr = FEX::HLE::SelectGuestIOBuffer(
      Prepared.IOVCount, Prepared.StackHostIOVs.data(), Prepared.StackHostIOVs.size(), Prepared.HostIOVs);
    if (!GuestIOVs || !Prepared.EntriesPtr || !Prepared.HostIOVsPtr) {
      return ENOMEM;
    }
    const int IOVError = ReadGuestIOVs(Prepared.GuestMessage.IOV, Prepared.IOVCount, ABI, GuestIOVs);
    if (IOVError != 0) {
      return IOVError;
    }
  }

  for (uint32_t Index = 0; Index < Prepared.IOVCount; ++Index) {
    const GuestIOVec64 GuestIOV = GuestIOVs[Index];
    if (std::bit_cast<int64_t>(GuestIOV.Length) < 0) {
      return EINVAL;
    }
    if (!IsNumericallyValidGuestRange(GuestIOV.Base, GuestIOV.Length, ABI)) {
      return EFAULT;
    }

    const uint64_t Remaining = GuestMaxRWCount - Prepared.SelectedTotal;
    const uint64_t SelectedLength = std::min(GuestIOV.Length, Remaining);
    Prepared.EntriesPtr[Index] = {GuestIOV.Base, static_cast<std::size_t>(SelectedLength)};
    Prepared.SelectedTotal += SelectedLength;
  }

  // Linux writes these header fields after receiving data. Record known
  // copyout faults so recvmmsg can stop its host batch after this datagram,
  // while preserving the receive-before-copyout order for this message.
  const auto PreflightHeaderOutput = [&](std::size_t Offset, std::size_t Size) {
    return ValidateGuestWriteRangeABI(Frame, GuestMsghdrAddress + Offset, Size, ABI);
  };
  const std::size_t ControlLengthOffset =
    ABI == GuestMessageABI::X86_32 ? offsetof(GuestMsghdr32, ControlLength) : offsetof(GuestMsghdr64, ControlLength);
  const std::size_t ControlLengthSize = ABI == GuestMessageABI::X86_32 ? sizeof(std::uint32_t) : sizeof(std::uint64_t);
  const std::size_t FlagsOffset = ABI == GuestMessageABI::X86_32 ? offsetof(GuestMsghdr32, Flags) : offsetof(GuestMsghdr64, Flags);
  const std::size_t NameLengthOffset = ABI == GuestMessageABI::X86_32 ? offsetof(GuestMsghdr32, NameLength) : offsetof(GuestMsghdr64, NameLength);
  Prepared.HeaderOutputWritable =
    PreflightHeaderOutput(ControlLengthOffset, ControlLengthSize) && PreflightHeaderOutput(FlagsOffset, sizeof(std::uint32_t)) &&
    (Prepared.GuestMessage.Name == 0 || PreflightHeaderOutput(NameLengthOffset, sizeof(std::uint32_t)));
  for (uint32_t Index = 0; Index < Prepared.IOVCount; ++Index) {
    const auto& Entry = Prepared.EntriesPtr[Index];
    if (!ValidateGuestWriteRangeABI(Frame, Entry.Base, Entry.SelectedLength, ABI)) {
      return EFAULT;
    }
  }

  const std::size_t PayloadSize = static_cast<std::size_t>(Prepared.SelectedTotal);
  Prepared.PayloadPtr = FEX::HLE::SelectGuestIOBounceBuffer(
    PayloadSize, &Prepared.DummyPayload, Prepared.StackPayload.data(), Prepared.StackPayload.size(), Prepared.Payload);
  if (!Prepared.PayloadPtr) {
    return ENOMEM;
  }
  std::byte* PayloadBase = Prepared.PayloadPtr;

  std::size_t PayloadOffset = 0;
  for (uint32_t Index = 0; Index < Prepared.IOVCount; ++Index) {
    const auto& Entry = Prepared.EntriesPtr[Index];
    Prepared.HostIOVsPtr[Index].iov_base = PayloadBase + PayloadOffset;
    Prepared.HostIOVsPtr[Index].iov_len = Entry.SelectedLength;
    PayloadOffset += Entry.SelectedLength;
  }

  Prepared.GuestControlCapacity = static_cast<std::size_t>(Prepared.GuestMessage.ControlLength);
  if (ABI == GuestMessageABI::X86_32 && Prepared.GuestMessage.Control == 0) {
    // Linux compat's put_cmsg_compat sees a null control pointer as no output
    // capacity, even when msg_controllen was nonzero.
    Prepared.GuestControlCapacity = 0;
  }
  Prepared.ControlCapacity = Prepared.GuestControlCapacity;
  if (ABI == GuestMessageABI::X86_32 && Prepared.ControlCapacity != 0) {
    if (Prepared.ControlCapacity > std::numeric_limits<std::size_t>::max() / 2) {
      return ENOMEM;
    }
    // Compat cmsg headers are 12-byte/alignment-4 records, while the host
    // kernel uses 16-byte/alignment-8 records. Two times the guest capacity
    // covers the worst header/alignment expansion before conversion.
    Prepared.ControlCapacity *= 2;
  }
  if (Prepared.ControlCapacity != 0) {
    if (Prepared.ControlCapacity <= Prepared.StackControl.size()) {
      Prepared.ControlPtr = Prepared.StackControl.data();
    } else {
      Prepared.Control.reset(static_cast<std::byte*>(std::malloc(Prepared.ControlCapacity)));
      if (!Prepared.Control) {
        return ENOMEM;
      }
      Prepared.ControlPtr = Prepared.Control.get();
    }
    // The kernel writes only complete cmsghdr records and may leave alignment
    // bytes untouched. Never copy stale host heap bytes back as guest control
    // padding.
    std::memset(Prepared.ControlPtr, 0, Prepared.ControlCapacity);
  }

  if (ABI == GuestMessageABI::X86_32 && Prepared.GuestControlCapacity != 0) {
    if (Prepared.GuestControlCapacity <= Prepared.StackGuestControl.size()) {
      Prepared.GuestControlPtr = Prepared.StackGuestControl.data();
    } else {
      Prepared.GuestControl.reset(static_cast<std::byte*>(std::malloc(Prepared.GuestControlCapacity)));
      if (!Prepared.GuestControl) {
        return ENOMEM;
      }
      Prepared.GuestControlPtr = Prepared.GuestControl.get();
    }
    std::memset(Prepared.GuestControlPtr, 0, Prepared.GuestControlCapacity);
  }

  Prepared.HostMessage = {};
  Prepared.HostMessage.Name = Prepared.GuestMessage.Name == 0 ? 0 : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&Prepared.HostAddress));
  Prepared.HostMessage.NameLength = Prepared.GuestMessage.Name == 0 ?
                                      0 :
                                      static_cast<std::int32_t>(std::min<std::size_t>(Prepared.GuestNameCapacity, sizeof(Prepared.HostAddress)));
  Prepared.HostMessage.IOV = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Prepared.IOVCount == 0 ? nullptr : Prepared.HostIOVsPtr));
  Prepared.HostMessage.IOVLength = Prepared.IOVCount;
  Prepared.HostMessage.Control = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Prepared.ControlPtr));
  Prepared.HostMessage.ControlLength = Prepared.ControlCapacity;
  Prepared.HostMessage.Flags = 0;
  return 0;
}

bool FinishReceiveMessage(FEXCore::Core::CpuStateFrame* Frame, PreparedReceiveMessage& Prepared, uint64_t ReceivedLength, int32_t Flags,
                          int& Error) noexcept {
  (void)Frame;
  Error = 0;
  const std::size_t ReturnedControlLength = static_cast<std::size_t>(Prepared.HostMessage.ControlLength);
  if (Prepared.HostMessage.NameLength < 0 || static_cast<uint32_t>(Prepared.HostMessage.NameLength) > sizeof(Prepared.HostAddress) ||
      ReturnedControlLength > Prepared.ControlCapacity) {
    Error = EIO;
    return false;
  }

  if (ReceivedLength > Prepared.SelectedTotal && (static_cast<uint32_t>(Flags) & MSG_TRUNC) == 0) {
    Error = EIO;
    return false;
  }

  if (Prepared.ABI == GuestMessageABI::X86_32) {
    Error = ConvertHostControlToCompat(Prepared, ReturnedControlLength);
    if (Error != 0) {
      return false;
    }
  }

  uint64_t BytesRemaining = std::min<uint64_t>(ReceivedLength, Prepared.SelectedTotal);
  std::size_t PayloadOffset = 0;
  for (uint32_t Index = 0; Index < Prepared.IOVCount && BytesRemaining != 0; ++Index) {
    const auto& Entry = Prepared.EntriesPtr[Index];
    const std::size_t CopyLength = static_cast<std::size_t>(std::min<uint64_t>(BytesRemaining, Entry.SelectedLength));
    if (CopyLength != 0 && !CopyToGuest(Entry.Base, Prepared.PayloadPtr + PayloadOffset, CopyLength)) {
      Error = EFAULT;
      return false;
    }
    BytesRemaining -= CopyLength;
    PayloadOffset += Entry.SelectedLength;
  }

  const std::byte* GuestControlData = Prepared.ABI == GuestMessageABI::X86_32 ? Prepared.GuestControlPtr : Prepared.ControlPtr;
  const std::size_t GuestControlLength = Prepared.ABI == GuestMessageABI::X86_32 ? Prepared.GuestControlUsed : ReturnedControlLength;
  if (!CopyToGuestABI(Prepared.GuestMessage.Control, GuestControlData, GuestControlLength, Prepared.ABI)) {
    Error = EFAULT;
    return false;
  }
  Prepared.ControlPublished = true;
  if (Prepared.ABI == GuestMessageABI::X86_32) {
    CloseUnpublishedCompatDescriptors(Prepared, ReturnedControlLength);
  }

  if (Prepared.GuestMessage.Name != 0) {
    const uint32_t ActualNameLength = static_cast<uint32_t>(Prepared.HostMessage.NameLength);
    const std::size_t NameLengthOffset =
      Prepared.ABI == GuestMessageABI::X86_32 ? offsetof(GuestMsghdr32, NameLength) : offsetof(GuestMsghdr64, NameLength);
    if (!CopyToGuestABI(Prepared.GuestMsghdrAddress + NameLengthOffset, &ActualNameLength, sizeof(ActualNameLength), Prepared.ABI)) {
      Error = EFAULT;
      return false;
    }
    const std::size_t NameBytes = std::min<std::size_t>(static_cast<std::size_t>(Prepared.GuestNameCapacity), Prepared.HostMessage.NameLength);
    if (!CopyToGuestABI(Prepared.GuestMessage.Name, &Prepared.HostAddress, NameBytes, Prepared.ABI)) {
      Error = EFAULT;
      return false;
    }
  }

  const uint32_t ReturnedFlags = Prepared.HostMessage.Flags & ~MsgCmsgCompat;
  const std::size_t FlagsOffset = Prepared.ABI == GuestMessageABI::X86_32 ? offsetof(GuestMsghdr32, Flags) : offsetof(GuestMsghdr64, Flags);
  if (!CopyToGuestABI(Prepared.GuestMsghdrAddress + FlagsOffset, &ReturnedFlags, sizeof(ReturnedFlags), Prepared.ABI)) {
    Error = EFAULT;
    return false;
  }
  const std::size_t ControlLengthOffset =
    Prepared.ABI == GuestMessageABI::X86_32 ? offsetof(GuestMsghdr32, ControlLength) : offsetof(GuestMsghdr64, ControlLength);
  const std::size_t ControlLengthSize = Prepared.ABI == GuestMessageABI::X86_32 ? sizeof(std::uint32_t) : sizeof(std::uint64_t);
  bool ControlLengthCopied = false;
  if (Prepared.ABI == GuestMessageABI::X86_32) {
    const std::uint32_t GuestReturnedControlLength = static_cast<std::uint32_t>(Prepared.GuestControlUsed);
    ControlLengthCopied =
      CopyToGuestABI(Prepared.GuestMsghdrAddress + ControlLengthOffset, &GuestReturnedControlLength, ControlLengthSize, Prepared.ABI);
  } else {
    const std::uint64_t GuestReturnedControlLength = ReturnedControlLength;
    ControlLengthCopied =
      CopyToGuestABI(Prepared.GuestMsghdrAddress + ControlLengthOffset, &GuestReturnedControlLength, ControlLengthSize, Prepared.ABI);
  }
  if (!ControlLengthCopied) {
    Error = EFAULT;
    return false;
  }
  return true;
}

uint64_t ReceiveMessage(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMsghdrAddress, int32_t Flags, GuestMessageABI ABI) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (ABI == GuestMessageABI::X86_64 && (static_cast<uint32_t>(Flags) & MsgCmsgCompat) != 0) {
    // The x86-64 recvmsg syscall rejects the private compat-cmsg flag before
    // looking up the descriptor.
    return ErrorResult(EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  PreparedReceiveMessage Prepared;
  const int PrepareError = PrepareReceiveMessage(Frame, GuestMsghdrAddress, Prepared, ABI);
  if (PrepareError != 0) {
    const int SocketError = ValidateSocketFD(FD);
    return ErrorResult(SocketError != 0 ? SocketError : PrepareError);
  }

  // Keep the kernel ABI's full-width input capacities and returned lengths;
  // the SDK libc wrapper narrows these fields and rewrites ancillary data.
  const int32_t HostFlags = ABI == GuestMessageABI::X86_32 ? static_cast<int32_t>(static_cast<uint32_t>(Flags) & ~MsgCmsgCompat) : Flags;
  if ((static_cast<uint32_t>(HostFlags) & MSG_DONTWAIT) == 0) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  const long Result =
    FEXWasm::HostSyscall(SYS_recvmsg, static_cast<long>(FD), static_cast<long>(reinterpret_cast<uintptr_t>(&Prepared.HostMessage)),
                         static_cast<long>(HostFlags));
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }

  Prepared.Received = true;
  int FinishError = 0;
  if (!FinishReceiveMessage(Frame, Prepared, static_cast<uint64_t>(Result), Flags, FinishError)) {
    return ErrorResult(FinishError);
  }
  FEXWasmRefreshSharedMappingsAfterIpcRecv(Frame);
  return static_cast<uint64_t>(Result);
}

uint64_t SocketCallMessage(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestArguments, bool Receive) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  std::array<uint32_t, 3> Arguments {};
  if (!CopyFromGuest32(Arguments.data(), GuestArguments, sizeof(Arguments))) {
    return ErrorResult(EFAULT);
  }
  const int32_t FD = std::bit_cast<int32_t>(Arguments[0]);
  const uint32_t GuestMsghdr = Arguments[1];
  const int32_t Flags = std::bit_cast<int32_t>(Arguments[2]);
  return Receive ? ReceiveMessage(Frame, FD, GuestMsghdr, Flags, GuestMessageABI::X86_32) :
                   SendMessage(Frame, FD, GuestMsghdr, Flags, GuestMessageABI::X86_32);
}

uint64_t SendMessages(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMessages, uint32_t VLen, int32_t Flags, GuestMessageABI ABI) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (ABI == GuestMessageABI::X86_64 && (static_cast<uint32_t>(Flags) & MsgCmsgCompat) != 0) {
    // The x86-64 sendmmsg syscall rejects MSG_CMSG_COMPAT before fd lookup.
    return ErrorResult(EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Linux clamps sendmmsg's vector length to UIO_MAXIOV, then validates the
  // descriptor even when the resulting length is zero.
  const uint32_t MessageCount = std::min(VLen, GuestIovMax);
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  if (MessageCount == 0) {
    const int SocketError = ValidateSocketFD(FD);
    return SocketError != 0 ? ErrorResult(SocketError) : 0;
  }

  constexpr std::uint32_t kStackSendMessageCount = 8;
  std::array<GuestMMsgHdr64, kStackSendMessageCount> StackHostMessages {};
  std::array<PreparedSendMessage, kStackSendMessageCount> StackPreparedMessages {};
  MallocAllocation<GuestMMsgHdr64> HeapHostMessages {nullptr};
  std::unique_ptr<PreparedSendMessage[]> HeapPreparedMessages {};
  GuestMMsgHdr64* HostMessages = StackHostMessages.data();
  PreparedSendMessage* PreparedMessages = StackPreparedMessages.data();
  if (MessageCount > kStackSendMessageCount) {
    HeapHostMessages.reset(static_cast<GuestMMsgHdr64*>(std::malloc(static_cast<std::size_t>(MessageCount) * sizeof(GuestMMsgHdr64))));
    HeapPreparedMessages.reset(new (std::nothrow) PreparedSendMessage[MessageCount]);
    if (!HeapHostMessages || !HeapPreparedMessages) {
      return ErrorResult(ENOMEM);
    }
    HostMessages = HeapHostMessages.get();
    PreparedMessages = HeapPreparedMessages.get();
    std::memset(HostMessages, 0, static_cast<std::size_t>(MessageCount) * sizeof(GuestMMsgHdr64));
  }

  const uint64_t MMsgStride = ABI == GuestMessageABI::X86_32 ? sizeof(GuestMMsgHdr32) : sizeof(GuestMMsgHdr64);
  const uint64_t MMsgLengthOffset =
    ABI == GuestMessageABI::X86_32 ? offsetof(GuestMMsgHdr32, MessageLength) : offsetof(GuestMMsgHdr64, MessageLength);
  uint32_t PreparedCount = 0;
  int PreparationError = 0;
  const uint32_t OriginalFlags = static_cast<uint32_t>(Flags);
  for (uint32_t Index = 0; Index < MessageCount; ++Index) {
    const uint64_t Offset = static_cast<uint64_t>(Index) * MMsgStride;
    if (GuestMessages > std::numeric_limits<uint64_t>::max() - Offset || !IsNumericallyValidGuestRange(GuestMessages, Offset + MMsgStride, ABI)) {
      PreparationError = EFAULT;
      break;
    }
    const uint64_t MessageAddress = GuestMessages + Offset;

    uint64_t SelectedTotal {};
    PreparationError = PrepareSendMessage(MessageAddress, ABI, HostMessages[Index], PreparedMessages[Index], SelectedTotal);
    if (PreparationError != 0) {
      break;
    }
    ++PreparedCount;

    if (MessageAddress > std::numeric_limits<uint64_t>::max() - MMsgLengthOffset) {
      break;
    }
    PreparedMessages[Index].GuestMessageLengthAddress = MessageAddress + MMsgLengthOffset;
    PreparedMessages[Index].GuestMessageLengthWritable =
      ValidateGuestWriteRangeABI(Frame, PreparedMessages[Index].GuestMessageLengthAddress, sizeof(uint32_t), ABI);
    if (!PreparedMessages[Index].GuestMessageLengthWritable) {
      break;
    }
  }

  if (PreparedCount == 0) {
    const int SocketError = ValidateSocketFD(FD);
    return ErrorResult(SocketError != 0 ? SocketError : (PreparationError == 0 ? EFAULT : PreparationError));
  }

  // The host kernel applies MSG_BATCH to all entries except its last one. If
  // guest preparation stopped before the original final message, mark the
  // prepared prefix's final entry as a batch continuation too.
  const bool GuestBatchContinues = PreparedCount < MessageCount;
  const uint32_t HostFlags =
    (ABI == GuestMessageABI::X86_32 ? OriginalFlags & ~MsgCmsgCompat : OriginalFlags) | (GuestBatchContinues ? MsgBatch : 0);
  FEXWasmSyncSharedMappingsForIpcSend(Frame);
  errno = 0;
  const long Result =
    FEXWasm::HostSyscall(SYS_sendmmsg, static_cast<long>(FD), static_cast<long>(reinterpret_cast<uintptr_t>(HostMessages)),
                         static_cast<long>(PreparedCount), static_cast<long>(HostFlags));
  if (Result < 0) {
    const int HostError = errno;
    return ErrorResult(HostError == 0 ? EIO : HostError);
  }
  if (static_cast<uint64_t>(Result) > PreparedCount) {
    return ErrorResult(EIO);
  }

  const uint32_t CompletedCount = static_cast<uint32_t>(Result);
  for (uint32_t Index = 0; Index < CompletedCount; ++Index) {
    const auto& Prepared = PreparedMessages[Index];
    if (!Prepared.GuestMessageLengthWritable ||
        !CopyToGuestABI(Prepared.GuestMessageLengthAddress, &HostMessages[Index].MessageLength, sizeof(uint32_t), ABI)) {
      return Index == 0 ? ErrorResult(EFAULT) : Index;
    }
  }
  return CompletedCount;
}
} // namespace FEXWasm::GuestMessageInternal

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendMsg(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMsghdr, int32_t Flags) {
  return FEXWasm::GuestMessageInternal::SendMessage(Frame, FD, GuestMsghdr, Flags, FEXWasm::GuestMessageInternal::GuestMessageABI::X86_64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRecvMsg(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMsghdr, int32_t Flags) {
  return FEXWasm::GuestMessageInternal::ReceiveMessage(Frame, FD, GuestMsghdr, Flags, FEXWasm::GuestMessageInternal::GuestMessageABI::X86_64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendMsg32(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestMsghdr,
                                                                 int32_t Flags) {
  return FEXWasm::GuestMessageInternal::SendMessage(Frame, FD, GuestMsghdr, Flags, FEXWasm::GuestMessageInternal::GuestMessageABI::X86_32);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestRecvMsg32(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestMsghdr,
                                                                 int32_t Flags) {
  return FEXWasm::GuestMessageInternal::ReceiveMessage(Frame, FD, GuestMsghdr, Flags, FEXWasm::GuestMessageInternal::GuestMessageABI::X86_32);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSocketCallSendMsg32(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestArguments) {
  return FEXWasm::GuestMessageInternal::SocketCallMessage(Frame, GuestArguments, false);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSocketCallRecvMsg32(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestArguments) {
  return FEXWasm::GuestMessageInternal::SocketCallMessage(Frame, GuestArguments, true);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendMMsg64(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t GuestMessages,
                                                                  uint32_t VLen, int32_t Flags) {
  return FEXWasm::GuestMessageInternal::SendMessages(Frame, FD, GuestMessages, VLen, Flags, FEXWasm::GuestMessageInternal::GuestMessageABI::X86_64);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSendMMsg32(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint32_t GuestMessages,
                                                                  uint32_t VLen, int32_t Flags) {
  return FEXWasm::GuestMessageInternal::SendMessages(Frame, FD, GuestMessages, VLen, Flags, FEXWasm::GuestMessageInternal::GuestMessageABI::X86_32);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t FEXWasmGuestSocketCallSendMMsg32(FEXCore::Core::CpuStateFrame* Frame, uint32_t GuestArguments) {
  using namespace FEXWasm::GuestMessageInternal;
  if (Frame == nullptr) {
    return static_cast<uint64_t>(-EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  std::array<uint32_t, 4> Arguments {};
  if (!CopyFromGuest32(Arguments.data(), GuestArguments, sizeof(Arguments))) {
    return static_cast<uint64_t>(-EFAULT);
  }
  return SendMessages(Frame, std::bit_cast<int32_t>(Arguments[0]), Arguments[1], Arguments[2], std::bit_cast<int32_t>(Arguments[3]),
                      GuestMessageABI::X86_32);
}
