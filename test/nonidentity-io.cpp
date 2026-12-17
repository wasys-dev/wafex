// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestIO.h"

#include "Common/JitSymbols.h"
#include "Interface/Core/CPUBackend.h"
#include "Interface/Core/Frontend.h"
#include "Interface/Core/LookupCache.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/IR/PassManager.h"
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <span>
#include <sys/socket.h>
#include <unistd.h>

namespace {
constexpr uint64_t GuestBase = 0x4000000000ULL;
constexpr std::size_t BackingSize = 512 * 1024;
constexpr std::size_t DatagramSize = 100 * 1024;
constexpr std::size_t DatagramSourceOffset = 0x1000;
constexpr std::size_t DatagramDestinationOffset = 0x22000;
constexpr std::size_t SmallDestinationOffset = 0x40000;
constexpr std::size_t FileSourceOffset = 0x41000;
constexpr std::size_t FileDestinationOffset = 0x42000;
constexpr uint32_t GuestRead = FEXCore::CPU::WasmGuestAddressSpace::Read;
constexpr uint32_t GuestWrite = FEXCore::CPU::WasmGuestAddressSpace::Write;
constexpr uint32_t GuestReadWrite = GuestRead | GuestWrite;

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

void* GuestPointer(std::size_t Offset) {
  return reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddress(Offset)));
}

bool IsError(uint64_t Result, int Error) {
  return Result == static_cast<uint64_t>(-Error);
}
} // namespace

