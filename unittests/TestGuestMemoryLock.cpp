// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemory.h"
#include "Tools/LinuxEmulation/GuestMemoryLock.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "../ThunkLibs/libz/GuestAllocatorPackets.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

namespace FEXCore::CPU {
WasmGuestExecutionScope::WasmGuestExecutionScope(FEXCore::Core::CpuStateFrame* Frame) noexcept
  : PreviousFrame {Frame} {}
WasmGuestExecutionScope::~WasmGuestExecutionScope() noexcept = default;
WasmGuestMemoryGuard::WasmGuestMemoryGuard() noexcept = default;
WasmGuestMemoryGuard::~WasmGuestMemoryGuard() = default;
} // namespace FEXCore::CPU

extern "C" int Wasm64CopyFromUser(void* Dest, const void* Src, std::size_t Size) {
  const auto Addr = reinterpret_cast<std::uintptr_t>(Src);
  if (Addr == 0 || Addr == 0x20000) {
    return EFAULT;
  }
  if (Size != 0) {
    std::memcpy(Dest, Src, Size);
  }
  return 0;
}

extern "C" int Wasm64CopyToUser(void* Dest, const void* Src, std::size_t Size) {
  if (Dest == nullptr && Size != 0) {
    return EFAULT;
  }
  if (Size != 0) {
    std::memcpy(Dest, Src, Size);
  }
  return 0;
}

namespace {
std::uint64_t Err(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}
} // namespace

