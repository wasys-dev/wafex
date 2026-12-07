// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/GuestIOBounce.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <sys/socket.h>
#include <sys/uio.h>

namespace FEXWasm::GuestMessageInternal {
inline constexpr std::uint32_t GuestIovMax = 1024;

enum class GuestMessageABI : std::uint8_t {
  X86_64,
  X86_32,
};

struct GuestMsghdr32 {
  std::uint32_t Name;
  std::int32_t NameLength;
  std::uint32_t IOV;
  std::uint32_t IOVLength;
  std::uint32_t Control;
  std::uint32_t ControlLength;
  std::int32_t Flags;
};
static_assert(sizeof(GuestMsghdr32) == 28);
static_assert(offsetof(GuestMsghdr32, NameLength) == 4);
static_assert(offsetof(GuestMsghdr32, IOV) == 8);
static_assert(offsetof(GuestMsghdr32, IOVLength) == 12);
static_assert(offsetof(GuestMsghdr32, Control) == 16);
static_assert(offsetof(GuestMsghdr32, ControlLength) == 20);
static_assert(offsetof(GuestMsghdr32, Flags) == 24);

struct GuestMsghdr64 {
  std::uint64_t Name;
  std::int32_t NameLength;
  std::uint32_t Padding0;
  std::uint64_t IOV;
  std::uint64_t IOVLength;
  std::uint64_t Control;
  std::uint64_t ControlLength;
  std::uint32_t Flags;
  std::uint32_t Padding1;
};
static_assert(sizeof(GuestMsghdr64) == 56);
static_assert(offsetof(GuestMsghdr64, NameLength) == 8);
static_assert(offsetof(GuestMsghdr64, IOV) == 16);
static_assert(offsetof(GuestMsghdr64, IOVLength) == 24);
static_assert(offsetof(GuestMsghdr64, Control) == 32);
static_assert(offsetof(GuestMsghdr64, ControlLength) == 40);
static_assert(offsetof(GuestMsghdr64, Flags) == 48);

struct GuestMMsgHdr64 {
  GuestMsghdr64 Header;
  std::uint32_t MessageLength;
  std::uint32_t Padding;
};
static_assert(sizeof(GuestMMsgHdr64) == 64);
static_assert(offsetof(GuestMMsgHdr64, MessageLength) == sizeof(GuestMsghdr64));

struct GuestMMsgHdr32 {
  GuestMsghdr32 Header;
  std::uint32_t MessageLength;
};
static_assert(sizeof(GuestMMsgHdr32) == 32);
static_assert(offsetof(GuestMMsgHdr32, MessageLength) == 28);

struct GuestIOVec64 {
  std::uint64_t Base;
  std::uint64_t Length;
};
static_assert(sizeof(GuestIOVec64) == 16);

struct GuestIOVec32 {
  std::uint32_t Base;
  std::uint32_t Length;
};
static_assert(sizeof(GuestIOVec32) == 8);

struct GuestCmsghdr32 {
  std::uint32_t Length;
  std::int32_t Level;
  std::int32_t Type;
};
static_assert(sizeof(GuestCmsghdr32) == 12);

struct GuestTimeVal32 {
  std::int32_t Seconds;
  std::int32_t Microseconds;
};
static_assert(sizeof(GuestTimeVal32) == 8);

struct GuestTimeSpec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};
static_assert(sizeof(GuestTimeSpec32) == 8);

template<typename T>
struct FreeAllocation {
  void operator()(T* Allocation) const noexcept {
    std::free(Allocation);
  }
};

template<typename T>
using MallocAllocation = std::unique_ptr<T, FreeAllocation<T>>;

struct GuestIOVectorEntry {
  std::uint64_t Base;
  std::size_t SelectedLength;
};

