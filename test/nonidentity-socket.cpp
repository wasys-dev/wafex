// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestSocket.h"

#include "Common/JitSymbols.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/IR/PassManager.h"
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <span>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
constexpr uint64_t GuestBase = 0x4000000000ULL;
constexpr std::size_t BackingSize = 512 * 1024;
constexpr std::size_t DatagramSize = 100 * 1024;
constexpr std::size_t PayloadSourceOffset = 0x1000;
constexpr std::size_t PayloadDestinationOffset = 0x20000;
constexpr std::size_t TruncatedDestinationOffset = 0x40000;
constexpr std::size_t AddressInputOffset = 0x41000;
constexpr std::size_t AddressOutputOffset = 0x42000;
constexpr std::size_t AddressLengthOffset = 0x42100;
constexpr std::size_t SmallPayloadSourceOffset = 0x43000;
constexpr std::size_t SmallPayloadDestinationOffset = 0x44000;
constexpr uint32_t GuestRead = FEXCore::CPU::WasmGuestAddressSpace::Read;
constexpr uint32_t GuestWrite = FEXCore::CPU::WasmGuestAddressSpace::Write;
constexpr uint32_t GuestReadWrite = GuestRead | GuestWrite;
constexpr std::size_t SockaddrStorageSize = 128;

alignas(4096) std::array<std::byte, BackingSize> Backing {};
alignas(FEXCore::Core::InternalThreadState) std::array<std::byte, sizeof(FEXCore::Core::InternalThreadState)> ThreadStorage {};

void Print(const char* Text, std::size_t Length) {
  (void)::write(STDOUT_FILENO, Text, Length);
}

int Fail(int Code, const char* Message, std::size_t Length) {
  (void)::write(STDERR_FILENO, "FAIL: ", 6);
  (void)::write(STDERR_FILENO, Message, Length);
  (void)::write(STDERR_FILENO, "\n", 1);
  return Code;
}

#define REQUIRE(Condition, Code, Message)                  \
  do {                                                     \
    if (!(Condition)) {                                    \
      return Fail((Code), (Message), sizeof(Message) - 1); \
    }                                                      \
  } while (false)

uint64_t GuestAddress(std::size_t Offset) {
  return GuestBase + Offset;
}

int CreateBoundSocket(const char* Name, sockaddr_un& Address, socklen_t& Length) {
  const int FD = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (FD < 0) {
    return -1;
  }

  Address = {};
  Address.sun_family = AF_UNIX;
  const std::size_t NameLength = std::strlen(Name);
  if (NameLength + 1 > sizeof(Address.sun_path) - 1) {
    (void)::close(FD);
    return -1;
  }
  Address.sun_path[0] = '\0';
  std::memcpy(Address.sun_path + 1, Name, NameLength);
  Length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + NameLength);
  if (::bind(FD, reinterpret_cast<const sockaddr*>(&Address), Length) != 0) {
    (void)::close(FD);
    return -1;
  }
  return FD;
}

bool IsError(uint64_t Result, int Error) {
  return Result == static_cast<uint64_t>(-Error);
}
} // namespace