int main() {
  FEXCore::CPU::WasmGuestAddressSpace AddressSpace;
  assert(AddressSpace.Map(0x10000, 0x2000, FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write) == 0);

  FEXCore::Core::CpuStateFrame Frame {};
  Wafex::SetGuestMemoryLockTestAddressSpace(&AddressSpace);

  // 1. mlock / munlock / mlock2: len == 0 always succeeds, mapped succeeds, unmapped -> ENOMEM, bad flags -> EINVAL.
  assert(WafexGuestMlock64(&Frame, 0x99999000ULL, 0) == 0);
  assert(WafexGuestMlock64(&Frame, 0x10000, 0x2000) == 0);
  assert(WafexGuestMlock64(&Frame, 0x10010, 0x100) == 0);
  assert(WafexGuestMlock64(&Frame, 0x10000, 0x3000) == Err(ENOMEM));
  assert(WafexGuestMlock64(&Frame, std::numeric_limits<std::uint64_t>::max() - 16, 64) == Err(ENOMEM));

  assert(WafexGuestMunlock64(&Frame, 0x10000, 0x2000) == 0);
  assert(WafexGuestMunlock64(&Frame, 0x20000, 0x1000) == Err(ENOMEM));

  assert(WafexGuestMlock264(&Frame, 0x10000, 0x2000, 0) == 0);
  assert(WafexGuestMlock264(&Frame, 0x10000, 0x2000, 1) == 0);
  assert(WafexGuestMlock264(&Frame, 0x10000, 0x2000, 2) == Err(EINVAL));
  assert(WafexGuestMlock264(&Frame, 0x20000, 0x1000, 1) == Err(ENOMEM));

  // 2. set_mempolicy_home_node: page alignment, flags == 0, home_node == 0, mapped range.
  assert(WafexGuestSetMempolicyHomeNode64(&Frame, 0x10000, 0x2000, 0, 0) == 0);
  assert(WafexGuestSetMempolicyHomeNode64(&Frame, 0x10001, 0x1000, 0, 0) == Err(EINVAL));
  assert(WafexGuestSetMempolicyHomeNode64(&Frame, 0x10000, 0x1000, 1, 0) == Err(EINVAL));
  assert(WafexGuestSetMempolicyHomeNode64(&Frame, 0x10000, 0x1000, 0, 1) == Err(EINVAL));
  assert(WafexGuestSetMempolicyHomeNode64(&Frame, 0x20000, 0x1000, 0, 0) == Err(ENOMEM));

  // 3. acct / swapon / swapoff: fault on unmapped guest string, EPERM on mapped guest string (or nullptr for acct).
  assert(WafexGuestAcct64(&Frame, 0) == Err(EPERM));
  assert(WafexGuestAcct64(&Frame, 0x20000) == Err(EFAULT));
  assert(WafexGuestSwapon64(&Frame, 0, 0) == Err(EFAULT));
  assert(WafexGuestSwapoff64(&Frame, 0x20000) == Err(EFAULT));

  char PathBuf[64] {};
  std::memcpy(PathBuf, "/tmp/swap", 10);
  const auto PathAddr = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(PathBuf));
  assert(WafexGuestAcct64(&Frame, PathAddr) == Err(EPERM));
  assert(WafexGuestSwapon64(&Frame, PathAddr, 0) == Err(EPERM));
  assert(WafexGuestSwapoff64(&Frame, PathAddr) == Err(EPERM));

  // 4. mseal / pkey_mprotect.
  assert(WafexGuestMseal64(&Frame, 0x10000, 0x1000, 0) == Err(ENOSYS));
  assert(WafexGuestPkeyMprotect64(&Frame, 0x10000, 0x1000, 1, 0) == Err(ENOSYS));
  assert(WafexGuestPkeyMprotect64(&Frame, 0x10000, 0x1000, 1, 3) == Err(EINVAL));

  // 5. Fast-fail checks without Frame / scope and GuestTaskAddressLimit boundary.
  assert(WafexGuestAcct64(nullptr, 0) == Err(EPERM));
  assert(WafexGuestAcct64(nullptr, PathAddr) == Err(EFAULT));
  assert(WafexGuestSwapon64(nullptr, 0, 0) == Err(EFAULT));
  assert(WafexGuestSwapoff64(nullptr, 0) == Err(EFAULT));
  assert(WafexGuestMlock264(nullptr, 0x10000, 0x2000, 2) == Err(EINVAL));
  assert(WafexGuestSetMempolicyHomeNode64(nullptr, 0x10001, 0x1000, 0, 0) == Err(EINVAL));
  assert(WafexGuestMlock64(&Frame, std::uint64_t {1} << 48, 0x1000) == Err(ENOMEM));

  // 6. Unaligned page-spanning mlock, UINT64_MAX length overflow, and zero-length mlock2/home_node.
  assert(WafexGuestMlock64(&Frame, 0x10FFF, 0x100) == 0);
  assert(WafexGuestMlock64(&Frame, 0x11FFF, 0x100) == Err(ENOMEM));
  assert(WafexGuestMlock64(&Frame, 0x10000, std::numeric_limits<std::uint64_t>::max()) == Err(ENOMEM));
  assert(WafexGuestMlock264(&Frame, 0x10000, 0, 1) == 0);
  assert(WafexGuestSetMempolicyHomeNode64(&Frame, 0x10000, 0, 0, 0) == 0);

  // 7. Non-replacing Map() fast path: EEXIST on overlap, and adjacent left/right merge.
  assert(AddressSpace.Map(0x11000, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write, false) == -EEXIST);
  assert(AddressSpace.Map(0x12000, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write, false) == 0);
  assert(AddressSpace.Map(0x14000, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write, false) == 0);
  assert(AddressSpace.Map(0x13000, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write, false) == 0);
  assert(WafexGuestMlock64(&Frame, 0x10000, 0x5000) == 0);
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Captured;
  assert(AddressSpace.CaptureMappings(Captured) == 0);
  assert(Captured.size() == 1 && Captured[0].Base == 0x10000 && Captured[0].Length == 0x5000);

  // 8. PrepareMapBacking -EEXIST and PrepareUnmap no-overlap fast paths preserve mappings.
  FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prepared;
  assert(AddressSpace.PrepareMapBacking(0x11000, 0x11000, 0x1000,
                                        FEXCore::CPU::WasmGuestAddressSpace::Read, false, Prepared) == -EEXIST);
  assert(AddressSpace.PrepareUnmap(0x20000, 0x1000, Prepared) == 0);
  assert(AddressSpace.PublishMappings(std::move(Prepared)) == 0);
  Captured.clear();
  assert(AddressSpace.CaptureMappings(Captured) == 0);
  assert(Captured.size() == 1 && Captured[0].Base == 0x10000 && Captured[0].Length == 0x5000);

  // 9. HasSharedFileMappingsLocked is false when only anonymous mappings exist, and CaptureSharedFileMappings is empty.
  {
    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    assert(!AddressSpace.HasSharedFileMappingsLocked(Guard));
  }
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> SharedFiles;
  assert(AddressSpace.CaptureSharedFileMappings(SharedFiles) == 0 && SharedFiles.empty());

  // 10. GuestTaskAddressLimit exact boundary and overflow rounding.
  constexpr std::uint64_t TaskTopPage = (std::uint64_t {1} << 48) - 0x1000;
  assert(AddressSpace.Map(TaskTopPage, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read) == 0);
  assert(WafexGuestMlock64(&Frame, TaskTopPage, 0x1000) == 0);
  assert(WafexGuestMlock64(&Frame, TaskTopPage, 0x1001) == Err(ENOMEM));

  // 11. ValidateGuestString PATH_MAX boundary (NUL within PATH_MAX -> EPERM, no NUL -> ENAMETOOLONG).
  {
    std::array<char, 4096> MaxPath {};
    MaxPath.fill('a');
    MaxPath.back() = '\0';
    const auto MaxPathAddr = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(MaxPath.data()));
    assert(WafexGuestAcct64(&Frame, MaxPathAddr) == Err(EPERM));

    MaxPath.back() = 'a';
    assert(WafexGuestAcct64(&Frame, MaxPathAddr) == Err(ENAMETOOLONG));
    assert(WafexGuestSwapon64(&Frame, MaxPathAddr, 0) == Err(ENAMETOOLONG));
    assert(WafexGuestSwapoff64(&Frame, MaxPathAddr) == Err(ENAMETOOLONG));
  }

  // 12. Null AddressSpace returns ENOMEM for non-zero Len and 0 for Len == 0.
  Wafex::SetGuestMemoryLockTestAddressSpace(nullptr);
  assert(WafexGuestMlock64(&Frame, 0x10000, 0x1000) == Err(ENOMEM));
  assert(WafexGuestMlock64(&Frame, 0x10000, 0) == 0);

  // 13. WasmGuestAddressSpace::PrepareMappings boundary checks (empty, unaligned, overlapping, valid sorted publish).
  {
    FEXCore::CPU::WasmGuestAddressSpace SnapshotAS;
    FEXCore::CPU::WasmGuestAddressSpace::PreparedMappings Prep;
    assert(SnapshotAS.PrepareMappings({}, Prep) == 0);
    assert(SnapshotAS.PublishMappings(std::move(Prep)) == 0);
    std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Out;
    assert(SnapshotAS.CaptureMappings(Out) == 0 && Out.empty());

    const std::array<FEXCore::CPU::WasmGuestAddressSpace::Mapping, 1> Unaligned {
      FEXCore::CPU::WasmGuestAddressSpace::Mapping {0x10001, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read},
    };
    assert(SnapshotAS.PrepareMappings(Unaligned, Prep) == -EINVAL);

    const std::array<FEXCore::CPU::WasmGuestAddressSpace::Mapping, 2> Overlapping {
      FEXCore::CPU::WasmGuestAddressSpace::Mapping {0x20000, 0x2000, FEXCore::CPU::WasmGuestAddressSpace::Read},
      FEXCore::CPU::WasmGuestAddressSpace::Mapping {0x21000, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read},
    };
    assert(SnapshotAS.PrepareMappings(Overlapping, Prep) == -EINVAL);

    const std::array<FEXCore::CPU::WasmGuestAddressSpace::Mapping, 2> Valid {
      FEXCore::CPU::WasmGuestAddressSpace::Mapping {0x20000, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read},
      FEXCore::CPU::WasmGuestAddressSpace::Mapping {0x22000, 0x2000, FEXCore::CPU::WasmGuestAddressSpace::Read | FEXCore::CPU::WasmGuestAddressSpace::Write},
    };
    assert(SnapshotAS.PrepareMappings(Valid, Prep) == 0);
    assert(SnapshotAS.PublishMappings(std::move(Prep)) == 0);
    assert(SnapshotAS.CaptureMappings(Out) == 0 && Out.size() == 2);
  }

  // 14. GuestProcessMemory / GuestProcessName / GuestProcessQuery stack fast-path & zero-heap checks.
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

    const std::string ProcMemSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestProcessMemory.cpp");
    assert(ProcMemSrc.find("constexpr std::size_t FastIovCount = 8;") != std::string::npos);
    assert(ProcMemSrc.find("LocalStack") != std::string::npos);
    assert(ProcMemSrc.find("RemoteStack") != std::string::npos);
    assert(ProcMemSrc.find("std::vector") == std::string::npos);

    const std::string ProcNameSrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestProcessName.cpp");
    assert(ProcNameSrc.find("constexpr std::size_t LinuxTaskCommLen = 16;") != std::string::npos);
    assert(ProcNameSrc.find("std::array<char, LinuxTaskCommLen> HostName {};") != std::string::npos);
    assert(ProcNameSrc.find("std::malloc") == std::string::npos);
    assert(ProcNameSrc.find("std::vector") == std::string::npos);

    const std::string ProcQuerySrc = ReadFileStr(Root + "Source/Tools/LinuxEmulation/GuestProcessQuery.cpp");
    assert(ProcQuerySrc.find("std::malloc") == std::string::npos);
    assert(ProcQuerySrc.find("std::vector") == std::string::npos);
  }

  // 14. GuestAddressSpace Unmap/Protect/SetForkPolicy/CheckLocked overflow & alignment bounds.
  {
    assert(AddressSpace.Unmap(0x10001, 0x1000) == -EINVAL);
    assert(AddressSpace.Unmap(0x10000, 0) == -EINVAL);
    assert(AddressSpace.Unmap(std::numeric_limits<std::uint64_t>::max() - 0xFFFULL, 0x2000) == -EINVAL);
    assert(AddressSpace.Protect(0x10000, 0x1000, 0x80000000U) == -EINVAL);
    assert(AddressSpace.SetWipeOnFork(0x90000, 0x1000, true) == -ENOMEM);
    assert(AddressSpace.SetDontFork(0x10001, 0x1000, true) == -EINVAL);

    FEXCore::CPU::WasmGuestMemoryGuard Guard;
    const auto OverflowCheck =
      AddressSpace.CheckLocked(std::numeric_limits<std::uint64_t>::max() - 0xFFFULL, 0x2000, 0, Guard);
    assert(OverflowCheck.Kind == FEXCore::CPU::WasmGuestAddressSpace::CheckKind::Unmapped);
  }

  // 15. Unmapped holes between mapped regions, wraparound near UINT64_MAX, and set_mempolicy_home_node edge cases.
  {
    Wafex::SetGuestMemoryLockTestAddressSpace(&AddressSpace);
    assert(AddressSpace.Map(0x30000, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read) == 0);
    assert(AddressSpace.Map(0x32000, 0x1000, FEXCore::CPU::WasmGuestAddressSpace::Read) == 0);

    // Spanning an unmapped hole [0x31000, 0x32000) fails with ENOMEM for mlock, munlock, mlock2, and set_mempolicy_home_node.
    assert(WafexGuestMlock64(&Frame, 0x30000, 0x3000) == Err(ENOMEM));
    assert(WafexGuestMunlock64(&Frame, 0x30000, 0x3000) == Err(ENOMEM));
    assert(WafexGuestMlock264(&Frame, 0x30000, 0x3000, 1) == Err(ENOMEM));
    assert(WafexGuestSetMempolicyHomeNode64(&Frame, 0x30000, 0x3000, 0, 0) == Err(ENOMEM));

    // Unaligned range crossing from mapped 0x30000 into unmapped 0x31000 fails; within mapped [0x30000, 0x31000) succeeds.
    assert(WafexGuestMlock64(&Frame, 0x30FFF, 2) == Err(ENOMEM));
    assert(WafexGuestMlock64(&Frame, 0x30FFF, 1) == 0);

    // Wraparound near UINT64_MAX (Addr + Len overflow and End + GuestPageMask overflow).
    assert(WafexGuestMlock64(&Frame, std::numeric_limits<std::uint64_t>::max() - 0xFFFULL, 0x2000) == Err(ENOMEM));
    assert(WafexGuestMunlock64(&Frame, std::numeric_limits<std::uint64_t>::max() - 0x100ULL, 0x200) == Err(ENOMEM));
    assert(WafexGuestMlock264(&Frame, std::numeric_limits<std::uint64_t>::max() - 0x100ULL, 0x200, 1) == Err(ENOMEM));

    // HasSharedFileMappingForInodeLocked and HasRegularFileMappingForInodeLocked return false when only anonymous mappings exist.
    {
      FEXCore::CPU::WasmGuestMemoryGuard Guard;
      assert(!AddressSpace.HasSharedFileMappingsLocked(Guard));
      assert(!AddressSpace.HasSharedFileMappingForInodeLocked(1, 2, Guard));
      assert(!AddressSpace.HasRegularFileMappingForInodeLocked(1, 2, Guard));
    }

    // set_mempolicy_home_node unaligned start with len == 0 -> EINVAL; >= GuestTaskAddressLimit with len > 0 -> ENOMEM.
    assert(WafexGuestSetMempolicyHomeNode64(&Frame, 0x30001, 0, 0, 0) == Err(EINVAL));
    assert(WafexGuestSetMempolicyHomeNode64(&Frame, std::uint64_t {1} << 48, 0x1000, 0, 0) == Err(ENOMEM));

    // Verify Wave 324 hardening in GuestMappings.cpp and GuestMappingSync.cpp.
    auto ReadText = [](const char* Path) -> std::string {
      std::FILE* F = std::fopen(Path, "rb");
      if (F == nullptr) {
        const std::string ParentPath = std::string("../") + Path;
        F = std::fopen(ParentPath.c_str(), "rb");
      }
      assert(F != nullptr);
      std::string Out;
      char Buf[4096];
      while (const std::size_t N = std::fread(Buf, 1, sizeof(Buf), F)) {
        Out.append(Buf, N);
      }
      std::fclose(F);
      return Out;
    };
    const std::string MappingsSrc = ReadText("Source/Tools/LinuxEmulation/GuestMappings.cpp");
    assert(MappingsSrc.find("VMA.Length > std::numeric_limits<uint64_t>::max() - Base") != std::string::npos);
    const std::string SyncSrc = ReadText("Source/Tools/LinuxEmulation/GuestMappingSync.cpp");
    assert(SyncSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);") != std::string::npos);
    assert(SyncSrc.find("NowPtr->tv_sec >= 0 && NowPtr->tv_nsec >= 0") != std::string::npos);

    // Verify Wave 325 hardening in UserMemory.cpp, UserMemoryPartial.cpp, and SoftwareMapLifecycle.cpp.
    const std::string UserMemSrc = ReadText("Source/Tools/LinuxEmulation/UserMemory.cpp");
    assert(UserMemSrc.find("if (TotalSize > UINT64_MAX - Address)") != std::string::npos);
    assert(UserMemSrc.find("if (Dest == nullptr || Src == nullptr) {\n    return EFAULT;") != std::string::npos);
    const std::string UserMemPartialSrc = ReadText("Source/Tools/LinuxEmulation/UserMemoryPartial.cpp");
    assert(UserMemPartialSrc.find("if (Dest == nullptr || Src == nullptr) {\n    return Size;") != std::string::npos);
    const std::string LifecycleSrc = ReadText("Source/Tools/LinuxEmulation/SoftwareMapLifecycle.cpp");
    assert(LifecycleSrc.find("if (Context == nullptr || Handler == nullptr) {\n    return;\n  }") != std::string::npos);

    // Verify Wave 330 cleanup & hardening in GuestSharedMemoryMapping.cpp, GuestNuma.cpp, GuestResidency.cpp, and GuestAdvice.cpp.
    const std::string ShmMapSrc = ReadText("Source/Tools/LinuxEmulation/GuestSharedMemoryMapping.cpp");
    assert(ShmMapSrc.find("GuestProtectionMask") == std::string::npos);
    const std::string NumaSrc = ReadText("Source/Tools/LinuxEmulation/GuestNuma.cpp");
    assert(NumaSrc.find("GuestAddress == 0 || GuestAddress > UINTPTR_MAX ||\n      Size > UINTPTR_MAX - static_cast<std::uintptr_t>(GuestAddress)") != std::string::npos);
    const std::string ResidencySrc = ReadText("Source/Tools/LinuxEmulation/GuestResidency.cpp");
    assert(ResidencySrc.find("Size <= GuestTaskAddressLimit - Address") != std::string::npos);
    const std::string AdviceSrc = ReadText("Source/Tools/LinuxEmulation/GuestAdvice.cpp");
    assert(AdviceSrc.find("Length > std::numeric_limits<std::uint64_t>::max() - GuestPageMask") != std::string::npos);

    // Verify GuestBpf zero-divisor guards and GuestAIO result upper-bound checks.
    const std::string BpfBatchSrc = ReadText("Source/Tools/LinuxEmulation/GuestBpf.cpp");
    assert(BpfBatchSrc.find("if (AllocationCount64 == 0 || KeySize == 0 || ValueSize == 0 ||") != std::string::npos);
    assert(BpfBatchSrc.find("if (!ToSize(Info.key_size, KeySize) || KeySize == 0 ||") != std::string::npos);
    assert(BpfBatchSrc.find("if (ValueSize == 0 || RequestedCount > std::numeric_limits<std::size_t>::max() / ValueSize)") !=
           std::string::npos);
    const std::string AioBoundSrc = ReadText("Source/Tools/LinuxEmulation/GuestAIO.cpp");
    assert(AioBoundSrc.find("if (static_cast<std::uint64_t>(Result) > MaxReap)") != std::string::npos);
    assert(AioBoundSrc.find("if (Result > 0 && static_cast<std::uint64_t>(Result) > SubmitCount)") != std::string::npos);

    // Pure behavioral check of libz GuestAllocatorPackets ABI layout and values.
    {
      using Wafex::LibZInternal::GuestAllocatePacket;
      using Wafex::LibZInternal::GuestFreePacket;
      static_assert(offsetof(GuestAllocatePacket, Opaque) == 0);
      static_assert(offsetof(GuestAllocatePacket, Items) == 8);
      static_assert(offsetof(GuestAllocatePacket, Size) == 12);
      static_assert(offsetof(GuestAllocatePacket, Result) == 16);
      static_assert(offsetof(GuestFreePacket, Opaque) == 0);
      static_assert(offsetof(GuestFreePacket, Address) == 8);

      GuestAllocatePacket AllocPkt {0x123456789ABCDEF0ULL, 4, 64, 0};
      assert(AllocPkt.Opaque == 0x123456789ABCDEF0ULL);
      assert(AllocPkt.Items == 4 && AllocPkt.Size == 64 && AllocPkt.Result == 0);

      GuestFreePacket FreePkt {0x123456789ABCDEF0ULL, 0xCAFEBABEULL};
      assert(FreePkt.Opaque == 0x123456789ABCDEF0ULL && FreePkt.Address == 0xCAFEBABEULL);
    }
  }

  return 0;
}
