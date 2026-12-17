// SPDX-License-Identifier: MIT
#define _GNU_SOURCE

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestIOVector.h"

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
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <span>
#include <sys/types.h>
#include <unistd.h>

namespace {
constexpr uint64_t GuestBase64 = 0x4000000000ULL;
constexpr uint32_t GuestBase32 = 0x10000000;
constexpr std::size_t BackingSize = 512 * 1024;
constexpr std::size_t DescriptorOffset = 0x1000;
constexpr std::size_t X64Source0Offset = 0x2000;
constexpr std::size_t X64Source1Offset = 0x2100;
constexpr std::size_t X64Destination0Offset = 0x2200;
constexpr std::size_t X64Destination1Offset = 0x2300;
constexpr std::size_t X32DescriptorOffset = 0x3000;
constexpr std::size_t X32Source0Offset = 0x4000;
constexpr std::size_t X32Source1Offset = 0x4100;
constexpr std::size_t X32Destination0Offset = 0x4200;
constexpr std::size_t X32Destination1Offset = 0x4300;
constexpr std::size_t PipeDescriptorOffset = 0x5000;
constexpr std::size_t PipeBufferOffset = 0x5100;
constexpr int64_t SparseOffset = (int64_t {1} << 32) + 0x1234;
constexpr uint32_t GuestReadWrite = FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write;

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

uint64_t GuestAddress64(std::size_t Offset) {
  return GuestBase64 + Offset;
}

uint32_t GuestAddress32(std::size_t Offset) {
  return GuestBase32 + static_cast<uint32_t>(Offset);
}

bool IsError(uint64_t Result, int Error) {
  return Result == static_cast<uint64_t>(-Error);
}

struct Iovec64 {
  uint64_t Base;
  uint64_t Length;
};

struct Iovec32 {
  uint32_t Base;
  uint32_t Length;
};

constexpr std::array<std::byte, 11> FirstBytes {
  std::byte {0x01}, std::byte {0x13}, std::byte {0x25}, std::byte {0x37}, std::byte {0x49}, std::byte {0x5b},
  std::byte {0x6d}, std::byte {0x7f}, std::byte {0x80}, std::byte {0x92}, std::byte {0xa4},
};
constexpr std::array<std::byte, 9> SecondBytes {
  std::byte {0xb6}, std::byte {0xc8}, std::byte {0xda}, std::byte {0xec}, std::byte {0xfe},
  std::byte {0x10}, std::byte {0x22}, std::byte {0x34}, std::byte {0x46},
};
} // namespace

