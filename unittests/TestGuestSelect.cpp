// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestEpollInternal.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestSelect.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <sys/time.h>
#include <unistd.h>

#define TEST_REQUIRE(cond)                                                     \
  do {                                                                         \
    if (!(cond)) {                                                             \
      std::fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, #cond);   \
      return 1;                                                                \
    }                                                                          \
  } while (false)

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY int Wasm64CopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY int Wasm64CopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Size == 0) {
    return 0;
  }
  if (!Dest || !Src) {
    return EFAULT;
  }
  std::memcpy(Dest, Src, Size);
  return 0;
}

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  int PipeFds[2] {-1, -1};
  TEST_REQUIRE(::pipe2(PipeFds, O_CLOEXEC | O_NONBLOCK) == 0);
  const char Byte = 's';
  TEST_REQUIRE(::write(PipeFds[1], &Byte, 1) == 1);

  // 1. Stack-buffer 64-bit select() path (nfds <= 1024).
  std::array<std::uint64_t, 16> ReadSet64 {};
  ReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] |= (1ULL << (PipeFds[0] % 64));
  struct timeval ZeroTimeout {0, 0};
  const std::uint64_t Res64 = WafexGuestSelect(
    &Frame, PipeFds[0] + 1, reinterpret_cast<std::uintptr_t>(ReadSet64.data()), 0, 0,
    reinterpret_cast<std::uintptr_t>(&ZeroTimeout));
  TEST_REQUIRE(Res64 == 1);
  TEST_REQUIRE((ReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] & (1ULL << (PipeFds[0] % 64))) != 0);

  // 2. Stack-buffer 32-bit select() path (nfds <= 1024).
  std::array<std::uint32_t, 32> ReadSet32 {};
  ReadSet32[static_cast<std::size_t>(PipeFds[0]) / 32] |= (1U << (PipeFds[0] % 32));
  struct {
    std::int32_t Seconds;
    std::int32_t Microseconds;
  } ZeroTimeout32 {0, 0};
  const std::uint64_t Res32 = WafexGuestSelect32(
    &Frame, PipeFds[0] + 1, reinterpret_cast<std::uintptr_t>(ReadSet32.data()), 0, 0,
    reinterpret_cast<std::uintptr_t>(&ZeroTimeout32));
  TEST_REQUIRE(Res32 == 1);
  TEST_REQUIRE((ReadSet32[static_cast<std::size_t>(PipeFds[0]) / 32] & (1U << (PipeFds[0] % 32))) != 0);

  // 3. Edge cases: null frame, negative nfds, zero nfds.
  TEST_REQUIRE(WafexGuestSelect(nullptr, 0, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
  TEST_REQUIRE(WafexGuestSelect(&Frame, -1, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EINVAL));
  TEST_REQUIRE(WafexGuestSelect(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&ZeroTimeout)) == 0);
  TEST_REQUIRE(WafexGuestSelect32(&Frame, -1, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EINVAL));
  TEST_REQUIRE(WafexGuestSelect32(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&ZeroTimeout32)) == 0);

  // 4. Heap-fallback 64-bit and 32-bit select() paths (nfds > 1024).
  constexpr int LargeNfds = 1025;
  std::array<std::uint64_t, 17> LargeReadSet64 {};
  LargeReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] |= (1ULL << (PipeFds[0] % 64));
  const std::uint64_t LargeRes64 = WafexGuestSelect(
    &Frame, LargeNfds, reinterpret_cast<std::uintptr_t>(LargeReadSet64.data()), 0, 0,
    reinterpret_cast<std::uintptr_t>(&ZeroTimeout));
  TEST_REQUIRE(LargeRes64 == 1);
  TEST_REQUIRE((LargeReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] & (1ULL << (PipeFds[0] % 64))) != 0);

  std::array<std::uint32_t, 33> LargeReadSet32 {};
  LargeReadSet32[static_cast<std::size_t>(PipeFds[0]) / 32] |= (1U << (PipeFds[0] % 32));
  const std::uint64_t LargeRes32 = WafexGuestSelect32(
    &Frame, LargeNfds, reinterpret_cast<std::uintptr_t>(LargeReadSet32.data()), 0, 0,
    reinterpret_cast<std::uintptr_t>(&ZeroTimeout32));
  TEST_REQUIRE(LargeRes32 == 1);
  TEST_REQUIRE((LargeReadSet32[static_cast<std::size_t>(PipeFds[0]) / 32] & (1U << (PipeFds[0] % 32))) != 0);

  // 5. GuestEpoll stack fast-path (<= 64 epoll_events) and RAII heap fallback (> 64).
  {
    std::array<struct epoll_event, FEX::HLE::EpollInternal::kGuestEpollStackEventCount> StackEvents {};
    FEX::HLE::EpollInternal::GuestEpollHeapAlloc HeapEvents {nullptr, &std::free};
    TEST_REQUIRE(FEX::HLE::EpollInternal::kGuestEpollStackEventCount == 64);
    TEST_REQUIRE(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(0, StackEvents.data(), StackEvents.size(), HeapEvents) == StackEvents.data());
    TEST_REQUIRE(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(1, StackEvents.data(), StackEvents.size(), HeapEvents) == StackEvents.data());
    TEST_REQUIRE(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(64, StackEvents.data(), StackEvents.size(), HeapEvents) == StackEvents.data());
    TEST_REQUIRE(HeapEvents == nullptr);

    auto* LargeEvents = FEX::HLE::EpollInternal::SelectGuestEpollBuffer(65, StackEvents.data(), StackEvents.size(), HeapEvents);
    TEST_REQUIRE(LargeEvents != nullptr && LargeEvents != StackEvents.data() && HeapEvents.get() == LargeEvents);

    const std::size_t OverflowCount = std::numeric_limits<std::size_t>::max() / sizeof(struct epoll_event) + 1;
    TEST_REQUIRE(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(OverflowCount, StackEvents.data(), StackEvents.size(), HeapEvents) == nullptr);

    const FEX::HLE::EpollInternal::LinuxX64EpollEvent GuestIn {EPOLLIN | EPOLLOUT, 0x123456789abcdef0ULL};
    const struct epoll_event Host = FEX::HLE::EpollInternal::ToHostEvent(GuestIn);
    const FEX::HLE::EpollInternal::LinuxX64EpollEvent GuestOut = FEX::HLE::EpollInternal::ToGuestEvent(Host);
    TEST_REQUIRE(GuestOut.Events == GuestIn.Events && GuestOut.Data == GuestIn.Data);

    using FEX::HLE::EpollInternal::EventLayout;
    for (auto Format : {EventLayout::ABI::Packed, EventLayout::ABI::Aligned}) {
      const EventLayout Layout {Format};
      const std::size_t Offset = Format == EventLayout::ABI::Packed ? 4 : 8;
      TEST_REQUIRE(Layout.Size() == Offset + 8);
      TEST_REQUIRE(Layout.MaxEvents() == INT_MAX / static_cast<int>(Offset + 8));
      const auto Bytes = Layout.ToGuestEvent(Host);
      std::uint64_t Payload {};
      std::memcpy(&Payload, Bytes.data() + Offset, sizeof(Payload));
      TEST_REQUIRE(Payload == GuestIn.Data);
      for (std::size_t I = 4; I < Offset; ++I) {
        TEST_REQUIRE(Bytes[I] == std::byte {});
      }
      const auto Restored = Layout.ToHostEvent(Bytes);
      TEST_REQUIRE(Restored.events == GuestIn.Events && Restored.data.u64 == GuestIn.Data);
    }
  }

  // 6. Timeout bounds/overflow, normalized usec, and 32-bit select args validation.
  {
    struct timeval NegSec {-1, 0};
    struct timeval NegUsec {0, -1};
    struct timeval OverflowTv {std::numeric_limits<time_t>::max(), 1'000'000};
    TEST_REQUIRE(WafexGuestSelect(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegSec)) ==
                 static_cast<std::uint64_t>(-EINVAL));
    TEST_REQUIRE(WafexGuestSelect(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegUsec)) ==
                 static_cast<std::uint64_t>(-EINVAL));
    TEST_REQUIRE(WafexGuestSelect(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&OverflowTv)) ==
                 static_cast<std::uint64_t>(-EINVAL));

    struct timeval NormTv {0, 1'000'000};
    ReadSet64.fill(0);
    ReadSet64[static_cast<std::size_t>(PipeFds[0]) / 64] |= (1ULL << (PipeFds[0] % 64));
    TEST_REQUIRE(WafexGuestSelect(&Frame, PipeFds[0] + 1, reinterpret_cast<std::uintptr_t>(ReadSet64.data()), 0, 0,
                                    reinterpret_cast<std::uintptr_t>(&NormTv)) == 1);

    struct {
      std::int32_t Seconds;
      std::int32_t Microseconds;
    } NegSec32 {-1, 0}, NegUsec32 {0, -1};
    TEST_REQUIRE(WafexGuestSelect32(nullptr, 0, 0, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    TEST_REQUIRE(WafexGuestSelect32(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegSec32)) ==
                 static_cast<std::uint64_t>(-EINVAL));
    TEST_REQUIRE(WafexGuestSelect32(&Frame, 0, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegUsec32)) ==
                 static_cast<std::uint64_t>(-EINVAL));

    TEST_REQUIRE(WafexGuestSelectArgs32(nullptr, 0) == static_cast<std::uint64_t>(-EFAULT));
    TEST_REQUIRE(WafexGuestSelectArgs32(&Frame, 0) == static_cast<std::uint64_t>(-EFAULT));
    TEST_REQUIRE(WafexGuestSelectArgs32(&Frame, UINTPTR_MAX - 3) == static_cast<std::uint64_t>(-EFAULT));

    // 7. UINTPTR_MAX wraparound on guest fd_set and timeval pointers fails fast with -EFAULT.
    TEST_REQUIRE(WafexGuestSelect(&Frame, 0, 0, 0, 0, UINTPTR_MAX - 3) == static_cast<std::uint64_t>(-EFAULT));
    TEST_REQUIRE(WafexGuestSelect(&Frame, 1, UINTPTR_MAX - 3, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    TEST_REQUIRE(WafexGuestSelect(&Frame, 1, 0, UINTPTR_MAX - 3, 0, 0) == static_cast<std::uint64_t>(-EFAULT));
    TEST_REQUIRE(WafexGuestSelect(&Frame, 1, 0, 0, UINTPTR_MAX - 3, 0) == static_cast<std::uint64_t>(-EFAULT));
    TEST_REQUIRE(WafexGuestSelect32(&Frame, 0, 0, 0, 0, UINTPTR_MAX - 3) == static_cast<std::uint64_t>(-EFAULT));
    TEST_REQUIRE(WafexGuestSelect32(&Frame, 1, UINTPTR_MAX - 3, 0, 0, 0) == static_cast<std::uint64_t>(-EFAULT));

    // 8. Negative NFDS returns -EINVAL cleanly (both with null and non-null timeout) and NFDS==0 skips fd_set copy.
    TEST_REQUIRE(WafexGuestSelect(&Frame, -1, UINTPTR_MAX - 3, 0, 0, 0) == static_cast<std::uint64_t>(-EINVAL));
    struct timeval NegNfdsTv {0, 0};
    TEST_REQUIRE(WafexGuestSelect(&Frame, -1, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&NegNfdsTv)) ==
                 static_cast<std::uint64_t>(-EINVAL));
    TEST_REQUIRE(WafexGuestSelect(&Frame, 0, UINTPTR_MAX - 3, UINTPTR_MAX - 3, UINTPTR_MAX - 3,
                                    reinterpret_cast<std::uintptr_t>(&NegNfdsTv)) == 0);
    TEST_REQUIRE(WafexGuestSelect32(&Frame, -1, UINTPTR_MAX - 3, 0, 0, 0) == static_cast<std::uint64_t>(-EINVAL));
    struct {
      std::int32_t Seconds;
      std::int32_t Microseconds;
    } ZeroTv32 {0, 0};
    TEST_REQUIRE(WafexGuestSelect32(&Frame, -1, 0, 0, 0, reinterpret_cast<std::uintptr_t>(&ZeroTv32)) ==
                 static_cast<std::uint64_t>(-EINVAL));
    TEST_REQUIRE(WafexGuestSelect32(&Frame, 0, UINTPTR_MAX - 3, UINTPTR_MAX - 3, UINTPTR_MAX - 3,
                                      reinterpret_cast<std::uintptr_t>(&ZeroTv32)) == 0);
    TEST_REQUIRE(ZeroTv32.Seconds == 0 && ZeroTv32.Microseconds == 0);
  }

  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    auto ReadText = [&RepoRoot](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      return In.is_open() ? std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>())
                          : std::string {};
    };

    const std::string SeccompSrc = ReadText("Source/Tools/LinuxEmulation/LinuxSyscalls/Seccomp/SeccompEmulator.cpp");
    TEST_REQUIRE(!SeccompSrc.empty());
    TEST_REQUIRE(SeccompSrc.find("FaultSafeUserMemAccess::CopyFromUser(&Action, action, sizeof(Action))") != std::string::npos);
    TEST_REQUIRE(SeccompSrc.find("FaultSafeUserMemAccess::CopyToUser(sizes, &Sizes, sizeof(Sizes))") != std::string::npos);
    TEST_REQUIRE(SeccompSrc.find("if (Ptr == MAP_FAILED)") != std::string::npos);
    TEST_REQUIRE(SeccompSrc.find("if (::mprotect(Ptr, SFilter.CodeSize, PROT_READ | PROT_EXEC) != 0)") != std::string::npos);
    TEST_REQUIRE(SeccompSrc.find("std::atomic_ref<uint64_t>(OldFilter->RefCount).fetch_sub(1);") != std::string::npos);

    const std::string X32SigSrc = ReadText("Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Signals.cpp");
    TEST_REQUIRE(!X32SigSrc.empty());
    TEST_REQUIRE(X32SigSrc.find("if (static_cast<int64_t>(Result) >= 0 && info)") != std::string::npos);
    TEST_REQUIRE(X32SigSrc.find("if (Result != -1) {\n                                FaultSafeUserMemAccess::VerifyIsWritable(info") ==
                 std::string::npos);

    const std::string X64SemSrc = ReadText("Source/Tools/LinuxEmulation/LinuxSyscalls/x64/Semaphore.cpp");
    TEST_REQUIRE(!X64SemSrc.empty());
    TEST_REQUIRE(X64SemSrc.find("IPC_SET only reads the caller's semid64_ds buffer") != std::string::npos);
  }

  (void)::close(PipeFds[0]);
  (void)::close(PipeFds[1]);
  return 0;
}
