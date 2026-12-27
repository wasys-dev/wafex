// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestEpollInternal.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "wafex/GuestFutexValidation.h"
#include "wafex/GuestIOBounce.h"
#include "wafex/GuestIOVectorValidation.h"
#include "Tools/LinuxEmulation/GuestMiscSyscalls.h"
#include "wafex/GuestPollBuffer.h"
#include "wafex/GuestSocketValidation.h"
#include "wafex/GuestTimeValidation.h"
#include "wafex/GuestPathCopy.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <linux/limits.h>
#include <linux/membarrier.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
} // namespace FEXCore::CPU

namespace {
std::uint64_t Err(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}
} // namespace

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  // 1. remap_file_pages -> ENOSYS.
  assert(WafexGuestRemapFilePages64(&Frame, 0x10000, 0x1000, 0, 0, 0) == Err(ENOSYS));

  // 2. pkey_alloc / pkey_free.
  assert(WafexGuestPkeyAlloc64(&Frame, 0, 0) == Err(ENOSYS));
  assert(WafexGuestPkeyAlloc64(&Frame, 1, 0) == Err(EINVAL));
  assert(WafexGuestPkeyAlloc64(&Frame, 0, 0x10) == Err(EINVAL));
  assert(WafexGuestPkeyFree64(&Frame, 0) == Err(EINVAL));

  // 3. membarrier: bad flags -> EINVAL, MEMBARRIER_CMD_QUERY succeeds (>= 0) or ENOSYS.
  assert(WafexGuestMembarrier64(&Frame, MEMBARRIER_CMD_QUERY, 1) == Err(EINVAL));
  const auto QueryRes = WafexGuestMembarrier64(&Frame, MEMBARRIER_CMD_QUERY, 0);
  assert(static_cast<std::int64_t>(QueryRes) >= 0 || QueryRes == Err(ENOSYS));

  // 4. mlockall / munlockall.
  assert(WafexGuestMlockall64(&Frame, 0) == Err(EINVAL));
  assert(WafexGuestMlockall64(&Frame, MCL_ONFAULT) == Err(EINVAL));
  assert(WafexGuestMlockall64(&Frame, 0x1000) == Err(EINVAL));
  assert(WafexGuestMlockall64(&Frame, MCL_CURRENT | MCL_FUTURE) == 0);
  assert(WafexGuestMunlockall64(&Frame) == 0);

  // 5. GuestIO stack bounce buffer avoids heap allocation for <= 4 KiB I/O.
  {
    std::byte Dummy {};
    std::byte StackBuf[FEX::HLE::kGuestIOStackBounceSize] {};
    FEX::HLE::GuestIOBounceBuffer HeapAlloc {nullptr};

    assert(FEX::HLE::SelectGuestIOBounceBuffer(0, &Dummy, StackBuf, sizeof(StackBuf), HeapAlloc) == &Dummy);
    assert(HeapAlloc == nullptr);

    assert(FEX::HLE::SelectGuestIOBounceBuffer(1, &Dummy, StackBuf, sizeof(StackBuf), HeapAlloc) == StackBuf);
    assert(HeapAlloc == nullptr);

    assert(FEX::HLE::SelectGuestIOBounceBuffer(sizeof(StackBuf), &Dummy, StackBuf, sizeof(StackBuf), HeapAlloc) == StackBuf);
    assert(HeapAlloc == nullptr);

    std::byte* Big = FEX::HLE::SelectGuestIOBounceBuffer(sizeof(StackBuf) + 1, &Dummy, StackBuf, sizeof(StackBuf), HeapAlloc);
    assert(Big != nullptr && Big != StackBuf && HeapAlloc.get() == Big);
  }

  // 6. GuestIOVector stack vector buffer avoids heap allocation for <= 16 iovecs.
  {
    std::uint64_t StackVec[FEX::HLE::kGuestIOVectorStackCount] {};
    FEX::HLE::GuestIOHeapAlloc<std::uint64_t> HeapVec {nullptr};

    assert(FEX::HLE::SelectGuestIOBuffer(1, StackVec, FEX::HLE::kGuestIOVectorStackCount, HeapVec) == StackVec);
    assert(HeapVec == nullptr);

    assert(FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount, StackVec, FEX::HLE::kGuestIOVectorStackCount, HeapVec) == StackVec);
    assert(HeapVec == nullptr);

    std::uint64_t* BigVec = FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount + 1, StackVec, FEX::HLE::kGuestIOVectorStackCount, HeapVec);
    assert(BigVec != nullptr && BigVec != StackVec && HeapVec.get() == BigVec);

    struct TwoWordVec {
      std::uint64_t Base;
      std::uint64_t Length;
    };
    TwoWordVec MsgVecStack[FEX::HLE::kGuestIOVectorStackCount] {};
    FEX::HLE::GuestIOHeapAlloc<TwoWordVec> MsgVecHeap {nullptr};
    assert(FEX::HLE::SelectGuestIOBuffer(1, MsgVecStack, FEX::HLE::kGuestIOVectorStackCount, MsgVecHeap) == MsgVecStack);
    assert(MsgVecHeap == nullptr);
    assert(FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount, MsgVecStack, FEX::HLE::kGuestIOVectorStackCount,
                                         MsgVecHeap) == MsgVecStack);
    assert(MsgVecHeap == nullptr);
    TwoWordVec* MsgVecBig =
      FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount + 1, MsgVecStack, FEX::HLE::kGuestIOVectorStackCount, MsgVecHeap);
    assert(MsgVecBig != nullptr && MsgVecBig != MsgVecStack && MsgVecHeap.get() == MsgVecBig);
  }

  // 7. Chunked guest path copy reduces CopyFromUser calls on hot path syscalls (newfstatat).
  {
    const char LongPath[] = "/usr/lib/x86_64-linux-gnu/wine/x86_64-windows/dxvk_d3d11_triangle_long_path_test_0123456789";
    char Page[4096] {};
    std::memcpy(Page, LongPath, sizeof(LongPath));
    char Out[256] {};
    std::size_t Calls = 0;
    auto MemCopy = [&](std::uint64_t Addr, char* Dst, std::size_t Size) noexcept -> int {
      ++Calls;
      if (Addr >= sizeof(Page) || Size > sizeof(Page) - Addr) {
        return EFAULT;
      }
      std::memcpy(Dst, Page + Addr, Size);
      return 0;
    };
    assert(FEX::HLE::CopyGuestPathChunked(0, Out, sizeof(Out), MemCopy) == 0);
    assert(std::strcmp(Out, LongPath) == 0);
    assert(Calls <= 2);

    // Page-boundary clamp: string at 0x1FFE ("a\0") must not read across 0x2000.
    std::size_t PageCalls = 0;
    char PageOut[16] {};
    auto PageCopy = [&](std::uint64_t Addr, char* Dst, std::size_t Size) noexcept -> int {
      ++PageCalls;
      assert(Addr >= 0x1FFEu && Addr + Size <= 0x2000u);
      static constexpr char kTail[2] {'a', '\0'};
      std::memcpy(Dst, kTail + (Addr - 0x1FFEu), Size);
      return 0;
    };
    assert(FEX::HLE::CopyGuestPathChunked(0x1FFEu, PageOut, sizeof(PageOut), PageCopy) == 0);
    assert(std::strcmp(PageOut, "a") == 0);
    assert(PageCalls == 1);

    // Sub-page fault fallback: NUL before fault succeeds; missing NUL returns EFAULT.
    char SubOut[16] {};
    auto SubCopy = [&](std::uint64_t Addr, char* Dst, std::size_t Size) noexcept -> int {
      if (Addr + Size > 3u) {
        return EFAULT;
      }
      static constexpr char kSub[3] {'o', 'k', '\0'};
      std::memcpy(Dst, kSub + Addr, Size);
      return 0;
    };
    assert(FEX::HLE::CopyGuestPathChunked(0, SubOut, sizeof(SubOut), SubCopy) == 0);
    assert(std::strcmp(SubOut, "ok") == 0);
    assert(FEX::HLE::CopyGuestPathChunked(0, SubOut, 2, [&](std::uint64_t, char* Dst, std::size_t Size) noexcept {
             std::memset(Dst, 'x', Size);
             return 0;
           }) == ENAMETOOLONG);

    // Direct-buffer copy handles empty path (AT_EMPTY_PATH) and multi-chunk (> 64B) path.
    char EmptyOut[8] {'x', 'y', 'z'};
    assert(FEX::HLE::CopyGuestPathChunked(0x2000, EmptyOut, sizeof(EmptyOut),
                                          [&](std::uint64_t Addr, char* Dst, std::size_t Size) noexcept {
                                            assert(Addr == 0x2000);
                                            assert(Size == sizeof(EmptyOut));
                                            Dst[0] = '\0';
                                            return 0;
                                          }) == 0);
    assert(EmptyOut[0] == '\0');

    char MultiChunkPath[320] {};
    for (std::size_t I = 0; I < 90; ++I) {
      MultiChunkPath[I] = static_cast<char>('a' + (I % 26));
    }
    MultiChunkPath[90] = '\0';
    char LongOut[512] {};
    std::size_t SingleChunk90Calls = 0;
    assert(FEX::HLE::CopyGuestPathChunked(0x3000, LongOut, sizeof(LongOut),
                                          [&](std::uint64_t Addr, char* Dst, std::size_t Size) noexcept {
                                            ++SingleChunk90Calls;
                                            std::memcpy(Dst, MultiChunkPath + (Addr - 0x3000), Size);
                                            return 0;
                                          }) == 0);
    assert(SingleChunk90Calls == 1);
    assert(std::strcmp(LongOut, MultiChunkPath) == 0);

    for (std::size_t I = 0; I < 300; ++I) {
      MultiChunkPath[I] = static_cast<char>('a' + (I % 26));
    }
    MultiChunkPath[300] = '\0';
    std::size_t MultiChunk300Calls = 0;
    assert(FEX::HLE::CopyGuestPathChunked(0x3000, LongOut, sizeof(LongOut),
                                          [&](std::uint64_t Addr, char* Dst, std::size_t Size) noexcept {
                                            ++MultiChunk300Calls;
                                            std::memcpy(Dst, MultiChunkPath + (Addr - 0x3000), Size);
                                            return 0;
                                          }) == 0);
    assert(MultiChunk300Calls == 2);
    assert(std::strcmp(LongOut, MultiChunkPath) == 0);
  }

  // 8. GuestPoll stack buffer avoids heap allocation for <= 30 pollfds and validates address range.
  {
    struct pollfd StackFds[FEX::HLE::kGuestPollStackFDCount] {};
    FEX::HLE::GuestPollHeapAlloc HeapFds {nullptr, &std::free};

    assert(FEX::HLE::SelectGuestPollBuffer(0, StackFds, FEX::HLE::kGuestPollStackFDCount, HeapFds) == StackFds);
    assert(HeapFds == nullptr);

    assert(FEX::HLE::SelectGuestPollBuffer(16, StackFds, FEX::HLE::kGuestPollStackFDCount, HeapFds) == StackFds);
    assert(HeapFds == nullptr);

    assert(FEX::HLE::SelectGuestPollBuffer(FEX::HLE::kGuestPollStackFDCount, StackFds, FEX::HLE::kGuestPollStackFDCount, HeapFds) == StackFds);
    assert(HeapFds == nullptr);

    struct pollfd* BigFds =
      FEX::HLE::SelectGuestPollBuffer(FEX::HLE::kGuestPollStackFDCount + 1, StackFds, FEX::HLE::kGuestPollStackFDCount, HeapFds);
    assert(BigFds != nullptr && BigFds != StackFds && HeapFds.get() == BigFds);

    assert(FEX::HLE::GuestPollRangeFits(std::numeric_limits<std::uint64_t>::max() - 7, 8));
    assert(!FEX::HLE::GuestPollRangeFits(std::numeric_limits<std::uint64_t>::max() - 6, 8));
  }

  // 8b. GuestEpoll stack buffer avoids heap allocation for <= 64 epoll_events.
  {
    struct epoll_event StackEvents[FEX::HLE::EpollInternal::kGuestEpollStackEventCount] {};
    FEX::HLE::EpollInternal::GuestEpollHeapAlloc HeapEvents {nullptr, &std::free};

    assert(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(1, StackEvents, FEX::HLE::EpollInternal::kGuestEpollStackEventCount,
                                                           HeapEvents) == StackEvents);
    assert(HeapEvents == nullptr);

    assert(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(
             FEX::HLE::EpollInternal::kGuestEpollStackEventCount, StackEvents, FEX::HLE::EpollInternal::kGuestEpollStackEventCount,
             HeapEvents) == StackEvents);
    assert(HeapEvents == nullptr);

    struct epoll_event* BigEvents = FEX::HLE::EpollInternal::SelectGuestEpollBuffer(
      FEX::HLE::EpollInternal::kGuestEpollStackEventCount + 1, StackEvents, FEX::HLE::EpollInternal::kGuestEpollStackEventCount, HeapEvents);
    assert(BigEvents != nullptr && BigEvents != StackEvents && HeapEvents.get() == BigEvents);

    assert(FEX::HLE::EpollInternal::SelectGuestEpollBuffer(
             std::numeric_limits<std::size_t>::max(), StackEvents, FEX::HLE::EpollInternal::kGuestEpollStackEventCount, HeapEvents) ==
           nullptr);
  }

  // 9. GuestTimeValidation fast-fail clock-id and timespec checks.
  {
    assert(FEX::HLE::IsKnownValidClockId(CLOCK_REALTIME));
    assert(FEX::HLE::IsKnownValidClockId(CLOCK_MONOTONIC));
    assert(!FEX::HLE::IsKnownValidClockId(-1));
    assert(!FEX::HLE::IsKnownValidClockId(999));

    assert(FEX::HLE::IsValidTimespecValues(0, 0));
    assert(FEX::HLE::IsValidTimespecValues(1, 999'999'999));
    assert(!FEX::HLE::IsValidTimespecValues(-1, 0));
    assert(!FEX::HLE::IsValidTimespecValues(0, -1));
    assert(!FEX::HLE::IsValidTimespecValues(0, 1'000'000'000));
  }

  // 10. GuestSocketValidation sockaddr length and I/O clamp checks.
  {
    assert(FEX::HLE::IsValidGuestSockaddrLength(0));
    assert(FEX::HLE::IsValidGuestSockaddrLength(FEX::HLE::kGuestSockaddrStorageSize));
    assert(!FEX::HLE::IsValidGuestSockaddrLength(FEX::HLE::kGuestSockaddrStorageSize + 1));
    assert(!FEX::HLE::IsValidGuestSockaddrLength(static_cast<std::uint32_t>(-1)));

    std::size_t Amount = 0;
    assert(FEX::HLE::ClampGuestSocketIOAmount(0, Amount) && Amount == 0);
    assert(FEX::HLE::ClampGuestSocketIOAmount(256, Amount) && Amount == 256);
    assert(FEX::HLE::ClampGuestSocketIOAmount(FEX::HLE::kGuestSocketMaxSSIZE, Amount) &&
           Amount == FEX::HLE::kGuestSocketMaxRWCount);
    assert(!FEX::HLE::ClampGuestSocketIOAmount(FEX::HLE::kGuestSocketMaxSSIZE + 1, Amount));
  }

  // 11. GuestIOVectorValidation range and argument fast-fail checks.
  {
    assert(FEX::HLE::IsNumericallyValidGuestIOVectorRange(0x1000, 16, 64));
    assert(!FEX::HLE::IsNumericallyValidGuestIOVectorRange(UINT64_MAX - 8, 16, 64));
    assert(FEX::HLE::IsNumericallyValidGuestIOVectorRange(0xFFFF0000ULL, 0x10000ULL, 32));
    assert(!FEX::HLE::IsNumericallyValidGuestIOVectorRange(0xFFFF0000ULL, 0x10001ULL, 32));

    assert(FEX::HLE::ValidateGuestVectorIOArgs(64, 0, false, 0, false, 0) == 0);
    assert(FEX::HLE::ValidateGuestVectorIOArgs(64, 1, false, 0, false, 0) == EFAULT);
    assert(FEX::HLE::ValidateGuestVectorIOArgs(64, FEX::HLE::kGuestIOVectorMax + 1, false, 0, false, 0x1000) == EINVAL);
    assert(FEX::HLE::ValidateGuestVectorIOArgs(64, 1, true, -1, false, 0x1000) == EINVAL);
    assert(FEX::HLE::ValidateGuestVectorIOArgs(64, 1, true, -1, true, 0x1000) == 0);
    assert(FEX::HLE::ValidateGuestVectorIOArgs(16, 1, false, 0, false, 0x1000) == EINVAL);
  }

  // 12. GuestFutexValidation alignment, timeout, and requeue count checks.
  {
    constexpr std::uint64_t kTaskMax = std::uint64_t {1} << 47;
    assert(FEX::HLE::ValidateGuestFutexAddress(0x1000, kTaskMax) == 0);
    assert(FEX::HLE::ValidateGuestFutexAddress(0x1002, kTaskMax) == EINVAL);
    assert(FEX::HLE::ValidateGuestFutexAddress(kTaskMax - 3, kTaskMax) == EINVAL);
    assert(FEX::HLE::ValidateGuestFutexAddress(kTaskMax, kTaskMax) == EFAULT);

    assert(FEX::HLE::IsValidGuestFutexTimespec(0, 0));
    assert(FEX::HLE::IsValidGuestFutexTimespec(10, 999'999'999));
    assert(!FEX::HLE::IsValidGuestFutexTimespec(-1, 0));
    assert(!FEX::HLE::IsValidGuestFutexTimespec(0, -1));
    assert(!FEX::HLE::IsValidGuestFutexTimespec(0, 1'000'000'000));

    assert(FEX::HLE::ValidateGuestFutexRequeueCounts(1, 2) == 0);
    assert(FEX::HLE::ValidateGuestFutexRequeueCounts(static_cast<std::uint32_t>(-1), 0) == EINVAL);
    assert(FEX::HLE::ValidateGuestFutexRequeueCounts(1, static_cast<std::uint32_t>(-1)) == EINVAL);
  }

  // 13. GuestPathCopy edge cases: empty path, exact PATH_MAX (4096), null HostBuffer, wraparound.
  {
    char EmptyOut[16] {'x', 'y'};
    std::size_t EmptyCalls = 0;
    assert(FEX::HLE::CopyGuestPathChunked(0x1000, EmptyOut, sizeof(EmptyOut),
                                          [&](std::uint64_t, char* Dst, std::size_t Size) noexcept {
                                            ++EmptyCalls;
                                            std::memset(Dst, '\0', Size);
                                            return 0;
                                          }) == 0);
    assert(EmptyOut[0] == '\0' && EmptyCalls == 1);

    constexpr std::size_t kPathMax = 4096;
    char PathMaxBuf[kPathMax] {};
    auto ExactFitCopy = [&](std::uint64_t Addr, char* Dst, std::size_t Size) noexcept {
      const std::size_t Base = static_cast<std::size_t>(Addr - 0x10000ULL);
      for (std::size_t i = 0; i < Size; ++i) {
        Dst[i] = (Base + i == kPathMax - 1) ? '\0' : 'a';
      }
      return 0;
    };
    assert(FEX::HLE::CopyGuestPathChunked(0x10000ULL, PathMaxBuf, kPathMax, ExactFitCopy) == 0);
    assert(std::strlen(PathMaxBuf) == kPathMax - 1);

    auto TooLongCopy = [&](std::uint64_t, char* Dst, std::size_t Size) noexcept {
      std::memset(Dst, 'a', Size);
      return 0;
    };
    assert(FEX::HLE::CopyGuestPathChunked(0x10000ULL, PathMaxBuf, kPathMax, TooLongCopy) == ENAMETOOLONG);

    assert(FEX::HLE::CopyGuestPathChunked(0x1000, nullptr, 16, TooLongCopy) == EFAULT);
    assert(FEX::HLE::CopyGuestPathChunked(UINT64_MAX - 1, EmptyOut, 16, TooLongCopy) == EFAULT);
  }

  // 14. Directory / xattr stack-bounce fast path avoids heap allocation up to 4 KiB.
  {
    constexpr std::uint32_t kMaxBatchBytes = 64 * 1024;
    auto SelectDirBatch = [&](std::uint32_t Count, std::byte* Dummy, std::byte* Stack, std::size_t StackCap,
                              FEX::HLE::GuestIOBounceBuffer& Heap) noexcept {
      const std::uint32_t Batch = Count < kMaxBatchBytes ? Count : kMaxBatchBytes;
      return FEX::HLE::SelectGuestIOBounceBuffer(static_cast<std::size_t>(Batch), Dummy, Stack, StackCap, Heap);
    };

    std::byte Dummy {};
    std::byte Stack[FEX::HLE::kGuestIOStackBounceSize] {};
    FEX::HLE::GuestIOBounceBuffer Heap {nullptr};

    assert(SelectDirBatch(0, &Dummy, Stack, sizeof(Stack), Heap) == &Dummy && Heap == nullptr);
    assert(SelectDirBatch(512, &Dummy, Stack, sizeof(Stack), Heap) == Stack && Heap == nullptr);
    assert(SelectDirBatch(FEX::HLE::kGuestIOStackBounceSize, &Dummy, Stack, sizeof(Stack), Heap) == Stack && Heap == nullptr);

    std::byte* Heap4097 = SelectDirBatch(FEX::HLE::kGuestIOStackBounceSize + 1, &Dummy, Stack, sizeof(Stack), Heap);
    assert(Heap4097 != nullptr && Heap4097 != Stack && Heap.get() == Heap4097);

    std::byte* HeapClamped = SelectDirBatch(1024 * 1024, &Dummy, Stack, sizeof(Stack), Heap);
    assert(HeapClamped != nullptr && HeapClamped != Stack && Heap.get() == HeapClamped);
  }

  // 15. GuestProcMaps ReadMappingPath uses stack PATH_MAX buffer without heap vector.
  {
    char TempPath[] = "/tmp/fex-procmaps-test-XXXXXX";
    const int FD = ::mkstemp(TempPath);
    assert(FD >= 0);
    struct TempFileGuard {
      int FD;
      const char* Path;
      ~TempFileGuard() {
        if (FD >= 0) ::close(FD);
        if (Path) ::unlink(Path);
      }
    } Guard{FD, TempPath};
    char LinkPath[64];
    const int LinkLen = std::snprintf(LinkPath, sizeof(LinkPath), "/proc/self/fd/%d", FD);
    assert(LinkLen > 0 && static_cast<std::size_t>(LinkLen) < sizeof(LinkPath));
    char Buffer[PATH_MAX];
    const ssize_t ReadLen = ::readlink(LinkPath, Buffer, sizeof(Buffer));
    assert(ReadLen > 0 && static_cast<std::size_t>(ReadLen) < sizeof(Buffer));
    assert(std::string(Buffer, static_cast<std::size_t>(ReadLen)) == TempPath);

    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string MapsPath = TestFile.substr(0, Pos) + "Source/Tools/LinuxEmulation/GuestProcMaps.cpp";
    FILE* FP = std::fopen(MapsPath.c_str(), "rb");
    assert(FP != nullptr);
    std::string MapsSrc;
    char Chunk[4096];
    while (std::size_t N = std::fread(Chunk, 1, sizeof(Chunk), FP)) {
      MapsSrc.append(Chunk, N);
    }
    std::fclose(FP);
    const std::size_t FnPos = MapsSrc.find("int ReadMappingPath(");
    assert(FnPos != std::string::npos);
    const std::size_t FnEnd = MapsSrc.find("\n}\n", FnPos);
    assert(FnEnd != std::string::npos);
    const std::string FnBody = MapsSrc.substr(FnPos, FnEnd - FnPos);
    assert(FnBody.find("char Buffer[PATH_MAX];") != std::string::npos);
    assert(FnBody.find("std::vector<char>") == std::string::npos);
  }

  // 16. GuestSocket.cpp uses stack sockaddr_storage + SelectGuestIOBounceBuffer and bounds checks.
  {
    assert(FEX::HLE::IsValidGuestSockaddrLength(0));
    assert(FEX::HLE::IsValidGuestSockaddrLength(FEX::HLE::kGuestSockaddrStorageSize));
    assert(!FEX::HLE::IsValidGuestSockaddrLength(FEX::HLE::kGuestSockaddrStorageSize + 1));
    assert(!FEX::HLE::IsValidGuestSockaddrLength(static_cast<std::uint32_t>(-1)));

    std::size_t Clamped = 0;
    assert(FEX::HLE::ClampGuestSocketIOAmount(0, Clamped) && Clamped == 0);
    assert(FEX::HLE::ClampGuestSocketIOAmount(FEX::HLE::kGuestSocketMaxRWCount + 123, Clamped) &&
           Clamped == FEX::HLE::kGuestSocketMaxRWCount);
    assert(FEX::HLE::ClampGuestSocketIOAmount(FEX::HLE::kGuestSocketMaxSSIZE, Clamped) &&
           Clamped == FEX::HLE::kGuestSocketMaxRWCount);
    assert(!FEX::HLE::ClampGuestSocketIOAmount(FEX::HLE::kGuestSocketMaxSSIZE + 1, Clamped));

    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string SocketPath = TestFile.substr(0, Pos) + "Source/Tools/LinuxEmulation/GuestSocket.cpp";
    FILE* FP = std::fopen(SocketPath.c_str(), "rb");
    assert(FP != nullptr);
    std::string SocketSrc;
    char Chunk[4096];
    while (std::size_t N = std::fread(Chunk, 1, sizeof(Chunk), FP)) {
      SocketSrc.append(Chunk, N);
    }
    std::fclose(FP);
    assert(SocketSrc.find("FEX::HLE::SelectGuestIOBounceBuffer") != std::string::npos);
    assert(SocketSrc.find("sockaddr_storage HostAddress {};") != std::string::npos);
    assert(SocketSrc.find("std::malloc") == std::string::npos);
    assert(SocketSrc.find("std::vector") == std::string::npos);
  }

  // 17. GuestXAttr / GuestXattrAt / GuestXAttrWrite use stack bounce buffers with RAII heap fallback.
  {
    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    const auto ReadFileStr = [](const std::string& Path) {
      FILE* FP = std::fopen(Path.c_str(), "rb");
      assert(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };

    const std::string XAttrSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestXAttr.cpp");
    assert(XAttrSrc.find("constexpr std::size_t kStackXAttrBounceBytes = 512;") != std::string::npos);
    assert(XAttrSrc.find("std::vector") == std::string::npos);

    const std::string XAttrWriteSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestXAttrWrite.cpp");
    assert(XAttrWriteSrc.find("constexpr std::size_t kStackXAttrWriteBytes = 512;") != std::string::npos);
    assert(XAttrWriteSrc.find("std::vector") == std::string::npos);

    const std::string XAttrAtSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestXattrAt.cpp");
    assert(XAttrAtSrc.find("SelectGuestIOBounceBuffer") != std::string::npos);
    assert(XAttrAtSrc.find("kGuestIOStackBounceSize") != std::string::npos);
    assert(XAttrAtSrc.find("std::vector") == std::string::npos);

    std::byte Dummy {};
    std::byte Stack[512] {};
    FEX::HLE::GuestIOBounceBuffer Heap {nullptr};
    assert(FEX::HLE::SelectGuestIOBounceBuffer(0, &Dummy, Stack, sizeof(Stack), Heap) == &Dummy);
    assert(FEX::HLE::SelectGuestIOBounceBuffer(512, &Dummy, Stack, sizeof(Stack), Heap) == Stack && Heap == nullptr);
    std::byte* Large = FEX::HLE::SelectGuestIOBounceBuffer(513, &Dummy, Stack, sizeof(Stack), Heap);
    assert(Large != nullptr && Large != Stack && Heap.get() == Large);
  }

  // 18. GuestPosixTimer.cpp and GuestTimerFD.cpp have zero heap allocations and enforce 32/64-bit bounds.
  {
    std::string TestFile(__FILE__);
    const std::size_t Pos = TestFile.rfind("unittests/");
    assert(Pos != std::string::npos);
    const std::string Root = TestFile.substr(0, Pos);
    const auto ReadFileStr = [](const std::string& Path) {
      FILE* FP = std::fopen(Path.c_str(), "rb");
      assert(FP != nullptr);
      std::string Out;
      char Buf[4096];
      while (std::size_t N = std::fread(Buf, 1, sizeof(Buf), FP)) {
        Out.append(Buf, N);
      }
      std::fclose(FP);
      return Out;
    };

    const std::string PosixTimerSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestPosixTimer.cpp");
    assert(PosixTimerSrc.find("std::malloc") == std::string::npos);
    assert(PosixTimerSrc.find("std::vector") == std::string::npos);
    assert(PosixTimerSrc.find("Address <= UINT32_MAX") != std::string::npos);
    assert(PosixTimerSrc.find("sizeof(GuestSigevent64) == 64") != std::string::npos);
    assert(PosixTimerSrc.find("sizeof(GuestSigevent32) == 64") != std::string::npos);
    assert(PosixTimerSrc.find("FitsGuestRange64") != std::string::npos);
    assert(PosixTimerSrc.find("FitsGuestRange32") != std::string::npos);

    const std::string TimerFDSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestTimerFD.cpp");
    assert(TimerFDSrc.find("std::malloc") == std::string::npos);
    assert(TimerFDSrc.find("std::vector") == std::string::npos);
    assert(TimerFDSrc.find("FitsGuestRange64") != std::string::npos);
    assert(TimerFDSrc.find("FitsGuestRange32") != std::string::npos);
    assert(TimerFDSrc.find("sizeof(GuestItimerspec64) == 32") != std::string::npos);
    assert(TimerFDSrc.find("sizeof(GuestItimerspec32) == 16") != std::string::npos);

    // 19. GuestFileAttributes and GuestFilePosition use stack/fixed-width paths and guard Frame/user copies without heap allocations.
    const std::string AttrSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFileAttributes.cpp");
    assert(AttrSrc.find("std::malloc") == std::string::npos);
    assert(AttrSrc.find("std::vector") == std::string::npos);
    assert(AttrSrc.find("char HostPath[PATH_MAX];") != std::string::npos);
    assert(AttrSrc.find("WafexCopyGuestPath") != std::string::npos);
    assert(AttrSrc.find("Frame == nullptr") != std::string::npos);

    const std::string PosSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFilePosition.cpp");
    assert(PosSrc.find("std::malloc") == std::string::npos);
    assert(PosSrc.find("std::vector") == std::string::npos);
    assert(PosSrc.find("sizeof(off_t) == sizeof(std::int64_t)") != std::string::npos);
    assert(PosSrc.find("if (Frame == nullptr)") != std::string::npos);
    assert(PosSrc.find("Wasm64CopyToUser") != std::string::npos);

    // 21. Remaining HLE sysconf(_SC_PAGESIZE / _SC_ARG_MAX) sites cache valid results.
    const std::string FsCtxSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFilesystemContext.cpp");
    assert(FsCtxSrc.find("static const long CachedHostPageSize =") != std::string::npos);

    const std::string BpfSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestBpf.cpp");
    assert(BpfSrc.find("long CachedHostPageSize() noexcept") != std::string::npos);
    assert(BpfSrc.find("const long PageSize = CachedHostPageSize();") != std::string::npos);

    const std::string LandlockSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestLandlock.cpp");
    assert(LandlockSrc.find("static const long CachedPageSize =") != std::string::npos);

    const std::string MountSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestLegacyMount.cpp");
    assert(MountSrc.find("static const long CachedPageSize =") != std::string::npos);

    const std::string ExecSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestExec.cpp");
    assert(ExecSrc.find("static const long CachedArgMax =") != std::string::npos);

    // 22. GuestProcessQuery, GuestProcessName, and GuestThreadTID enforce null/wraparound user-pointer guards without sysconf/std::vector.
    const std::string ProcQuerySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestProcessQuery.cpp");
    assert(ProcQuerySrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(ProcQuerySrc.find("!ValidateGuestBuffer(GuestOutputAddress, sizeof(HostOutput))") != std::string::npos);
    assert(ProcQuerySrc.find("!ValidateGuestBuffer(GuestOutputAddress, sizeof(GuestTidAddress))") != std::string::npos);
    assert(ProcQuerySrc.find("sysconf") == std::string::npos);
    assert(ProcQuerySrc.find("std::vector") == std::string::npos);

    const std::string ProcNameSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestProcessName.cpp");
    assert(ProcNameSrc.find("GuestNameAddress == 0 || GuestNameAddress > MaxAddress || HostName.size() > MaxAddress - GuestNameAddress") !=
           std::string::npos);
    assert(ProcNameSrc.find("sysconf") == std::string::npos);
    assert(ProcNameSrc.find("std::vector") == std::string::npos);

    const std::string ThreadTidSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestThreadTID.cpp");
    assert(ThreadTidSrc.find("Frame == nullptr || GuestAddress == 0 || GuestAddress > MaxAddress || sizeof(TID) > MaxAddress - GuestAddress") !=
           std::string::npos);
    assert(ThreadTidSrc.find("sysconf") == std::string::npos);
    assert(ThreadTidSrc.find("std::vector") == std::string::npos);

    // 23. GuestAffinity caches host cpumask/possible-CPU sizes and enforces ValidateGuestBuffer;
    // GuestProcessAdvice guards GuestIOV == 0; GuestAdvice avoids sysconf.
    const std::string AffinitySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestAffinity.cpp");
    assert(AffinitySrc.find("CachedHostCPUMaskSize") != std::string::npos);
    assert(AffinitySrc.find("CachedPossibleCPUNRIDs") != std::string::npos);
    assert(AffinitySrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(AffinitySrc.find("sysconf") == std::string::npos);

    const std::string ProcAdviceSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestProcessAdvice.cpp");
    assert(ProcAdviceSrc.find("GuestIOV == 0 || !IsNumericallyValidGuestRange(GuestIOV, DescriptorBytes, GuestAddressLimit)") !=
           std::string::npos);
    assert(ProcAdviceSrc.find("sysconf") == std::string::npos);

    const std::string AdviceSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestAdvice.cpp");
    assert(AdviceSrc.find("sysconf") == std::string::npos);

    // 24. GuestFork, GuestForkSyscall, and GuestExec enforce null/FD < 0 guards and clear errno.
    const std::string ForkSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFork.cpp");
    assert(ForkSrc.find("if (Handler == nullptr) {\n    return ErrorResult(EIO);\n  }") != std::string::npos);
    assert(ForkSrc.find("Handler == nullptr || Parent == nullptr || Handler->GetSignalDelegator() == nullptr") != std::string::npos);

    const std::string ForkSysSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestForkSyscall.cpp");
    assert(ForkSysSrc.find("errno = 0;") != std::string::npos);

    assert(ExecSrc.find("OriginalFD < 0") != std::string::npos);
    assert(ExecSrc.find("Handler == nullptr || Handler->GetCodeLoader() == nullptr") != std::string::npos);

    // 25. GuestCloneArguments, GuestCPUQuery, and GuestCapabilities enforce null/wraparound guards and errno hygiene.
    const std::string CloneArgsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestCloneArguments.cpp");
    assert(CloneArgsSrc.find("GuestAddress != 0 && GuestAddress <= TaskMaximum && Size <= TaskMaximum - GuestAddress") !=
           std::string::npos);
    assert(CloneArgsSrc.find("sysconf") == std::string::npos);

    const std::string CpuQuerySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestCPUQuery.cpp");
    assert(CpuQuerySrc.find("Address == 0 || Address > MaxAddress || sizeof(*Value) > MaxAddress - Address") != std::string::npos);
    assert(CpuQuerySrc.find("sysconf") == std::string::npos);

    const std::string CapsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestCapabilities.cpp");
    assert(CapsSrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(CapsSrc.find("errno = 0;") != std::string::npos);
    assert(CapsSrc.find("sysconf") == std::string::npos);

    // 26. GuestAltStack, GuestAuxv, and GuestFanotify enforce null/wraparound guards and avoid sysconf.
    const std::string AltStackSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestAltStack.cpp");
    assert(AltStackSrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(AltStackSrc.find("GetSignalDelegator() == nullptr") != std::string::npos);
    assert(AltStackSrc.find("sysconf") == std::string::npos);

    const std::string AuxvSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestAuxv.cpp");
    assert(AuxvSrc.find("Auxv.address == 0 || GuestTarget == 0") != std::string::npos);
    assert(AuxvSrc.find("sysconf") == std::string::npos);

    const std::string FanotifySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFanotify.cpp");
    assert(FanotifySrc.find("errno = 0;") != std::string::npos);
    assert(FanotifySrc.find("sysconf") == std::string::npos);

    // 27. GuestWait, GuestWaitID, GuestReadlink, and GuestWorkingDirectory enforce null/wraparound guards and errno hygiene.
    const std::string WaitSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestWait.cpp");
    assert(WaitSrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(WaitSrc.find("errno = 0;") != std::string::npos);

    const std::string WaitIDSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestWaitID.cpp");
    assert(WaitIDSrc.find("!IsGuestRangeNumericallyValid(GuestRusage, sizeof(Usage), false)") != std::string::npos);
    assert(WaitIDSrc.find("errno = 0;") != std::string::npos);

    const std::string ReadlinkSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestReadlink.cpp");
    assert(ReadlinkSrc.find("GuestBuffer == 0 || GuestBuffer > MaxAddress || Result.size() > MaxAddress - GuestBuffer") !=
           std::string::npos);

    const std::string CwdSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestWorkingDirectory.cpp");
    assert(CwdSrc.find("GuestBuffer == 0 || GuestBuffer > MaxAddress || CopySize > MaxAddress - GuestBuffer") !=
           std::string::npos);
    assert(CwdSrc.find("errno = 0;") != std::string::npos);

    // 28. GuestMessageQueue, GuestMessageQueueAttributes, GuestMessageQueueNotify, and GuestSysVMessage guards.
    const std::string MqSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestMessageQueue.cpp");
    assert(MqSrc.find("if (GuestAddress == 0) {\n    return NameCopyResult::Fault;") != std::string::npos);
    assert(MqSrc.find("if (Result < 0 || static_cast<std::uint64_t>(Result) > MessageCapacity)") != std::string::npos);
    assert(MqSrc.find("GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max()") != std::string::npos);

    const std::string MqAttrSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestMessageQueueAttributes.cpp");
    assert(MqAttrSrc.find("if (FD < 0 && GuestNewAttr == 0) {\n    return ErrorResult(EBADF);") != std::string::npos);
    assert(MqAttrSrc.find("GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max()") != std::string::npos);

    const std::string MqNotifySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestMessageQueueNotify.cpp");
    assert(MqNotifySrc.find("if (FD < 0 && GuestEvent == 0) {\n    return ErrorResult(EBADF);") != std::string::npos);
    assert(MqNotifySrc.find("GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max()") != std::string::npos);

    const std::string SysVMsgSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSysVMessage.cpp");
    assert(SysVMsgSrc.find("if (Address == 0 || Size - 1 > std::numeric_limits<std::uint64_t>::max() - Address)") !=
           std::string::npos);

    // 29. GuestMessageControl removes unused GuestReadPointer/GuestWritePointer; GuestMountOperations,
    //     GuestMountQuery, GuestLegacyMount, and GuestFilesystemContext enforce null/wraparound guards.
    const std::string MsgCtlSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestMessageControl.cpp");
    assert(MsgCtlSrc.find("GuestReadPointer") == std::string::npos);
    assert(MsgCtlSrc.find("GuestWritePointer") == std::string::npos);

    const std::string MountOpsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestMountOperations.cpp");
    assert(MountOpsSrc.find("GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max()") !=
           std::string::npos);

    const std::string MountQuerySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestMountQuery.cpp");
    assert(MountQuerySrc.find("GuestBuffer == 0 ||") != std::string::npos);
    assert(MountQuerySrc.find("GuestMountIDs == 0 ||") != std::string::npos);

    const std::string LegacyMountSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestLegacyMount.cpp");
    assert(LegacyMountSrc.find("Frame == nullptr || GuestData == 0 || HostBuffer == nullptr") != std::string::npos);

    const std::string FsCtxMountSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestFilesystemContext.cpp");
    assert(FsCtxMountSrc.find("GuestAddress == 0 || GuestAddress > std::numeric_limits<std::uintptr_t>::max()") !=
           std::string::npos);

    // 30. GuestSemaphore, GuestSemaphoreControl, GuestSharedMemoryControl, and GuestSharedMemoryMapping guards.
    const std::string SemSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSemaphore.cpp");
    assert(SemSrc.find("GuestRangeFits") != std::string::npos);

    const std::string SemCtlSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSemaphoreControl.cpp");
    assert(SemCtlSrc.find("GuestRangeFits") != std::string::npos);
    assert(SemCtlSrc.find("ArgumentCell") != std::string::npos);

    const std::string ShmCtlSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSharedMemoryControl.cpp");
    assert(ShmCtlSrc.find("GuestRangeFits") != std::string::npos);

    const std::string ShmMapSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSharedMemoryMapping.cpp");
    assert(ShmMapSrc.find("(GuestAddress & GuestPageMask) != 0") != std::string::npos);

    // 31. GuestScheduler, GuestSchedulerAttributes, GuestResource, and GuestSystemInfo guards.
    const std::string SchedSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestScheduler.cpp");
    assert(SchedSrc.find("Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() - sizeof(*Priority)") !=
           std::string::npos);
    assert(SchedSrc.find("errno = 0;") != std::string::npos);

    const std::string SchedAttrSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSchedulerAttributes.cpp");
    assert(SchedAttrSrc.find("GuestAddress == 0 || GuestAddress > std::numeric_limits<uintptr_t>::max()") != std::string::npos);
    assert(SchedAttrSrc.find("errno = 0;") != std::string::npos);

    const std::string ResourceSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestResource.cpp");
    assert(ResourceSrc.find("Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max() - sizeof(*Value)") !=
           std::string::npos);
    assert(ResourceSrc.find("CaptureSyscallError()") != std::string::npos);

    const std::string SysInfoSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSystemInfo.cpp");
    assert(SysInfoSrc.find("Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max()") != std::string::npos);
    assert(SysInfoSrc.find("errno = 0;") != std::string::npos);

    // 32. GuestIdentity, GuestGroups, GuestSetgroups, and GuestNodeCreation enforce null/wraparound guards and errno hygiene.
    const std::string IdentitySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestIdentity.cpp");
    assert(IdentitySrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(IdentitySrc.find("!ValidateGuestBuffer(GuestIDs[Index], sizeof(HostIDs[Index]))") != std::string::npos);
    assert(IdentitySrc.find("!ValidateGuestBuffer(GuestIDs[Index], sizeof(GuestID))") != std::string::npos);

    const std::string GroupsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestGroups.cpp");
    assert(GroupsSrc.find("!ValidateGuestBuffer(GuestGroups, Bytes)") != std::string::npos);
    assert(GroupsSrc.find("Offset > std::numeric_limits<std::uint32_t>::max() - GuestGroups") != std::string::npos);

    const std::string SetgroupsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestSetgroups.cpp");
    assert(SetgroupsSrc.find("!ValidateGuestBuffer(GuestGroups, Bytes)") != std::string::npos);
    assert(SetgroupsSrc.find("GuestGroups == 0 || Bytes > std::numeric_limits<std::uint32_t>::max() - GuestGroups") !=
           std::string::npos);

    const std::string NodeSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestNodeCreation.cpp");
    assert(NodeSrc.find("errno = 0;") != std::string::npos);
    assert(NodeSrc.find("Error == 0 ? EIO : Error") != std::string::npos);

    // 33. GuestStack, GuestStackGrowth, GuestRobustList, and GuestVDSO enforce null/wraparound guards and errno hygiene.
    const std::string StackSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestStack.cpp");
    assert(StackSrc.find("GuestStackPointer == 0 || GuestStackPointer > MaxAddress || StackImage.size() > MaxAddress - GuestStackPointer") !=
           std::string::npos);
    assert(StackSrc.find("GuestAddress == 0 || (GuestAddress & PageMask) != 0") != std::string::npos);

    const std::string StackGrowthSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestStackGrowth.cpp");
    assert(StackGrowthSrc.find("RLIMIT_AS") != std::string::npos);
    assert(StackGrowthSrc.find("RLIMIT_STACK") != std::string::npos);

    const std::string RobustSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestRobustList.cpp");
    assert(RobustSrc.find("ValidateGuestBuffer") != std::string::npos);
    assert(RobustSrc.find("!ValidateGuestBuffer(LengthOut, sizeof(Length))") != std::string::npos);
    assert(RobustSrc.find("if (CurrentThread == nullptr)") != std::string::npos);

    const std::string VdsoSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestVDSO.cpp");
    assert(VdsoSrc.find("GuestAddress == 0 ||\n      Length > std::numeric_limits<std::uint64_t>::max() - GuestAddress") !=
           std::string::npos);
    assert(VdsoSrc.find("Translation.HostAddress == 0 ||") != std::string::npos);

    // 28. Multi-arch clone arg swap, GuestFork non-x86 RIP/SP guards, and Dispatcher IsNonX86Guest dispatch.
    const std::string SyscallsSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls.cpp");
    assert(SyscallsSrc.find("std::swap(RawArgs[3], RawArgs[4]);") != std::string::npos);
    assert(ForkSrc.find("IsNonX86GuestArch") != std::string::npos);
    assert(ForkSrc.find("State.GuestExt.ExtGPR[31u - 16u] = StackPointer;") != std::string::npos);
    const std::string DispatcherSrc = ReadFileStr(Root + "Source/Interface/Core/Dispatcher/Dispatcher.cpp");
    assert(DispatcherSrc.find("IsNonX86Guest") != std::string::npos);
    assert(DispatcherSrc.find("GuestArch == FEXCore::GuestArch::Arm32 ? 1ULL : 93ULL") != std::string::npos ||
           DispatcherSrc.find("(GuestArch == FEXCore::GuestArch::Arm32) ? 1ULL : 93ULL") != std::string::npos);

    // 29. Arm64 rt_sigaction / rt_sigreturn guest signal frame delivery and trampoline.
    const std::string SigDelivSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/SignalDelivery.cpp");
    assert(SigDelivSrc.find("Arm64RTSigFrame") != std::string::npos);
    assert(SigDelivSrc.find("GetOrCreateArm64SigreturnTrampoline") != std::string::npos);
    assert(DispatcherSrc.find("SyscallNumber == 139ULL") != std::string::npos);

    // 34. GuestExec excludes /proc/self/exe from native Wasm detection and Syscalls forwards resolved GuestExecPathname.
    assert(ExecSrc.find("IsGuestProcSelfExePath") != std::string::npos);
    assert(SyscallsSrc.find("GuestExecPathname") != std::string::npos);

    // 35. SignalDelegator clears stale HostAction.sa_mask bits and validates SIGKILL/SIGSTOP before writing OldAction;
    //     VDSO_Emulation guards zero sh_entsize and non-4K page downward scan underflow.
    const std::string SigDelSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/LinuxSyscalls/SignalDelegator.cpp");
    assert(SigDelSrc.find("} else if (SigIsMember(&SignalHandler.GuestAction.sa_mask, i)) {\n      SignalHandler.HostAction.sa_mask |= (1ULL << (i - 1));\n    } else {\n      SignalHandler.HostAction.sa_mask &= ~(1ULL << (i - 1));\n    }") != std::string::npos);
    const std::size_t KillGuardPos = SigDelSrc.find("if (Action && (Signal == SIGKILL || Signal == SIGSTOP))");
    const std::size_t OldActPos = SigDelSrc.find("*OldAction = HostHandlers[Signal].GuestAction;");
    assert(KillGuardPos != std::string::npos && OldActPos != std::string::npos && KillGuardPos < OldActPos);
    const std::string VdsoEmulSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/VDSO_Emulation.cpp");
    assert(VdsoEmulSrc.find("if (DynamicSymbolHeader->sh_entsize == 0)") != std::string::npos);
    assert(VdsoEmulSrc.find("Location >= PageSizeU; Location -= PageSizeU") != std::string::npos);
    assert(VdsoEmulSrc.find("VDSOHint < PageSizeU") != std::string::npos);
  }

  // 20. GuestMiscSyscalls null-frame / flag-mask boundary checks.
  assert(WafexGuestMembarrier64(nullptr, MEMBARRIER_CMD_QUERY, 0) == Err(EFAULT));
  assert(WafexGuestMembarrier64(nullptr, MEMBARRIER_CMD_QUERY, 1) == Err(EFAULT));
  assert(WafexGuestMembarrier64(&Frame, MEMBARRIER_CMD_QUERY, 0xFFFFFFFFu) == Err(EINVAL));
  assert(WafexGuestPkeyAlloc64(&Frame, 0, 0x1U) == Err(ENOSYS));
  assert(WafexGuestPkeyAlloc64(&Frame, 0, 0x2U) == Err(ENOSYS));
  assert(WafexGuestPkeyAlloc64(&Frame, 0, 0x3U) == Err(ENOSYS));
  assert(WafexGuestPkeyAlloc64(&Frame, 0, 0x4U) == Err(EINVAL));
  assert(WafexGuestPkeyFree64(&Frame, -1) == Err(EINVAL));
  assert(WafexGuestPkeyFree64(&Frame, 15) == Err(EINVAL));
  assert(WafexGuestRemapFilePages64(nullptr, 0, 0, 0, 0, 0) == Err(ENOSYS));
  assert(WafexGuestMlockall64(&Frame, MCL_CURRENT | MCL_ONFAULT) == 0);
  assert(WafexGuestMlockall64(&Frame, MCL_FUTURE | MCL_ONFAULT) == 0);
  assert(WafexGuestMlockall64(&Frame, MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT) == 0);
  assert(WafexGuestMlockall64(&Frame, -1) == Err(EINVAL));
  assert(WafexGuestMunlockall64(nullptr) == 0);

  return 0;
}