int main() {
  using FEXCore::CPU::WasmGuestAddressSpace;

  Print("stage:nonidentity-socket-frame-and-mapping\n", sizeof("stage:nonidentity-socket-frame-and-mapping\n") - 1);
  WasmGuestAddressSpace AddressSpace;
  auto* Thread = ::new (ThreadStorage.data()) FEXCore::Core::InternalThreadState {};
  auto* Frame = Thread->CurrentFrame;
  Frame->Thread = Thread;
  Frame->WasmAddressSpace = &AddressSpace;

  const uint64_t BackingBase = reinterpret_cast<uintptr_t>(Backing.data());
  const WasmGuestAddressSpace::Mapping Mapping {GuestBase, BackingSize, GuestReadWrite, BackingBase};
  REQUIRE(BackingBase != GuestBase, 10, "test backing unexpectedly has the guest address");
  REQUIRE(AddressSpace.ReplaceMappings(std::span {&Mapping, 1}) == 0, 11, "nonidentity mapping publication failed");
  FEXCore::CPU::WasmGuestExecutionScope Scope(Frame);

  sockaddr_un AddressA {};
  sockaddr_un AddressB {};
  socklen_t AddressALength {};
  socklen_t AddressBLength {};
  const int SocketA = CreateBoundSocket("fex-nonidentity-socket-a", AddressA, AddressALength);
  REQUIRE(SocketA >= 0, 20, "could not bind the first abstract AF_UNIX socket");
  const int SocketB = CreateBoundSocket("fex-nonidentity-socket-b", AddressB, AddressBLength);
  REQUIRE(SocketB >= 0, 21, "could not bind the second abstract AF_UNIX socket");
  REQUIRE(::connect(SocketA, reinterpret_cast<const sockaddr*>(&AddressB), AddressBLength) == 0, 22, "could not connect the first datagram socket");
  REQUIRE(::connect(SocketB, reinterpret_cast<const sockaddr*>(&AddressA), AddressALength) == 0, 23, "could not connect the second datagram socket");

  Print("stage:guest-address-and-100k-datagram\n", sizeof("stage:guest-address-and-100k-datagram\n") - 1);
  auto* PayloadSource = Backing.data() + PayloadSourceOffset;
  auto* PayloadDestination = Backing.data() + PayloadDestinationOffset;
  for (std::size_t Index = 0; Index < DatagramSize; ++Index) {
    PayloadSource[Index] = static_cast<std::byte>((Index * 41 + 7) & 0xff);
  }
  std::memset(PayloadDestination, 0, DatagramSize);
  std::memcpy(Backing.data() + AddressInputOffset, &AddressB, AddressBLength);
  std::memset(Backing.data() + AddressOutputOffset, 0xa5, SockaddrStorageSize);
  uint32_t GuestAddressLength = SockaddrStorageSize;
  std::memcpy(Backing.data() + AddressLengthOffset, &GuestAddressLength, sizeof(GuestAddressLength));

  const uint64_t Sent =
    WafexGuestSendTo(Frame, SocketA, GuestAddress(PayloadSourceOffset), DatagramSize, 0, GuestAddress(AddressInputOffset), AddressBLength);
  REQUIRE(Sent == DatagramSize, 24, "sendto did not send the complete 100 KiB guest payload");
  const uint64_t Received = WafexGuestRecvFrom(Frame, SocketB, GuestAddress(PayloadDestinationOffset), DatagramSize, 0,
                                                 GuestAddress(AddressOutputOffset), GuestAddress(AddressLengthOffset));
  REQUIRE(Received == DatagramSize, 25, "recvfrom did not receive the complete 100 KiB guest payload");
  REQUIRE(std::memcmp(PayloadSource, PayloadDestination, DatagramSize) == 0, 26, "100 KiB datagram payload changed");
  std::memcpy(&GuestAddressLength, Backing.data() + AddressLengthOffset, sizeof(GuestAddressLength));
  REQUIRE(GuestAddressLength == AddressALength, 27, "recvfrom wrote the wrong actual sockaddr length");
  REQUIRE(std::memcmp(Backing.data() + AddressOutputOffset, &AddressA, AddressALength) == 0, 28,
          "recvfrom did not preserve raw AF_UNIX sockaddr bytes");

  Print("stage:connected-null-address-and-msg-trunc\n", sizeof("stage:connected-null-address-and-msg-trunc\n") - 1);
  constexpr std::size_t TruncatedCapacity = 37;
  auto* TruncatedDestination = Backing.data() + TruncatedDestinationOffset;
  std::memset(TruncatedDestination, 0xa5, DatagramSize);
  const uint64_t ConnectedSent = WafexGuestSendTo(Frame, SocketA, GuestAddress(PayloadSourceOffset), DatagramSize, 0, 0, UINT32_MAX);
  REQUIRE(ConnectedSent == DatagramSize, 29, "sendto with a null address did not use the connected peer");
  const uint64_t TruncatedResult =
    WafexGuestRecvFrom(Frame, SocketB, GuestAddress(TruncatedDestinationOffset), TruncatedCapacity, MSG_TRUNC, 0, UINT64_MAX);
  REQUIRE(TruncatedResult == DatagramSize, 30, "MSG_TRUNC did not report the original datagram length");
  REQUIRE(std::memcmp(TruncatedDestination, PayloadSource, TruncatedCapacity) == 0, 31, "MSG_TRUNC copied the wrong payload prefix");
  for (std::size_t Index = TruncatedCapacity; Index < TruncatedCapacity + 16; ++Index) {
    REQUIRE(TruncatedDestination[Index] == std::byte {0xa5}, 32, "MSG_TRUNC wrote beyond the supplied payload capacity");
  }

  Print("stage:negative-socklen-after-receive\n", sizeof("stage:negative-socklen-after-receive\n") - 1);
  constexpr std::array<std::byte, 19> SmallPayload {
    std::byte {0x4e}, std::byte {0x65}, std::byte {0x67}, std::byte {0x61}, std::byte {0x74}, std::byte {0x69}, std::byte {0x76},
    std::byte {0x65}, std::byte {0x20}, std::byte {0x73}, std::byte {0x6f}, std::byte {0x63}, std::byte {0x6b}, std::byte {0x6c},
    std::byte {0x65}, std::byte {0x6e}, std::byte {0x21}, std::byte {0x21}, std::byte {0x21},
  };
  std::memcpy(Backing.data() + SmallPayloadSourceOffset, SmallPayload.data(), SmallPayload.size());
  std::memset(Backing.data() + SmallPayloadDestinationOffset, 0, SmallPayload.size());
  const uint64_t SmallSent = WafexGuestSendTo(Frame, SocketA, GuestAddress(SmallPayloadSourceOffset), SmallPayload.size(), 0, 0, 0);
  REQUIRE(SmallSent == SmallPayload.size(), 33, "could not queue the negative-socklen payload");

  std::memset(Backing.data() + AddressOutputOffset, 0xa5, SockaddrStorageSize);
  GuestAddressLength = UINT32_MAX;
  std::memcpy(Backing.data() + AddressLengthOffset, &GuestAddressLength, sizeof(GuestAddressLength));
  const uint64_t NegativeLengthResult = WafexGuestRecvFrom(Frame, SocketB, GuestAddress(SmallPayloadDestinationOffset), SmallPayload.size(),
                                                             0, GuestAddress(AddressOutputOffset), GuestAddress(AddressLengthOffset));
  REQUIRE(IsError(NegativeLengthResult, EINVAL), 34, "negative socklen did not return EINVAL after receive");
  REQUIRE(std::memcmp(Backing.data() + SmallPayloadDestinationOffset, SmallPayload.data(), SmallPayload.size()) == 0, 35,
          "negative socklen did not copy the received payload first");
  std::memcpy(&GuestAddressLength, Backing.data() + AddressLengthOffset, sizeof(GuestAddressLength));
  REQUIRE(GuestAddressLength == UINT32_MAX, 36, "negative socklen path unexpectedly changed addrlen");
  for (std::size_t Index = 0; Index < SockaddrStorageSize; ++Index) {
    REQUIRE(Backing[AddressOutputOffset + Index] == std::byte {0xa5}, 37, "negative socklen path unexpectedly wrote sockaddr bytes");
  }

  (void)::close(SocketA);
  (void)::close(SocketB);
  Print("::vm-test::pass\n", sizeof("::vm-test::pass\n") - 1);
  return 0;
}
