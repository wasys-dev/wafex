// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSocket.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "wafex/GuestIOBounce.h"
#include "Tools/LinuxEmulation/GuestMappingSync.h"
#include "wafex/GuestSocketValidation.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <bit>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <sys/socket.h>
#include <unistd.h>

#if defined(ARCHITECTURE_wasm64)
namespace FEX::HLE {
void WafexFlushDeferredHostSignalMask();
}
#endif

namespace {
void FlushDeferredHostSignalMask() {
#if defined(ARCHITECTURE_wasm64)
  FEX::HLE::WafexFlushDeferredHostSignalMask();
#endif
}

constexpr std::size_t LinuxSockaddrStorageSize = FEX::HLE::kGuestSockaddrStorageSize;

static_assert(sizeof(sockaddr_storage) == LinuxSockaddrStorageSize);
static_assert(sizeof(socklen_t) == sizeof(uint32_t));
static_assert(sizeof(int) == sizeof(int32_t));

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

uint64_t ErrnoResult() noexcept {
  const int Error = errno;
  return ErrorResult(Error == 0 ? EIO : Error);
}

bool GetGuestIOAmount(uint64_t Length, std::size_t& Amount) noexcept {
  // Linux import_ubuf clamps socket I/O to MAX_RW_COUNT before access checks.
  return FEX::HLE::ClampGuestSocketIOAmount(Length, Amount);
}

bool ValidateGuestReadRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  return Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address &&
         FEXCore::CPU::ValidateWasmCopyFromGuestRange(Frame, Address, Size) == 0;
}

bool ValidateGuestWriteRange(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  return Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address &&
         FEXCore::CPU::ValidateWasmCopyToGuestRange(Frame, Address, Size) == 0;
}

bool CopyFromGuest(FEXCore::Core::CpuStateFrame* /*Frame*/, void* HostBuffer, uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > UINTPTR_MAX || Size > UINTPTR_MAX - GuestAddress) {
    return false;
  }
  return Wasm64CopyFromUser(HostBuffer, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(FEXCore::Core::CpuStateFrame* /*Frame*/, uint64_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > UINTPTR_MAX || Size > UINTPTR_MAX - GuestAddress) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress)), HostBuffer, Size) == 0;
}

bool ReadGuestSocklen(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, int32_t& Length) noexcept {
  uint32_t RawLength {};
  if (!CopyFromGuest(Frame, &RawLength, GuestAddress, sizeof(RawLength))) {
    return false;
  }
  Length = std::bit_cast<int32_t>(RawLength);
  return true;
}

int CopySockaddrToGuest(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint64_t GuestLengthPointer, int32_t GuestCapacity,
                        const sockaddr_storage& HostAddress, socklen_t HostLength) noexcept {
  if (HostLength > sizeof(HostAddress)) {
    return EOVERFLOW;
  }
  if (GuestCapacity < 0) {
    return EINVAL;
  }

  const uint32_t ActualLength = HostLength;
  if (!CopyToGuest(Frame, GuestLengthPointer, &ActualLength, sizeof(ActualLength))) {
    return EFAULT;
  }

  const std::size_t CopyLength = HostLength < static_cast<uint32_t>(GuestCapacity) ? HostLength : static_cast<std::size_t>(GuestCapacity);
  if (!CopyToGuest(Frame, GuestAddress, &HostAddress, CopyLength)) {
    return EFAULT;
  }
  return 0;
}

int CopySockaddrFromGuest(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddress, uint32_t RawLength, sockaddr_storage& HostAddress,
                          socklen_t& HostLength) noexcept {
  const int32_t SignedLength = std::bit_cast<int32_t>(RawLength);
  if (SignedLength < 0 || static_cast<uint32_t>(SignedLength) > LinuxSockaddrStorageSize) {
    return EINVAL;
  }

  HostLength = static_cast<socklen_t>(SignedLength);
  if (HostLength != 0 && !CopyFromGuest(Frame, &HostAddress, GuestAddress, HostLength)) {
    return EFAULT;
  }
  return 0;
}