int main() {
  using FEXCore::CPU::WasmGuestAddressSpace;

  Print("stage:nonidentity-preadv-frame-and-mappings\n", sizeof("stage:nonidentity-preadv-frame-and-mappings\n") - 1);
  WasmGuestAddressSpace AddressSpace;
  auto* Thread = ::new (ThreadStorage.data()) FEXCore::Core::InternalThreadState {};
  auto* Frame = Thread->CurrentFrame;
  Frame->Thread = Thread;
  Frame->WasmAddressSpace = &AddressSpace;

  const uint64_t BackingBase = reinterpret_cast<uintptr_t>(Backing.data());
  const std::array<WasmGuestAddressSpace::Mapping, 2> Mappings {{
    {GuestBase32, BackingSize, GuestReadWrite, BackingBase},
    {GuestBase64, BackingSize, GuestReadWrite, BackingBase},
  }};
  REQUIRE(AddressSpace.ReplaceMappings(Mappings) == 0, 10, "nonidentity mappings could not be published");
  FEXCore::CPU::WasmGuestExecutionScope Scope(Frame);

  Print("stage:raw-offset-width-rules\n", sizeof("stage:raw-offset-width-rules\n") - 1);
  int64_t Offset {};
  constexpr uint64_t WideX64Offset = (uint64_t {1} << 40) + 0x123456;
  REQUIRE(WafexGuestVectorOffsetFromRaw(WideX64Offset, 0xdeadbeef, 64, &Offset) == 0, 20,
          "x86-64 raw offset decode failed");
  REQUIRE(Offset == static_cast<int64_t>(WideX64Offset), 21, "x86-64 raw low word was truncated or high word was used");
  REQUIRE(WafexGuestVectorOffsetFromRaw(0x12345678, 1, 32, &Offset) == 0, 22, "x32 raw offset decode failed");
  REQUIRE(Offset == static_cast<int64_t>(0x112345678ULL), 23, "x32 position halves were not combined");
  REQUIRE(WafexGuestVectorOffsetFromRaw(UINT32_MAX, UINT32_MAX, 32, &Offset) == 0 && Offset == -1, 24,
          "negative x32 offset did not preserve its signed bit pattern");
  REQUIRE(WafexGuestVectorOffsetFromRaw(0, 0, 16, &Offset) == -EINVAL, 25, "unsupported guest word size was accepted");

  Print("stage:preadv-pwritev-x86-64-sparse-offset\n", sizeof("stage:preadv-pwritev-x86-64-sparse-offset\n") - 1);
  std::memcpy(Backing.data() + X64Source0Offset, FirstBytes.data(), FirstBytes.size());
  std::memcpy(Backing.data() + X64Source1Offset, SecondBytes.data(), SecondBytes.size());
  const std::array<Iovec64, 2> X64SourceIovecs {{
    {GuestAddress64(X64Source0Offset), FirstBytes.size()},
    {GuestAddress64(X64Source1Offset), SecondBytes.size()},
  }};
  const std::array<Iovec64, 2> X64DestinationIovecs {{
    {GuestAddress64(X64Destination0Offset), FirstBytes.size()},
    {GuestAddress64(X64Destination1Offset), SecondBytes.size()},
  }};
  std::memcpy(Backing.data() + DescriptorOffset, X64SourceIovecs.data(), sizeof(X64SourceIovecs));

  const int File = ::open("/nonidentity-preadv-probe", O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
  REQUIRE(File >= 0, 30, "could not create the positioned vector-I/O probe file");
  REQUIRE(::lseek(File, 7, SEEK_SET) == 7, 31, "could not set the file offset before pwritev");
  const uint64_t Pwrite64 = WafexGuestPwritev(Frame, File, GuestAddress64(DescriptorOffset), 2, SparseOffset, 64);
  REQUIRE(Pwrite64 == FirstBytes.size() + SecondBytes.size(), 32, "x86-64 pwritev at a sparse offset failed");
  REQUIRE(::lseek(File, 0, SEEK_CUR) == 7, 33, "pwritev changed the descriptor offset");

  std::memset(Backing.data() + X64Destination0Offset, 0, FirstBytes.size());
  std::memset(Backing.data() + X64Destination1Offset, 0, SecondBytes.size());
  std::memcpy(Backing.data() + DescriptorOffset, X64DestinationIovecs.data(), sizeof(X64DestinationIovecs));
  const uint64_t Pread64 = WafexGuestPreadv(Frame, File, GuestAddress64(DescriptorOffset), 2, SparseOffset, 64);
  REQUIRE(Pread64 == FirstBytes.size() + SecondBytes.size(), 34, "x86-64 preadv at a sparse offset failed");
  REQUIRE(std::memcmp(Backing.data() + X64Destination0Offset, FirstBytes.data(), FirstBytes.size()) == 0, 35,
          "x86-64 preadv returned the wrong first vector");
  REQUIRE(std::memcmp(Backing.data() + X64Destination1Offset, SecondBytes.data(), SecondBytes.size()) == 0, 36,
          "x86-64 preadv returned the wrong second vector");
  REQUIRE(::lseek(File, 0, SEEK_CUR) == 7, 37, "preadv changed the descriptor offset");

  Print("stage:x32-iovec-layout\n", sizeof("stage:x32-iovec-layout\n") - 1);
  const std::array<Iovec32, 2> X32SourceIovecs {{
    {GuestAddress32(X32Source0Offset), FirstBytes.size()},
    {GuestAddress32(X32Source1Offset), SecondBytes.size()},
  }};
  const std::array<Iovec32, 2> X32DestinationIovecs {{
    {GuestAddress32(X32Destination0Offset), FirstBytes.size()},
    {GuestAddress32(X32Destination1Offset), SecondBytes.size()},
  }};
  std::memcpy(Backing.data() + X32Source0Offset, FirstBytes.data(), FirstBytes.size());
  std::memcpy(Backing.data() + X32Source1Offset, SecondBytes.data(), SecondBytes.size());
  std::memcpy(Backing.data() + X32DescriptorOffset, X32SourceIovecs.data(), sizeof(X32SourceIovecs));
  constexpr int64_t X32Offset = 0x123456789LL;
  REQUIRE(WafexGuestPwritev(Frame, File, GuestAddress32(X32DescriptorOffset), 2, X32Offset, 32) ==
            FirstBytes.size() + SecondBytes.size(),
          40, "x32 pwritev with 32-bit iovec descriptors failed");
  std::memset(Backing.data() + X32Destination0Offset, 0, FirstBytes.size());
  std::memset(Backing.data() + X32Destination1Offset, 0, SecondBytes.size());
  std::memcpy(Backing.data() + X32DescriptorOffset, X32DestinationIovecs.data(), sizeof(X32DestinationIovecs));
  const uint64_t Pread32 = WafexGuestPreadv(Frame, File, GuestAddress32(X32DescriptorOffset), 2, X32Offset, 32);
  REQUIRE(Pread32 == FirstBytes.size() + SecondBytes.size(), 41, "x32 preadv with 32-bit iovec descriptors failed");
  REQUIRE(std::memcmp(Backing.data() + X32Destination0Offset, FirstBytes.data(), FirstBytes.size()) == 0, 42,
          "x32 preadv returned the wrong first vector");
  REQUIRE(std::memcmp(Backing.data() + X32Destination1Offset, SecondBytes.data(), SecondBytes.size()) == 0, 43,
          "x32 preadv returned the wrong second vector");

  Print("stage:negative-offset-and-nonseekable-errors\n", sizeof("stage:negative-offset-and-nonseekable-errors\n") - 1);
  REQUIRE(IsError(WafexGuestPreadv(Frame, File, GuestAddress64(DescriptorOffset), 2, -1, 64), EINVAL), 50,
          "negative preadv offset did not return EINVAL");
  REQUIRE(IsError(WafexGuestPwritev(Frame, File, GuestAddress64(DescriptorOffset), 2, -1, 64), EINVAL), 51,
          "negative pwritev offset did not return EINVAL");

  int Pipe[2] {-1, -1};
  REQUIRE(::pipe(Pipe) == 0, 52, "could not create a pipe for ESPIPE validation");
  std::memcpy(Backing.data() + PipeBufferOffset, FirstBytes.data(), FirstBytes.size());
  const Iovec64 PipeIovec {GuestAddress64(PipeBufferOffset), FirstBytes.size()};
  std::memcpy(Backing.data() + PipeDescriptorOffset, &PipeIovec, sizeof(PipeIovec));
  REQUIRE(::write(Pipe[1], SecondBytes.data(), SecondBytes.size()) == static_cast<ssize_t>(SecondBytes.size()), 53,
          "could not queue pipe data");
  REQUIRE(IsError(WafexGuestPreadv(Frame, Pipe[0], GuestAddress64(PipeDescriptorOffset), 1, 0, 64), ESPIPE), 54,
          "preadv on a pipe did not return ESPIPE");
  std::array<std::byte, SecondBytes.size()> PipeReadback {};
  REQUIRE(::read(Pipe[0], PipeReadback.data(), PipeReadback.size()) == static_cast<ssize_t>(PipeReadback.size()), 55,
          "failed preadv consumed pipe data");
  REQUIRE(PipeReadback == SecondBytes, 56, "pipe data changed after failed preadv");
  REQUIRE(IsError(WafexGuestPwritev(Frame, Pipe[1], GuestAddress64(PipeDescriptorOffset), 1, 0, 64), ESPIPE), 57,
          "pwritev on a pipe did not return ESPIPE");

  (void)::close(Pipe[0]);
  (void)::close(Pipe[1]);
  (void)::close(File);
  (void)::unlink("/nonidentity-preadv-probe");
  Print("::vm-test::pass\n", sizeof("::vm-test::pass\n") - 1);
  return 0;
}