struct PreparedReceiveMessage {
  GuestMsghdr64 GuestMessage {};
  GuestMsghdr64 HostMessage {};
  sockaddr_storage HostAddress {};
  FEX::HLE::GuestIOHeapAlloc<GuestIOVectorEntry> Entries {nullptr};
  FEX::HLE::GuestIOHeapAlloc<iovec> HostIOVs {nullptr};
  FEX::HLE::GuestIOBounceBuffer Payload {nullptr};
  MallocAllocation<std::byte> Control {nullptr};
  MallocAllocation<std::byte> GuestControl {nullptr};
  std::array<GuestIOVectorEntry, FEX::HLE::kGuestIOVectorStackCount> StackEntries {};
  std::array<iovec, FEX::HLE::kGuestIOVectorStackCount> StackHostIOVs {};
  std::array<std::byte, 512> StackPayload {};
  std::array<std::byte, 64> StackControl {};
  std::array<std::byte, 64> StackGuestControl {};
  GuestIOVectorEntry* EntriesPtr {};
  iovec* HostIOVsPtr {};
  std::byte* PayloadPtr {};
  std::byte* ControlPtr {};
  std::byte* GuestControlPtr {};
  std::byte DummyPayload {};
  std::uint64_t GuestMsghdrAddress {};
  std::int32_t GuestNameCapacity {};
  GuestMessageABI ABI {GuestMessageABI::X86_64};
  GuestMsghdr32 GuestMessage32 {};
  std::uint32_t IOVCount {};
  std::uint64_t SelectedTotal {};
  std::size_t ControlCapacity {};
  std::size_t GuestControlCapacity {};
  std::size_t GuestControlUsed {};
  std::uint64_t GuestMessageLengthAddress {};
  bool GuestMessageLengthWritable {};
  bool HeaderOutputWritable {};
  bool Received {};
  bool ControlPublished {};

  PreparedReceiveMessage() = default;
  PreparedReceiveMessage(const PreparedReceiveMessage&) = delete;
  PreparedReceiveMessage& operator=(const PreparedReceiveMessage&) = delete;
  ~PreparedReceiveMessage();
};

// Returns zero or a positive errno. The prepared message owns all host buffers
// used by the raw recvmsg/recvmmsg call.
int PrepareReceiveMessage(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestMsghdrAddress, PreparedReceiveMessage& Prepared,
                          GuestMessageABI ABI = GuestMessageABI::X86_64) noexcept;

// Marks the kernel-received control buffer as eligible for SCM_RIGHTS cleanup
// until its guest ancillary bytes have been published successfully.
bool FinishReceiveMessage(FEXCore::Core::CpuStateFrame* Frame, PreparedReceiveMessage& Prepared, std::uint64_t ReceivedLength,
                          std::int32_t Flags, int& Error) noexcept;

bool IsNumericallyValidGuestRange(std::uint64_t Address, std::uint64_t Length, GuestMessageABI ABI) noexcept;
bool CopyFromGuestABI(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size, GuestMessageABI ABI) noexcept;
bool CopyToGuestABI(std::uint64_t GuestAddress, const void* HostBuffer, std::size_t Size, GuestMessageABI ABI) noexcept;
bool ValidateGuestWriteRangeABI(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::size_t Size,
                                GuestMessageABI ABI) noexcept;
bool CopyFromGuest32(void* HostBuffer, std::uint32_t GuestAddress, std::size_t Size) noexcept;
bool CopyToGuest32(std::uint32_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept;
bool ValidateGuestWriteRange32(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Address, std::size_t Size) noexcept;
bool CopyFromGuest(void* HostBuffer, std::uint64_t GuestAddress, std::size_t Size) noexcept;
bool CopyToGuest(std::uint64_t GuestAddress, const void* HostBuffer, std::size_t Size) noexcept;
int ValidateSocketFD(std::int32_t FD) noexcept;
std::uint64_t
SendMessage(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestMsghdrAddress, std::int32_t Flags, GuestMessageABI ABI);
std::uint64_t ReceiveMessage(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestMsghdrAddress, std::int32_t Flags,
                             GuestMessageABI ABI);
std::uint64_t SocketCallMessage(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t GuestArguments, bool Receive);
std::uint64_t SendMessages(FEXCore::Core::CpuStateFrame* Frame, std::int32_t FD, std::uint64_t GuestMessages, std::uint32_t VLen,
                           std::int32_t Flags, GuestMessageABI ABI);
} // namespace FEXWasm::GuestMessageInternal
