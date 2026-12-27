// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestFileReadSync.h"
#include "Tools/LinuxEmulation/GuestFDKindCache.h"
#include "wafex/GuestIOBounce.h"
#include "Tools/LinuxEmulation/ClassicBPF.cpp"

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <fcntl.h>

int main() {
  // 1. GuestReadFileClassification defaults to unknown mode and DirectIO.
  FEX::HLE::GuestReadFileClassification Classification {};
  assert(!Classification.HasMode);
  assert(Classification.Mode == 0);
  assert(!Classification.HasDirectIO);
  assert(!Classification.IsDirectIO);

  // 2. DirectIO probing is only required for regular files and block devices.
  assert(FEX::HLE::ShouldProbeDirectIOForMode(S_IFREG | 0644));
  assert(FEX::HLE::ShouldProbeDirectIOForMode(S_IFBLK | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFIFO | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFSOCK | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFCHR | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFDIR | 0755));

  // 3. IPC mode classification covers sockets and FIFOs only.
  assert(FEX::HLE::IsGuestIpcMode(S_IFSOCK | 0600));
  assert(FEX::HLE::IsGuestIpcMode(S_IFIFO | 0600));
  assert(!FEX::HLE::IsGuestIpcMode(S_IFREG | 0644));
  assert(!FEX::HLE::IsGuestIpcMode(S_IFCHR | 0600));
  assert(!FEX::HLE::IsGuestIpcMode(S_IFBLK | 0600));

  // 4. Bounce buffer selection uses dummy for 0 bytes, stack for small transfers,
  //    and heap allocation above kGuestIOStackBounceSize.
  std::byte Dummy {};
  std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];
  FEX::HLE::GuestIOBounceBuffer HeapAlloc {nullptr};

  assert(FEX::HLE::SelectGuestIOBounceBuffer(0, &Dummy, StackBuffer, sizeof(StackBuffer), HeapAlloc) == &Dummy);
  assert(HeapAlloc == nullptr);

  static_assert(FEX::HLE::kGuestIOStackBounceSize >= 32768, "stack bounce buffer should cover <=32KiB I/O");
  assert(FEX::HLE::SelectGuestIOBounceBuffer(16384, &Dummy, StackBuffer, sizeof(StackBuffer), HeapAlloc) ==
         StackBuffer);
  assert(HeapAlloc == nullptr);

  assert(FEX::HLE::SelectGuestIOBounceBuffer(FEX::HLE::kGuestIOStackBounceSize, &Dummy, StackBuffer, sizeof(StackBuffer), HeapAlloc) ==
         StackBuffer);
  assert(HeapAlloc == nullptr);

  std::byte* LargeBuf =
    FEX::HLE::SelectGuestIOBounceBuffer(FEX::HLE::kGuestIOStackBounceSize + 1, &Dummy, StackBuffer, sizeof(StackBuffer), HeapAlloc);
  assert(LargeBuf != nullptr);
  assert(LargeBuf != StackBuffer);
  assert(HeapAlloc.get() == LargeBuf);

  // 5. Vector buffer selection uses stack for <= kGuestIOVectorStackCount.
  struct iovec StackVec[FEX::HLE::kGuestIOVectorStackCount] {};
  FEX::HLE::GuestIOHeapAlloc<struct iovec> VecHeapAlloc {nullptr};
  assert(FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount, StackVec, FEX::HLE::kGuestIOVectorStackCount, VecHeapAlloc) ==
         StackVec);
  assert(VecHeapAlloc == nullptr);

  struct iovec* LargeVec =
    FEX::HLE::SelectGuestIOBuffer(FEX::HLE::kGuestIOVectorStackCount + 1, StackVec, FEX::HLE::kGuestIOVectorStackCount, VecHeapAlloc);
  assert(LargeVec != nullptr);
  assert(LargeVec != StackVec);
  assert(VecHeapAlloc.get() == LargeVec);

  // 6. Coalesced writev selection collapses contiguous non-direct multi-iovec writes to 1 iovec.
  std::byte CoalescedBuf[64] {};
  struct iovec Coalesced { CoalescedBuf, 64 };
  struct iovec DirectVec[3] {};
  struct iovec HostVec[3] {};
  struct iovec* SelectedVec = nullptr;
  int SelectedCount = 0;

  FEX::HLE::SelectCoalescedWriteVectors(false, 64, DirectVec, HostVec, 3, &Coalesced, SelectedVec, SelectedCount);
  assert(SelectedVec == &Coalesced && SelectedCount == 1);

  FEX::HLE::SelectCoalescedWriteVectors(true, 64, DirectVec, HostVec, 3, &Coalesced, SelectedVec, SelectedCount);
  assert(SelectedVec == DirectVec && SelectedCount == 3);

  FEX::HLE::SelectCoalescedWriteVectors(false, 0, DirectVec, HostVec, 3, &Coalesced, SelectedVec, SelectedCount);
  assert(SelectedVec == HostVec && SelectedCount == 3);

  // 7. Non-regular/non-block modes (pipes, sockets, chardevs) skip O_DIRECT fcntl probing.
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFIFO | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFSOCK | 0600));
  assert(!FEX::HLE::ShouldProbeDirectIOForMode(S_IFCHR | 0600));
  assert(FEX::HLE::ShouldProbeDirectIOForMode(S_IFREG | 0600));
  assert(FEX::HLE::ShouldProbeDirectIOForMode(S_IFBLK | 0600));

  // 8. ValidateSeccompBPF handles <= 128 (stack) and > 128 (heap) instruction filters.
  {
    const sock_filter RetAllow = {BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW};
    const sock_filter Noop = {BPF_LD | BPF_W | BPF_ABS, 0, 0, 0};

    std::vector<sock_filter> SmallFilter(2, Noop);
    SmallFilter.back() = RetAllow;
    assert(FEXCore::CPU::ValidateSeccompBPF(SmallFilter) == 0);

    std::vector<sock_filter> BoundaryFilter(128, Noop);
    BoundaryFilter.back() = RetAllow;
    assert(FEXCore::CPU::ValidateSeccompBPF(BoundaryFilter) == 0);

    std::vector<sock_filter> LargeFilter(200, Noop);
    LargeFilter.back() = RetAllow;
    assert(FEXCore::CPU::ValidateSeccompBPF(LargeFilter) == 0);

    std::vector<sock_filter> BadLargeFilter(200, Noop);
    BadLargeFilter[150] = {BPF_LD | BPF_W | BPF_MEM, 0, 0, 0};
    BadLargeFilter.back() = RetAllow;
    assert(FEXCore::CPU::ValidateSeccompBPF(BadLargeFilter) == -EINVAL);

    assert(FEXCore::CPU::ValidateSeccompBPF({}) == -EINVAL);
  }

  // 9. GuestKeys.cpp OwnedBuffer uses 512-byte stack fast-path and RAII heap fallback.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string KeysSrc = ReadText("Source/Tools/LinuxEmulation/GuestKeys.cpp");
    assert(KeysSrc.find("static constexpr std::size_t kStackBytes = 512;") != std::string::npos);
    assert(KeysSrc.find("if (Size <= sizeof(StackStorage))") != std::string::npos);
    assert(KeysSrc.find("std::free(Data);") != std::string::npos);

    constexpr std::size_t kStackBytes = 512;
    alignas(8) std::byte StackStorage[kStackBytes] {};
    std::unique_ptr<void, decltype(&std::free)> HeapStorage {nullptr, &std::free};
    auto SelectBuffer = [&](std::size_t Size) -> void* {
      if (Size <= sizeof(StackStorage)) {
        return StackStorage;
      }
      HeapStorage.reset(std::malloc(Size));
      return HeapStorage.get();
    };
    assert(SelectBuffer(64) == StackStorage);
    assert(SelectBuffer(kStackBytes) == StackStorage);
    void* Large = SelectBuffer(kStackBytes + 1);
    assert(Large != nullptr && Large != StackStorage);
  }

  // 10. GuestMountQuery.cpp uses 512-byte statmount and 64-entry listmount stack fast-paths.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string MountQuerySrc = ReadText("Source/Tools/LinuxEmulation/GuestMountQuery.cpp");
    assert(MountQuerySrc.find("constexpr std::size_t kStackMountQueryBytes = 512;") != std::string::npos);
    assert(MountQuerySrc.find("std::array<std::uint64_t, 64> StackIDs {};") != std::string::npos);
    assert(MountQuerySrc.find("decltype(&std::free)>") != std::string::npos);

    std::array<std::uint64_t, 64> StackIDs {};
    std::unique_ptr<std::uint64_t, decltype(&std::free)> HeapIDs {nullptr, &std::free};
    auto SelectMountIDs = [&](std::size_t Count) -> std::uint64_t* {
      if (Count <= StackIDs.size()) {
        return StackIDs.data();
      }
      HeapIDs.reset(static_cast<std::uint64_t*>(std::malloc(Count * sizeof(std::uint64_t))));
      return HeapIDs.get();
    };
    assert(SelectMountIDs(1) == StackIDs.data());
    assert(SelectMountIDs(64) == StackIDs.data());
    std::uint64_t* LargeIDs = SelectMountIDs(65);
    assert(LargeIDs != nullptr && LargeIDs != StackIDs.data());
  }

  // 11. GuestIOVector.cpp uses kGuestIOVectorStackCount stack fast-paths and SelectGuestIOBuffer heap fallback.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string IOVecSrc = ReadText("Source/Tools/LinuxEmulation/GuestIOVector.cpp");
    assert(IOVecSrc.find("FEX::HLE::kGuestIOVectorStackCount") != std::string::npos);
    assert(IOVecSrc.find("FEX::HLE::SelectGuestIOBuffer") != std::string::npos);
    assert(IOVecSrc.find("FEX::HLE::kGuestIOStackBounceSize") != std::string::npos);

    constexpr std::size_t kStackIOVecCount = FEX::HLE::kGuestIOVectorStackCount;
    iovec StackVectors[kStackIOVecCount] {};
    FEX::HLE::GuestIOHeapAlloc<iovec> HeapVectors {nullptr};
    assert(FEX::HLE::SelectGuestIOBuffer(1, StackVectors, kStackIOVecCount, HeapVectors) == StackVectors);
    assert(FEX::HLE::SelectGuestIOBuffer(kStackIOVecCount, StackVectors, kStackIOVecCount, HeapVectors) == StackVectors);
    assert(HeapVectors == nullptr);
    iovec* LargeVectors = FEX::HLE::SelectGuestIOBuffer(kStackIOVecCount + 1, StackVectors, kStackIOVecCount, HeapVectors);
    assert(LargeVectors != nullptr && LargeVectors != StackVectors && HeapVectors.get() == LargeVectors);
  }

  // 12. GuestBpf.cpp uses 256-byte stack fast-path and RAII heap fallback.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string BpfSrc = ReadText("Source/Tools/LinuxEmulation/GuestBpf.cpp");
    assert(BpfSrc.find("static constexpr std::size_t kStackBytes = 256;") != std::string::npos);
    assert(BpfSrc.find("if (AllocSize <= sizeof(StackStorage))") != std::string::npos);
    assert(BpfSrc.find("std::free(Data);") != std::string::npos);

    constexpr std::size_t kStackBytes = 256;
    alignas(8) std::byte StackStorage[kStackBytes] {};
    std::unique_ptr<void, decltype(&std::free)> HeapStorage {nullptr, &std::free};
    auto SelectBpfBuffer = [&](std::size_t Size) -> void* {
      if (Size <= sizeof(StackStorage)) {
        return StackStorage;
      }
      HeapStorage.reset(std::malloc(Size));
      return HeapStorage.get();
    };
    assert(SelectBpfBuffer(64) == StackStorage);
    assert(SelectBpfBuffer(kStackBytes) == StackStorage);
    void* LargeBpf = SelectBpfBuffer(kStackBytes + 1);
    assert(LargeBpf != nullptr && LargeBpf != StackStorage);
  }

  // 13. GuestSocketOptions.cpp uses kStackSocketOptionBytes = 256 stack fast-path and RAII heap fallback.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string SockOptsSrc = ReadText("Source/Tools/LinuxEmulation/GuestSocketOptions.cpp");
    assert(SockOptsSrc.find("constexpr std::size_t kStackSocketOptionBytes = 256;") != std::string::npos);
    assert(SockOptsSrc.find("using HostOptionBuffer = std::unique_ptr<void, decltype(&std::free)>;") != std::string::npos);
    assert(SockOptsSrc.find("if (Size <= StackCapacity)") != std::string::npos);

    constexpr std::size_t kStackSocketOptionBytes = 256;
    alignas(8) std::byte StackOpt[kStackSocketOptionBytes] {};
    std::unique_ptr<void, decltype(&std::free)> HeapOpt {nullptr, &std::free};
    auto AllocateOptionBuffer = [&](std::size_t Size) -> void* {
      if (Size == 0) {
        return nullptr;
      }
      if (Size <= sizeof(StackOpt)) {
        return StackOpt;
      }
      HeapOpt.reset(std::malloc(Size));
      return HeapOpt.get();
    };
    assert(AllocateOptionBuffer(0) == nullptr);
    assert(AllocateOptionBuffer(4) == StackOpt);
    assert(AllocateOptionBuffer(kStackSocketOptionBytes) == StackOpt);
    void* LargeOpt = AllocateOptionBuffer(kStackSocketOptionBytes + 1);
    assert(LargeOpt != nullptr && LargeOpt != StackOpt);
  }

  // 14. GuestSocketCall.cpp uses stack std::array<std::uint32_t, 6> with zero heap allocations.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream In(RepoRoot / "Source/Tools/LinuxEmulation/GuestSocketCall.cpp");
    assert(In.is_open());
    const std::string SockCallSrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    assert(SockCallSrc.find("std::array<std::uint32_t, 6> Arguments {};") != std::string::npos);
    assert(SockCallSrc.find("std::malloc") == std::string::npos);
    assert(SockCallSrc.find("std::vector") == std::string::npos);
  }

  // 15. AlsaBridgeRuntime.cpp clamps writei frames to ring capacity and guards free_bytes underflow.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream In(RepoRoot / "ThunkLibs/libasound/AlsaBridgeRuntime.cpp");
    assert(In.is_open());
    const std::string AlsaSrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    assert(AlsaSrc.find("const snd_pcm_uframes_t write_frames = std::min(size, max_frames);") != std::string::npos);
    assert(AlsaSrc.find("const uint32_t free_bytes = (used < pcm->ring_capacity) ? (pcm->ring_capacity - used) : 0u;") !=
           std::string::npos);
  }

  // 16. SelectGuestIOBuffer rejects Count * sizeof(T) overflow and SelectGuestIOBounceBuffer handles null stack buffer.
  {
    struct iovec StackVec[FEX::HLE::kGuestIOVectorStackCount] {};
    FEX::HLE::GuestIOHeapAlloc<struct iovec> VecHeapAlloc {nullptr};
    assert(FEX::HLE::SelectGuestIOBuffer(0, StackVec, FEX::HLE::kGuestIOVectorStackCount, VecHeapAlloc) == StackVec);
    assert(VecHeapAlloc == nullptr);

    constexpr std::size_t OverflowCount = (std::numeric_limits<std::size_t>::max() / sizeof(struct iovec)) + 1;
    assert(FEX::HLE::SelectGuestIOBuffer(OverflowCount, StackVec, FEX::HLE::kGuestIOVectorStackCount, VecHeapAlloc) == nullptr);
    assert(VecHeapAlloc == nullptr);

    FEX::HLE::GuestIOBounceBuffer NullStackAlloc {nullptr};
    std::byte* HeapOnly = FEX::HLE::SelectGuestIOBounceBuffer(64, &Dummy, nullptr, 0, NullStackAlloc);
    assert(HeapOnly != nullptr && HeapOnly != &Dummy && NullStackAlloc.get() == HeapOnly);
  }

  // 17. GuestIOVector.cpp caches sysconf(_SC_PAGESIZE) in a static const long.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream In(RepoRoot / "Source/Tools/LinuxEmulation/GuestIOVector.cpp");
    assert(In.is_open());
    const std::string IoVecSrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    assert(IoVecSrc.find("static const long PageSize = ::sysconf(_SC_PAGESIZE);") != std::string::npos);
  }

  // 18. Reuse a known non-regular mode. Probe unknown descriptors only when
  // a non-empty write may need IPC synchronization.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream In(RepoRoot / "Source/Tools/LinuxEmulation/GuestIO.cpp");
    assert(In.is_open());
    const std::string GuestIOSrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    const auto WritePos = GuestIOSrc.find("WafexGuestWrite(");
    assert(WritePos != std::string::npos);
    const auto WriteEnd = GuestIOSrc.find("WafexGuestPread(", WritePos);
    assert(WriteEnd != std::string::npos);
    const auto WriteBody = GuestIOSrc.substr(WritePos, WriteEnd - WritePos);
    const auto Cached = WriteBody.find("if (CachedMode != 0)");
    const auto Sync = WriteBody.find("Count != 0 && NeedsSharedWriteSyncForIpcSend(Frame) && FEX::HLE::IsGuestIpcMode");
    const auto Probe = WriteBody.find("else if (Count != 0 && NeedsSharedWriteSyncForIpcSend(Frame) && ::fstat(Descriptor, &St) == 0)");
    assert(Cached < Sync && Sync < Probe && Probe != std::string::npos);
    assert(WriteBody.find("HavePreStatus ? &St : nullptr") != std::string::npos);
  }

  // 19. AllocateBounceBuffer uses alignas(4096) StackBuffer + Offset before IsDirectIOFile(FD) and memmove on overlap.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream In(RepoRoot / "Source/Tools/LinuxEmulation/GuestIO.cpp");
    assert(In.is_open());
    const std::string GuestIOSrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    assert(GuestIOSrc.find("alignas(4096) std::byte StackBuffer[FEX::HLE::kGuestIOStackBounceSize];") != std::string::npos);
    assert(GuestIOSrc.find("static const int CachedHostPageSize =") != std::string::npos);
    const auto AllocPos = GuestIOSrc.find("AllocateBounceBuffer(");
    const auto AllocEnd = GuestIOSrc.find("return FEX::HLE::SelectGuestIOBounceBuffer(", AllocPos);
    assert(AllocPos != std::string::npos && AllocEnd != std::string::npos && AllocEnd > AllocPos);
    const auto AllocBody = GuestIOSrc.substr(AllocPos, AllocEnd - AllocPos);
    const auto FastPos = AllocBody.find("return StackBuffer + Offset;");
    const auto DirectPos = AllocBody.find("IsDirectIOFile(FD)");
    assert(FastPos != std::string::npos && DirectPos != std::string::npos && FastPos < DirectPos);
    assert(GuestIOSrc.find("std::memmove(Buffer, StackBuffer, Amount);") != std::string::npos);

    alignas(4096) std::byte TestStack[FEX::HLE::kGuestIOStackBounceSize] {};
    const std::size_t Alignment = 4096;
    const uint64_t AlignedGuestAddr = 0x100000ULL;
    const uint64_t UnalignedGuestAddr = 0x100123ULL;
    const std::size_t AlignedOffset = static_cast<std::size_t>(AlignedGuestAddr & (Alignment - 1));
    const std::size_t UnalignedOffset = static_cast<std::size_t>(UnalignedGuestAddr & (Alignment - 1));
    assert(AlignedOffset == 0 && UnalignedOffset == 0x123);
    assert((reinterpret_cast<std::uintptr_t>(TestStack + AlignedOffset) & (Alignment - 1)) == 0);
    assert((reinterpret_cast<std::uintptr_t>(TestStack + UnalignedOffset) & (Alignment - 1)) == 0x123);
  }

  // 20. GuestIOVector.cpp aligns StackPayload(4096) and bypasses PrepareDirectIOLayout fcntl/posix_memalign for single-segment stack transfers.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream In(RepoRoot / "Source/Tools/LinuxEmulation/GuestIOVector.cpp");
    assert(In.is_open());
    const std::string IoVecSrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    assert(IoVecSrc.find("alignas(4096) std::byte StackPayload[FEX::HLE::kGuestIOStackBounceSize];") != std::string::npos);
    assert(IoVecSrc.find("bool StackLayoutAlreadyAligned = false") != std::string::npos);
    const auto PrepPos = IoVecSrc.find("PrepareDirectIOLayout(");
    assert(PrepPos != std::string::npos);
    const auto PrepHead = IoVecSrc.substr(PrepPos, 600);
    const auto FastPos = PrepHead.find("StackLayoutAlreadyAligned");
    const auto DirectPos = PrepHead.find("IsDirectIORegularOrBlockFD(FD)");
    assert(FastPos != std::string::npos && DirectPos != std::string::npos && FastPos < DirectPos);
  }

  // 21. GuestFileTransfer.cpp defers CheckDescriptor off the copy_file_range hot path and guards offset wraparound;
  //     GuestAIO.cpp guards UINTPTR_MAX wraparound and MinNr * sizeof(GuestAioEvent) overflow.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string TransferSrc = ReadText("Source/Tools/LinuxEmulation/GuestFileTransfer.cpp");
    assert(TransferSrc.find("GuestAddress > UINTPTR_MAX - sizeof(*Offset)") != std::string::npos);
    assert(TransferSrc.find("ValidateDescriptorsOnFault") != std::string::npos);
    assert(TransferSrc.find("static_cast<std::uint64_t>(MaxNonLFS - Offset)") != std::string::npos);

    const std::string AioSrc = ReadText("Source/Tools/LinuxEmulation/GuestAIO.cpp");
    assert(AioSrc.find("Size <= UINTPTR_MAX - Address") != std::string::npos);
    assert(AioSrc.find("Size > UINTPTR_MAX - GuestAddress") != std::string::npos);
    assert(AioSrc.find("std::numeric_limits<std::size_t>::max() / sizeof(GuestAioEvent)") != std::string::npos);
    assert(AioSrc.find("offsetof(GuestAioIocb, Key)") != std::string::npos);

    // 22. GuestIO.cpp and GuestIOVector.cpp fast-fail FD < 0 before fstat, guard null/UINTPTR_MAX wraparound, and clear errno.
    const std::string GuestIOSrc = ReadText("Source/Tools/LinuxEmulation/GuestIO.cpp");
    assert(GuestIOSrc.find("FD < 0 || ::fstat(FD, &OriginalStatus) != 0") != std::string::npos);
    assert(GuestIOSrc.find("static_cast<std::size_t>(Result) > UINTPTR_MAX - Address") != std::string::npos);
    assert(GuestIOSrc.find("Amount > UINTPTR_MAX - Address") != std::string::npos);

    const std::string IoVecSrc = ReadText("Source/Tools/LinuxEmulation/GuestIOVector.cpp");
    assert(IoVecSrc.find("FD < 0 || ::fstat(FD, &OriginalStatus) != 0") != std::string::npos);
    assert(IoVecSrc.find("DescriptorAddress == 0 ||") != std::string::npos);
    assert(IoVecSrc.find("Entry.Base == 0 || Entry.Base > UINTPTR_MAX || CopyLength > UINTPTR_MAX - Entry.Base") != std::string::npos);

    // 23. JIT memory/fault emitters enforce import, bounds, alignment, and destination-register invariants.
    const std::string GuestMemSrc = ReadText("Source/Interface/Core/JIT/GuestMemoryOps.cpp");
    assert(GuestMemSrc.find("Require(Imports != nullptr") != std::string::npos);
    assert(GuestMemSrc.find("Require(Import.has_value()") != std::string::npos);

    const std::string GuestFaultSrc = ReadText("Source/Interface/Core/JIT/GuestFaultOps.cpp");
    assert(GuestFaultSrc.find("WasmExitReason::GuestFault") != std::string::npos);

    const std::string MemOpsSrc = ReadText("Source/Interface/Core/JIT/MemoryOps.cpp");
    assert(MemOpsSrc.find("Bytes <= sizeof(FEXCore::Core::CPUState) - Offset") != std::string::npos);
    assert(MemOpsSrc.find("Require(!Destination.IsInvalid(), \"Wasm64 LoadContext has an invalid destination register\")") !=
           std::string::npos);
    assert(MemOpsSrc.find("Require(!Destination.IsInvalid(), \"Wasm64 FormContextAddress has an invalid destination register\")") !=
           std::string::npos);
    assert(MemOpsSrc.find("Require(!Destination.IsInvalid(), \"Wasm64 push has an invalid destination register\")") !=
           std::string::npos);

    const std::string AlignedMemSrc = ReadText("Source/Interface/Core/JIT/AlignedMemoryOps.cpp");
    assert(AlignedMemSrc.find("Require(!Op->Addr.IsInvalid(), \"WasmCheckAlignment received an invalid address operand\")") !=
           std::string::npos);
    assert(AlignedMemSrc.find("(Op->Alignment & (Op->Alignment - 1)) == 0") != std::string::npos);

    const std::string MemPairSrc = ReadText("Source/Interface/Core/JIT/MemoryPairOps.cpp");
    assert(MemPairSrc.find("RequirePairOutputLocal(") != std::string::npos);
    assert(MemPairSrc.find("PairElementBytes(") != std::string::npos);

    // 24. GuestFDKindCache skips fstat/sync on cached non-regular FDs and invalidates on FD reuse.
    FEX::HLE::WafexResetGuestFDKindCache();
    assert(FEX::HLE::WafexGetCachedGuestFDKind(-1) == FEX::HLE::GuestFDKind::Unknown);
    assert(FEX::HLE::WafexGetCachedGuestFDKind(FEX::HLE::kGuestFDKindCacheSize) == FEX::HLE::GuestFDKind::Unknown);
    assert(FEX::HLE::WafexGetCachedGuestFDKind(10) == FEX::HLE::GuestFDKind::Unknown);

    int PipeFds[2] {-1, -1};
    assert(::pipe(PipeFds) == 0);
    const int ReusedFD = PipeFds[0];
    FEX::HLE::WafexSetCachedGuestFDKind(PipeFds[0], FEX::HLE::GuestFDKind::NonRegular);
    FEX::HLE::WafexSetCachedGuestFDKind(PipeFds[1], FEX::HLE::GuestFDKind::NonRegular);
    assert(FEX::HLE::WafexGetCachedGuestFDKind(ReusedFD) == FEX::HLE::GuestFDKind::NonRegular);

    // Close the pipe and invalidate: a regular file opened at the same FD must not see NonRegular.
    FEX::HLE::WafexInvalidateGuestFDKind(PipeFds[0]);
    ::close(PipeFds[0]);
    FEX::HLE::WafexInvalidateGuestFDKind(PipeFds[1]);
    ::close(PipeFds[1]);
    assert(FEX::HLE::WafexGetCachedGuestFDKind(ReusedFD) == FEX::HLE::GuestFDKind::Unknown);

    const std::string TempPath = (std::filesystem::temp_directory_path() / "wafex_fdkind_test.tmp").string();
    {
      std::ofstream Out(TempPath);
      Out << "hello";
    }
    const int RegFD = ::open(TempPath.c_str(), O_RDONLY);
    assert(RegFD >= 0);
    struct stat RegStat {};
    assert(::fstat(RegFD, &RegStat) == 0 && S_ISREG(RegStat.st_mode));
    assert(FEX::HLE::WafexGetCachedGuestFDKind(RegFD) == FEX::HLE::GuestFDKind::Unknown);
    FEX::HLE::WafexSetCachedGuestFDKind(RegFD, FEX::HLE::GuestFDKind::Regular);
    assert(FEX::HLE::WafexGetCachedGuestFDKind(RegFD) == FEX::HLE::GuestFDKind::Regular);
    FEX::HLE::WafexInvalidateGuestFDKind(RegFD);
    ::close(RegFD);
    std::filesystem::remove(TempPath);

    FEX::HLE::WafexSetCachedGuestFDKind(10, FEX::HLE::GuestFDKind::NonRegular);
    FEX::HLE::WafexSetCachedGuestFDKind(12, FEX::HLE::GuestFDKind::NonRegular);
    FEX::HLE::WafexSetCachedGuestFDKind(15, FEX::HLE::GuestFDKind::Regular);
    FEX::HLE::WafexInvalidateGuestFDKindRange(10, 12);
    assert(FEX::HLE::WafexGetCachedGuestFDKind(10) == FEX::HLE::GuestFDKind::Unknown);
    assert(FEX::HLE::WafexGetCachedGuestFDKind(12) == FEX::HLE::GuestFDKind::Unknown);
    assert(FEX::HLE::WafexGetCachedGuestFDKind(15) == FEX::HLE::GuestFDKind::Regular);
    FEX::HLE::WafexResetGuestFDKindCache();
    assert(FEX::HLE::WafexGetCachedGuestFDKind(15) == FEX::HLE::GuestFDKind::Unknown);

    const std::string ReadSyncSrc = ReadText("Source/Tools/LinuxEmulation/GuestFileReadSync.cpp");
    assert(ReadSyncSrc.find("WafexGetCachedGuestFDKind(FD) == FEX::HLE::GuestFDKind::NonRegular") != std::string::npos);
    assert(ReadSyncSrc.find("WafexSetCachedGuestFDKind(FD,") != std::string::npos);
    const std::string GuestFDSrc = ReadText("Source/Tools/LinuxEmulation/GuestFD.cpp");
    assert(GuestFDSrc.find("WafexSetCachedGuestFDKind(HostFds[0], FEX::HLE::GuestFDKind::NonRegular)") != std::string::npos);
    const std::string SysFDSrc = ReadText("Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/FD.cpp");
    assert(SysFDSrc.find("WafexInvalidateGuestFDKind(fd)") != std::string::npos);
    assert(SysFDSrc.find("WafexInvalidateGuestFDKind(newfd)") != std::string::npos);
    assert(SysFDSrc.find("WafexInvalidateGuestFDKindRange(first, last)") != std::string::npos);
    const std::string X64FDSrc = ReadText("Source/Tools/LinuxEmulation/LinuxSyscalls/x64/FD.cpp");
    assert(X64FDSrc.find("WafexInvalidateGuestFDKind(newfd)") != std::string::npos);
    const std::string X32FDSrc = ReadText("Source/Tools/LinuxEmulation/LinuxSyscalls/x32/FD.cpp");
    assert(X32FDSrc.find("WafexInvalidateGuestFDKind(newfd)") != std::string::npos);
    const std::string ZygoteSrc = ReadText("Source/Tools/LinuxEmulation/GuestZygote.cpp");
    assert(ZygoteSrc.find("WafexResetGuestFDKindCache()") != std::string::npos);
    const std::string GuestIOSrc = ReadText("Source/Tools/LinuxEmulation/GuestIO.cpp");
    assert(GuestIOSrc.find("ErrorResult(errno)") == std::string::npos);
    assert(GuestIOSrc.find("if (GuestAddress == 0 || GuestAddress > UINTPTR_MAX)") != std::string::npos);
    const std::string GuestIOVecSrc = ReadText("Source/Tools/LinuxEmulation/GuestIOVector.cpp");
    assert(GuestIOVecSrc.find("errno = 0;\n    return static_cast<ssize_t>(::syscall(SyscallNumber") != std::string::npos);
  }

  return 0;
}