uint64_t GuestGetName(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr, uint64_t AddrlenPointer, bool Peer) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  sockaddr_storage HostAddress {};
  socklen_t HostLength = sizeof(HostAddress);
  errno = 0;
  const int Result = Peer ? ::getpeername(FD, reinterpret_cast<sockaddr*>(&HostAddress), &HostLength) :
                            ::getsockname(FD, reinterpret_cast<sockaddr*>(&HostAddress), &HostLength);
  if (Result < 0) {
    return ErrnoResult();
  }

  int32_t GuestCapacity {};
  if (!ReadGuestSocklen(Frame, AddrlenPointer, GuestCapacity)) {
    return ErrorResult(EFAULT);
  }
  const int CopyError = CopySockaddrToGuest(Frame, Sockaddr, AddrlenPointer, GuestCapacity, HostAddress, HostLength);
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSendTo(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Buffer,
                                                              uint64_t Length, int32_t Flags, uint64_t Sockaddr, uint32_t Addrlen) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  std::size_t Amount {};
  if (!GetGuestIOAmount(Length, Amount)) {
    return ErrorResult(EINVAL);
  }
  if (Sockaddr != 0 && !FEX::HLE::IsValidGuestSockaddrLength(Addrlen)) {
    return ErrorResult(EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  sockaddr_storage HostAddress {};
  const sockaddr* HostAddressPointer = nullptr;
  socklen_t HostAddressLength = 0;
  if (Sockaddr != 0) {
    const int32_t SignedAddressLength = std::bit_cast<int32_t>(Addrlen);
    HostAddressPointer = reinterpret_cast<const sockaddr*>(&HostAddress);
    HostAddressLength = static_cast<socklen_t>(SignedAddressLength);
    if (!CopyFromGuest(Frame, &HostAddress, Sockaddr, static_cast<std::size_t>(SignedAddressLength))) {
      return ErrorResult(EFAULT);
    }
  }

  if (Amount > FEX::HLE::kGuestIOStackBounceSize && !ValidateGuestReadRange(Frame, Buffer, Amount)) {
    return ErrorResult(EFAULT);
  }
  std::byte DummyBuffer {};
  std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  FEX::HLE::GuestIOBounceBuffer AllocatedBuffer {nullptr};
  std::byte* HostBuffer =
    FEX::HLE::SelectGuestIOBounceBuffer(Amount, &DummyBuffer, StackBuffer, sizeof(StackBuffer), AllocatedBuffer);
  if (!HostBuffer) {
    return ErrorResult(ENOMEM);
  }
  if (!CopyFromGuest(Frame, HostBuffer, Buffer, Amount)) {
    return ErrorResult(EFAULT);
  }

  WafexSyncSharedMappingsForIpcSend(Frame);
  errno = 0;
  const ssize_t Result = ::sendto(FD, HostBuffer, Amount, Flags, HostAddressPointer, HostAddressLength);
  if (Result < 0) {
    return ErrnoResult();
  }
  if (static_cast<uint64_t>(Result) > Amount) {
    return ErrorResult(EIO);
  }
  return static_cast<uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestRecvFrom(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Buffer,
                                                                uint64_t Length, int32_t Flags, uint64_t Sockaddr, uint64_t AddrlenPointer) {
  if (!Frame || (Sockaddr != 0 && AddrlenPointer == 0)) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  std::size_t Amount {};
  if (!GetGuestIOAmount(Length, Amount)) {
    return ErrorResult(EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  bool HasNegativeAddressCapacity = false;
  std::size_t GuestAddressCapacity = 0;
  if (Sockaddr != 0) {
    uint32_t RawAddressCapacity {};
    if (!CopyFromGuest(Frame, &RawAddressCapacity, AddrlenPointer, sizeof(RawAddressCapacity))) {
      return ErrorResult(EFAULT);
    }
    const int32_t SignedAddressCapacity = std::bit_cast<int32_t>(RawAddressCapacity);
    HasNegativeAddressCapacity = SignedAddressCapacity < 0;
    if (!HasNegativeAddressCapacity) {
      GuestAddressCapacity = static_cast<std::size_t>(SignedAddressCapacity);
      if (!ValidateGuestWriteRange(Frame, AddrlenPointer, sizeof(uint32_t))) {
        return ErrorResult(EFAULT);
      }
    }
  }

  if (Amount != 0 && !ValidateGuestWriteRange(Frame, Buffer, Amount)) {
    return ErrorResult(EFAULT);
  }
  std::byte DummyBuffer {};
  std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  FEX::HLE::GuestIOBounceBuffer AllocatedBuffer {nullptr};
  std::byte* HostBuffer =
    FEX::HLE::SelectGuestIOBounceBuffer(Amount, &DummyBuffer, StackBuffer, sizeof(StackBuffer), AllocatedBuffer);
  if (!HostBuffer) {
    return ErrorResult(ENOMEM);
  }

  sockaddr_storage HostAddress {};
  socklen_t HostAddressLength = Sockaddr != 0 ? sizeof(HostAddress) : 0;
  sockaddr* HostAddressPointer = Sockaddr != 0 ? reinterpret_cast<sockaddr*>(&HostAddress) : nullptr;

  // No guest-memory guard spans this potentially blocking call. If the guest
  // mapping changes after preflight, the packet may be consumed before a copy
  // back reports EFAULT.
  if ((Flags & MSG_DONTWAIT) == 0) {
    FlushDeferredHostSignalMask();
  }
  errno = 0;
  const ssize_t Result = ::recvfrom(FD, HostBuffer, Amount, Flags, HostAddressPointer, Sockaddr != 0 ? &HostAddressLength : nullptr);
  if (Result < 0) {
    return ErrnoResult();
  }
  if (Sockaddr != 0 && HostAddressLength > sizeof(HostAddress)) {
    return ErrorResult(EOVERFLOW);
  }

  const std::size_t PayloadBytes = static_cast<uint64_t>(Result) > Amount ? Amount : static_cast<std::size_t>(Result);
  if (!CopyToGuest(Frame, Buffer, HostBuffer, PayloadBytes)) {
    return ErrorResult(EFAULT);
  }
  if (HasNegativeAddressCapacity) {
    // Linux consumes the received message and copies its payload before
    // move_addr_to_user rejects a negative socklen_t capacity with EINVAL.
    return ErrorResult(EINVAL);
  }

  if (Sockaddr != 0) {
    const uint32_t ActualAddressLength = static_cast<uint32_t>(HostAddressLength);
    if (!CopyToGuest(Frame, AddrlenPointer, &ActualAddressLength, sizeof(ActualAddressLength))) {
      return ErrorResult(EFAULT);
    }
    const std::size_t AddressBytes = HostAddressLength < GuestAddressCapacity ? HostAddressLength : GuestAddressCapacity;
    if (!CopyToGuest(Frame, Sockaddr, &HostAddress, AddressBytes)) {
      return ErrorResult(EFAULT);
    }
  }

  WafexRefreshSharedMappingsAfterIpcRecv(Frame);
  return static_cast<uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestSocketPair(FEXCore::Core::CpuStateFrame* Frame, int32_t Domain, int32_t Type,
                                                                  int32_t Protocol, uint64_t GuestFDs) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  int HostFDs[2] {-1, -1};
  errno = 0;
  if (::socketpair(Domain, Type, Protocol, HostFDs) < 0) {
    return ErrnoResult();
  }
  // The host validates domain/type/protocol first. If the guest result array
  // is bad or remapped after this call, dispose of both newly created FDs.
  if (!CopyToGuest(Frame, GuestFDs, HostFDs, sizeof(HostFDs))) {
    (void)::close(HostFDs[0]);
    (void)::close(HostFDs[1]);
    return ErrorResult(EFAULT);
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestGetSockName(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                                   uint64_t AddrlenPointer) {
  return GuestGetName(Frame, FD, Sockaddr, AddrlenPointer, false);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestGetPeerName(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                                   uint64_t AddrlenPointer) {
  return GuestGetName(Frame, FD, Sockaddr, AddrlenPointer, true);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestAccept4(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr,
                                                               uint64_t AddrlenPointer, int32_t Flags) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  sockaddr_storage HostAddress {};
  socklen_t HostLength = sizeof(HostAddress);
  FlushDeferredHostSignalMask();
  errno = 0;
  const int AcceptedFD =
    ::accept4(FD, Sockaddr != 0 ? reinterpret_cast<sockaddr*>(&HostAddress) : nullptr, Sockaddr != 0 ? &HostLength : nullptr, Flags);
  if (AcceptedFD < 0) {
    return ErrnoResult();
  }
  if (Sockaddr == 0) {
    return static_cast<uint64_t>(AcceptedFD);
  }

  int32_t GuestCapacity {};
  if (!ReadGuestSocklen(Frame, AddrlenPointer, GuestCapacity)) {
    (void)::close(AcceptedFD);
    return ErrorResult(EFAULT);
  }
  const int CopyError = CopySockaddrToGuest(Frame, Sockaddr, AddrlenPointer, GuestCapacity, HostAddress, HostLength);
  if (CopyError != 0) {
    (void)::close(AcceptedFD);
    return ErrorResult(CopyError);
  }
  return static_cast<uint64_t>(AcceptedFD);
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestBind(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr, uint32_t Addrlen) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  if (!FEX::HLE::IsValidGuestSockaddrLength(Addrlen)) {
    return ErrorResult(EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  sockaddr_storage HostAddress {};
  socklen_t HostLength {};
  const int AddressError = CopySockaddrFromGuest(Frame, Sockaddr, Addrlen, HostAddress, HostLength);
  if (AddressError != 0) {
    return ErrorResult(AddressError);
  }

  errno = 0;
  if (::bind(FD, reinterpret_cast<const sockaddr*>(&HostAddress), HostLength) < 0) {
    return ErrnoResult();
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY uint64_t WafexGuestConnect(FEXCore::Core::CpuStateFrame* Frame, int32_t FD, uint64_t Sockaddr, uint32_t Addrlen) {
  if (!Frame) {
    return ErrorResult(EFAULT);
  }
  if (FD < 0) {
    return ErrorResult(EBADF);
  }
  if (!FEX::HLE::IsValidGuestSockaddrLength(Addrlen)) {
    return ErrorResult(EINVAL);
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  sockaddr_storage HostAddress {};
  socklen_t HostLength {};
  const int AddressError = CopySockaddrFromGuest(Frame, Sockaddr, Addrlen, HostAddress, HostLength);
  if (AddressError != 0) {
    return ErrorResult(AddressError);
  }

  FlushDeferredHostSignalMask();
  errno = 0;
  if (::connect(FD, reinterpret_cast<const sockaddr*>(&HostAddress), HostLength) < 0) {
    return ErrnoResult();
  }
  return 0;
}