int main() {
  using FEXCore::CPU::WasmGuestAddressSpace;

  Print("stage:nonidentity-frame-and-mapping\n", sizeof("stage:nonidentity-frame-and-mapping\n") - 1);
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

  Print("stage:unix-dgram-100k\n", sizeof("stage:unix-dgram-100k\n") - 1);
  int Sockets[2] {-1, -1};
  REQUIRE(::socketpair(AF_UNIX, SOCK_DGRAM, 0, Sockets) == 0, 20, "AF_UNIX datagram socketpair failed");

  auto* DatagramSource = reinterpret_cast<std::byte*>(Backing.data() + DatagramSourceOffset);
  auto* DatagramDestination = reinterpret_cast<std::byte*>(Backing.data() + DatagramDestinationOffset);
  for (std::size_t Index = 0; Index < DatagramSize; ++Index) {
    DatagramSource[Index] = static_cast<std::byte>((Index * 37 + 11) & 0xff);
  }
  std::memset(DatagramDestination, 0, DatagramSize);

  const uint64_t Sent = WafexGuestWrite(Frame, static_cast<uint64_t>(Sockets[0]), GuestAddress(DatagramSourceOffset), DatagramSize);
  REQUIRE(Sent == DatagramSize, 21, "guest write did not send the complete 100 KiB datagram");
  const uint64_t Received = WafexGuestRead(Frame, static_cast<uint64_t>(Sockets[1]), GuestAddress(DatagramDestinationOffset), DatagramSize);
  REQUIRE(Received == DatagramSize, 22, "guest read did not receive the complete 100 KiB datagram");
  REQUIRE(std::memcmp(DatagramSource, DatagramDestination, DatagramSize) == 0, 23, "100 KiB datagram contents changed");

  Print("stage:bad-destination-preserves-message\n", sizeof("stage:bad-destination-preserves-message\n") - 1);
  constexpr std::array<std::byte, 19> QueuedMessage {
    std::byte {0x51}, std::byte {0x75}, std::byte {0x65}, std::byte {0x75}, std::byte {0x65}, std::byte {0x64}, std::byte {0x20},
    std::byte {0x64}, std::byte {0x61}, std::byte {0x74}, std::byte {0x61}, std::byte {0x67}, std::byte {0x72}, std::byte {0x61},
    std::byte {0x6d}, std::byte {0x21}, std::byte {0x21}, std::byte {0x21}, std::byte {0x21},
  };
  REQUIRE(::write(Sockets[0], QueuedMessage.data(), QueuedMessage.size()) == static_cast<ssize_t>(QueuedMessage.size()), 24,
          "could not queue bad-destination probe message");
  const uint64_t InvalidRead =
    WafexGuestRead(Frame, static_cast<uint64_t>(Sockets[1]), GuestAddress(BackingSize + 0x1000), QueuedMessage.size());
  REQUIRE(IsError(InvalidRead, EFAULT), 25, "unmapped read destination did not return EFAULT");
  const uint64_t PreservedRead =
    WafexGuestRead(Frame, static_cast<uint64_t>(Sockets[1]), GuestAddress(SmallDestinationOffset), QueuedMessage.size());
  REQUIRE(PreservedRead == QueuedMessage.size(), 26, "bad destination consumed or changed the queued message");
  REQUIRE(std::memcmp(Backing.data() + SmallDestinationOffset, QueuedMessage.data(), QueuedMessage.size()) == 0, 27,
          "queued message bytes were not copied to the valid guest destination");

  Print("stage:pread-pwrite-64bit-offset\n", sizeof("stage:pread-pwrite-64bit-offset\n") - 1);
  const int File = ::open("/nonidentity-io-probe", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
  REQUIRE(File >= 0, 30, "could not create the temporary seekable file");
  constexpr int64_t FileOffset = (int64_t {1} << 32) + 0x1234;
  constexpr std::array<std::byte, 32> FilePayload {
    std::byte {0x01}, std::byte {0x23}, std::byte {0x45}, std::byte {0x67}, std::byte {0x89}, std::byte {0xab}, std::byte {0xcd},
    std::byte {0xef}, std::byte {0x10}, std::byte {0x32}, std::byte {0x54}, std::byte {0x76}, std::byte {0x98}, std::byte {0xba},
    std::byte {0xdc}, std::byte {0xfe}, std::byte {0xaa}, std::byte {0x55}, std::byte {0x5a}, std::byte {0xa5}, std::byte {0xf0},
    std::byte {0x0f}, std::byte {0x3c}, std::byte {0xc3}, std::byte {0x69}, std::byte {0x96}, std::byte {0x87}, std::byte {0x78},
    std::byte {0x42}, std::byte {0x24}, std::byte {0x18}, std::byte {0x81},
  };
  std::memcpy(Backing.data() + FileSourceOffset, FilePayload.data(), FilePayload.size());
  std::memset(Backing.data() + FileDestinationOffset, 0, FilePayload.size());
  REQUIRE(::lseek(File, 7, SEEK_SET) == 7, 31, "could not set file offset before pwrite");

  const uint64_t PwriteResult =
    WafexGuestPwrite(Frame, static_cast<uint64_t>(File), GuestAddress(FileSourceOffset), FilePayload.size(), FileOffset);
  REQUIRE(PwriteResult == FilePayload.size(), 32, "pwrite64 at an offset above 4 GiB failed");
  REQUIRE(::lseek(File, 0, SEEK_CUR) == 7, 33, "pwrite changed the file descriptor offset");
  const uint64_t PreadResult =
    WafexGuestPread(Frame, static_cast<uint64_t>(File), GuestAddress(FileDestinationOffset), FilePayload.size(), FileOffset);
  REQUIRE(PreadResult == FilePayload.size(), 34, "pread64 at an offset above 4 GiB failed");
  REQUIRE(std::memcmp(Backing.data() + FileDestinationOffset, FilePayload.data(), FilePayload.size()) == 0, 35,
          "pread64 returned data from the wrong offset");
  REQUIRE(::lseek(File, 0, SEEK_CUR) == 7, 36, "pread changed the file descriptor offset");

  (void)::close(File);
  (void)::unlink("/nonidentity-io-probe");
  (void)::close(Sockets[0]);
  (void)::close(Sockets[1]);
  Print("::vm-test::pass\n", sizeof("::vm-test::pass\n") - 1);
  return 0;
}
