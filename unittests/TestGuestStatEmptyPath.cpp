// SPDX-License-Identifier: MIT
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Tools/LinuxEmulation/GuestStat.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/x64/Types.h"

#include <FEXCore/Core/CoreState.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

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

namespace FEX::HLE {
SyscallHandler* _SyscallHandler = nullptr;

int WafexCopyGuestPath(FEXCore::Core::CpuStateFrame* /*Frame*/, std::uint64_t /*GuestPath*/,
                         char* /*HostPath*/, std::size_t /*MaxLength*/) noexcept {
  // The AT_EMPTY_PATH fast path must not call WafexCopyGuestPath.
  assert(false && "WafexCopyGuestPath should not be called for AT_EMPTY_PATH empty path");
  return EFAULT;
}

int ReadOverflowID(const char* /*Path*/, std::uint16_t* OutID) noexcept {
  if (OutID) *OutID = 65534;
  return 0;
}

uint64_t FileManager::Stat(const char*, void*) {
  assert(false && "FileManager::Stat should not be called for AT_EMPTY_PATH");
  return static_cast<uint64_t>(-1);
}
uint64_t FileManager::Lstat(const char*, void*) {
  assert(false && "FileManager::Lstat should not be called for AT_EMPTY_PATH");
  return static_cast<uint64_t>(-1);
}
uint64_t FileManager::NewFSStatAt(int, const char*, struct stat*, int) {
  assert(false && "FileManager::NewFSStatAt should not be called for AT_EMPTY_PATH");
  return static_cast<uint64_t>(-1);
}
} // namespace FEX::HLE

int main() {
  FEXCore::Core::CpuStateFrame Frame {};
  const int FD = ::open("/dev/null", O_RDONLY);
  assert(FD >= 0);

  struct stat Expected {};
  assert(::fstat(FD, &Expected) == 0);

  // 1. WafexGuestNewFstatat with GuestPath == "" and AT_EMPTY_PATH
  struct stat ZeroHost {};
  FEX::HLE::x64::guest_stat Out64 {ZeroHost};
  const char EmptyStr[] = "";
  assert(WafexGuestNewFstatat(&Frame, FD, reinterpret_cast<std::uintptr_t>(EmptyStr),
                                reinterpret_cast<std::uintptr_t>(&Out64), AT_EMPTY_PATH) == 0);
  assert(Out64.st_mode == Expected.st_mode);
  assert(Out64.st_rdev == Expected.st_rdev);

  // 2. WafexGuestNewFstatat with GuestPath == 0 and AT_EMPTY_PATH
  Out64 = FEX::HLE::x64::guest_stat {ZeroHost};
  assert(WafexGuestNewFstatat(&Frame, FD, 0, reinterpret_cast<std::uintptr_t>(&Out64), AT_EMPTY_PATH) == 0);
  assert(Out64.st_mode == Expected.st_mode);

  // 3. WafexGuestFstatat64 with GuestPath == "" and AT_EMPTY_PATH
  alignas(8) std::uint8_t OutStat64[96] {};
  assert(WafexGuestFstatat64(&Frame, FD, reinterpret_cast<std::uintptr_t>(EmptyStr),
                               reinterpret_cast<std::uintptr_t>(OutStat64), AT_EMPTY_PATH) == 0);

  // 4. Invalid FD returns -EBADF cleanly
  assert(WafexGuestNewFstatat(&Frame, -1, reinterpret_cast<std::uintptr_t>(EmptyStr),
                                reinterpret_cast<std::uintptr_t>(&Out64), AT_EMPTY_PATH) ==
         static_cast<std::uint64_t>(-EBADF));

  // 5. Null / UINTPTR_MAX-wraparound GuestOutput returns -EFAULT cleanly
  assert(WafexGuestNewFstatat(&Frame, FD, reinterpret_cast<std::uintptr_t>(EmptyStr), 0, AT_EMPTY_PATH) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestNewFstatat(&Frame, FD, reinterpret_cast<std::uintptr_t>(EmptyStr),
                                std::numeric_limits<std::uintptr_t>::max() - 8, AT_EMPTY_PATH) ==
         static_cast<std::uint64_t>(-EFAULT));
  assert(WafexGuestFstatat64(&Frame, FD, reinterpret_cast<std::uintptr_t>(EmptyStr),
                               std::numeric_limits<std::uintptr_t>::max() - 8, AT_EMPTY_PATH) ==
         static_cast<std::uint64_t>(-EFAULT));

  // 6. Verify GuestStatx.cpp and GuestOpenAt2.cpp wraparound guards and deferred openat2 validation.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };
    const std::string StatxSrc = ReadText("Source/Tools/LinuxEmulation/GuestStatx.cpp");
    assert(StatxSrc.find("GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(GuestStatx)") != std::string::npos);
    const std::string OpenAt2Src = ReadText("Source/Tools/LinuxEmulation/GuestOpenAt2.cpp");
    assert(OpenAt2Src.find("GuestHow == 0 || GuestHow > std::numeric_limits<std::uint64_t>::max() - sizeof(HostHow)") !=
           std::string::npos);
    assert(OpenAt2Src.find("ValidateOpenHow") != std::string::npos);

    // 7. Verify GuestStatFS.cpp, GuestCacheStat.cpp, and GuestFileHandle.cpp guards & deferred F_GETFD.
    const std::string StatFSSrc = ReadText("Source/Tools/LinuxEmulation/GuestStatFS.cpp");
    assert(StatFSSrc.find("GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(Guest)") != std::string::npos);
    assert(StatFSSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(StatFSSrc.find("if (FEX::HLE::_SyscallHandler == nullptr)") != std::string::npos);

    const std::string CacheStatSrc = ReadText("Source/Tools/LinuxEmulation/GuestCacheStat.cpp");
    assert(CacheStatSrc.find("CheckDescriptorOnFault") != std::string::npos);
    assert(CacheStatSrc.find("Size <= UINTPTR_MAX - Address") != std::string::npos);

    const std::string HandleSrc = ReadText("Source/Tools/LinuxEmulation/GuestFileHandle.cpp");
    assert(HandleSrc.find("if (GuestAddress == 0) {\n    return false;\n  }") != std::string::npos);
    assert(HandleSrc.find("FEX::HLE::_SyscallHandler != nullptr") != std::string::npos);

    // 8. Verify GuestPathAt.cpp and GuestPathOps.cpp empty-path, invalid dirfd, and errno hygiene.
    const std::string PathAtSrc = ReadText("Source/Tools/LinuxEmulation/GuestPathAt.cpp");
    assert(PathAtSrc.find("IsInvalidRelativeDirFD") != std::string::npos);
    assert(PathAtSrc.find("AT_FDCWD") != std::string::npos);
    assert(PathAtSrc.find("AT_EMPTY_PATH") != std::string::npos);
    assert(PathAtSrc.find("errno = 0;") != std::string::npos);

    const std::string PathOpsSrc = ReadText("Source/Tools/LinuxEmulation/GuestPathOps.cpp");
    assert(PathOpsSrc.find("ResultFromHostCall") != std::string::npos);
    assert(PathOpsSrc.find("ErrorResult(ENOENT)") != std::string::npos);
    assert(PathOpsSrc.find("errno = 0;") != std::string::npos);

    // 9. XAttr, XattrAt, and Utimens wrappers guard null/overflow user ranges, fast-fail negative FDs, and clear errno.
    const std::string XAttrSrc = ReadText("Source/Tools/LinuxEmulation/GuestXAttr.cpp");
    assert(XAttrSrc.find("GuestOutput == 0 || GuestOutput > UINTPTR_MAX || Result - 1 > UINTPTR_MAX - static_cast<uintptr_t>(GuestOutput)") !=
           std::string::npos);
    assert(XAttrSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(XAttrSrc.find("errno = 0;") != std::string::npos);

    const std::string XAttrWriteSrc = ReadText("Source/Tools/LinuxEmulation/GuestXAttrWrite.cpp");
    assert(XAttrWriteSrc.find("GuestValue == 0 || GuestValue > UINTPTR_MAX || Size - 1 > UINTPTR_MAX - static_cast<uintptr_t>(GuestValue)") !=
           std::string::npos);
    assert(XAttrWriteSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }") != std::string::npos);
    assert(XAttrWriteSrc.find("errno = 0;") != std::string::npos);

    const std::string XattrAtSrc = ReadText("Source/Tools/LinuxEmulation/GuestXattrAt.cpp");
    assert(XattrAtSrc.find("if (Address == 0 || Address > UINTPTR_MAX)") != std::string::npos);
    assert(XattrAtSrc.find("errno = 0;") != std::string::npos);

    const std::string UtimensSrc = ReadText("Source/Tools/LinuxEmulation/GuestUtimens.cpp");
    assert(UtimensSrc.find("GuestTimes > UINTPTR_MAX || sizeof(GuestTimesValue) - 1 > UINTPTR_MAX - static_cast<std::uintptr_t>(GuestTimes)") !=
           std::string::npos);
    assert(UtimensSrc.find("Address == 0 || Address > UINTPTR_MAX || sizeof(GuestTimes) - 1 > UINTPTR_MAX - static_cast<std::uintptr_t>(Address)") !=
           std::string::npos);

    // 10. Verify FDGetXAttr FD < 0 guard and GuestBpf/GuestLSM/GuestQuota/GuestSyslog hardening.
    const auto FDGetPos = XAttrSrc.find("FDGetXAttr(");
    assert(FDGetPos != std::string::npos);
    assert(XAttrSrc.find("if (FD < 0) {\n    return ErrorResult(EBADF);\n  }", FDGetPos) != std::string::npos);

    const std::string BpfSrc = ReadText("Source/Tools/LinuxEmulation/GuestBpf.cpp");
    assert(BpfSrc.find("long DuplicateGuestFD(std::int32_t GuestFD)") != std::string::npos);
    assert(BpfSrc.find("if (GuestFD < 0) {\n    return -EBADF;\n  }") != std::string::npos);
    assert(BpfSrc.find("errno = 0;") != std::string::npos);

    const std::string LSMSrc = ReadText("Source/Tools/LinuxEmulation/GuestLSM.cpp");
    assert(LSMSrc.find("ValidGuestRange(std::uint64_t Address, std::size_t Size)") != std::string::npos);
    assert(LSMSrc.find("if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max())") != std::string::npos);
    assert(LSMSrc.find("errno = 0;") != std::string::npos);

    const std::string QuotaSrc = ReadText("Source/Tools/LinuxEmulation/GuestQuota.cpp");
    assert(QuotaSrc.find("GuestRangeFits(std::uint64_t Address, std::size_t Size)") != std::string::npos);
    assert(QuotaSrc.find("errno = 0;") != std::string::npos);

    const std::string SyslogSrc = ReadText("Source/Tools/LinuxEmulation/GuestSyslog.cpp");
    assert(SyslogSrc.find("IsGuestTaskRange(std::uint64_t Address, std::size_t Size, std::uint64_t Limit)") != std::string::npos);
    assert(SyslogSrc.find("errno = 0;") != std::string::npos);

    // 11. Verify GuestLegacyFileTime, GuestLegacyMmap, GuestLegacyUname, and GuestMiscSyscalls guards.
    const std::string LegacyTimeSrc = ReadText("Source/Tools/LinuxEmulation/GuestLegacyFileTime.cpp");
    assert(LegacyTimeSrc.find("CopyGuestTimes(std::uint64_t GuestTimes, T& Out)") != std::string::npos);
    assert(LegacyTimeSrc.find("GuestTimes > UINTPTR_MAX || sizeof(T) - 1 > UINTPTR_MAX - static_cast<std::uintptr_t>(GuestTimes)") !=
           std::string::npos);
    assert(LegacyTimeSrc.find("errno = 0;") != std::string::npos);

    const std::string LegacyMmapSrc = ReadText("Source/Tools/LinuxEmulation/GuestLegacyMmap.cpp");
    assert(LegacyMmapSrc.find("GuestArguments == 0 || sizeof(Captured) - 1 > UINT32_MAX - GuestArguments") != std::string::npos);

    const std::string LegacyUnameSrc = ReadText("Source/Tools/LinuxEmulation/GuestLegacyUname.cpp");
    assert(LegacyUnameSrc.find("GuestOutput == 0 || sizeof(GuestUtsname) - 1 > UINT32_MAX - GuestOutput") != std::string::npos);
    assert(LegacyUnameSrc.find("FEX::HLE::_SyscallHandler == nullptr") != std::string::npos);

    const std::string MiscSrc = ReadText("Source/Tools/LinuxEmulation/GuestMiscSyscalls.cpp");
    assert(MiscSrc.find("errno = 0;") != std::string::npos);

    // 12. Verify GuestFileMutation and GuestFileTransfer clear errno before host/transfer calls.
    const std::string FileMutationSrc = ReadText("Source/Tools/LinuxEmulation/GuestFileMutation.cpp");
    assert(FileMutationSrc.find("errno = 0;\n    if (::ftruncate(FD, static_cast<off_t>(Length)) != 0)") != std::string::npos);
    assert(FileMutationSrc.find("errno = 0;\n    const int Result = HostOperation(HostPath);") != std::string::npos);
    assert(FileMutationSrc.find("errno = 0;\n    const ssize_t Result = ::pread(FD, Bytes.data(), Bytes.size(), static_cast<off_t>(Offset));") !=
           std::string::npos);
    assert(FileMutationSrc.find("errno = 0;\n    if (::fstat(Context.SourceFD, &SourceStatus) != 0)") != std::string::npos);
    assert(FileMutationSrc.find("errno = 0;\n  const ScopedFileDescriptor Source {::fcntl(InFD, F_DUPFD_CLOEXEC, 0)};") !=
           std::string::npos);
    assert(FileMutationSrc.find("errno = PinError != 0 ? PinError : EIO;") != std::string::npos);

    const std::string FileTransferSrc = ReadText("Source/Tools/LinuxEmulation/GuestFileTransfer.cpp");
    assert(FileTransferSrc.find("errno = 0;\n  const long Result = FEX::HLE::WafexSendfileStable(") != std::string::npos);
    assert(FileTransferSrc.find("errno = 0;\n      Result = FEX::HLE::WafexSendfileStable(") != std::string::npos);
    assert(FileTransferSrc.find("errno = 0;\n    Result = FEX::HLE::WafexSendfileStable(") != std::string::npos);
    assert(FileTransferSrc.find("errno = 0;\n      PipeToFileResult = FEX::HLE::WafexSplicePipeToFileStable(") != std::string::npos);
  }

  ::close(FD);
  return 0;
}
