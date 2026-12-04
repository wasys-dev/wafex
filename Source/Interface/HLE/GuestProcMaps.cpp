// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestProcMaps.h"

#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GuestBacking.h"
#include "FEXWasm/GuestExecutionScope.h"
#include "FEXWasm/HostSyscall.h"

#include "LinuxSyscalls/FileManagement.h"
#include "LinuxSyscalls/Syscalls.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/SignalScopeGuards.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/memfd.h>
#include <linux/limits.h>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

namespace FEX::HLE {
namespace {
std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

class ScopedFileDescriptor final {
public:
  explicit ScopedFileDescriptor(int FD = -1) noexcept
    : FD {FD} {}

  ~ScopedFileDescriptor() noexcept {
    const int SavedErrno = errno;
    if (FD >= 0) {
      (void)::close(FD);
    }
    errno = SavedErrno;
  }

  ScopedFileDescriptor(const ScopedFileDescriptor&) = delete;
  ScopedFileDescriptor& operator=(const ScopedFileDescriptor&) = delete;

  [[nodiscard]] int Get() const noexcept {
    return FD;
  }

  [[nodiscard]] int Release() noexcept {
    const int Result = FD;
    FD = -1;
    return Result;
  }

private:
  int FD;
};

bool MatchesCanonicalID(const char* Digits, std::size_t Length, std::uint32_t Expected) noexcept {
  if (Digits == nullptr || Length == 0 || Expected == 0 || (Length > 1 && Digits[0] == '0')) {
    return false;
  }

  std::uint32_t Parsed {};
  for (std::size_t Index = 0; Index < Length; ++Index) {
    const char Digit = Digits[Index];
    if (Digit < '0' || Digit > '9') {
      return false;
    }
    const std::uint32_t Value = static_cast<std::uint32_t>(Digit - '0');
    if (Parsed > (UINT32_MAX - Value) / 10) {
      return false;
    }
    Parsed = Parsed * 10 + Value;
  }
  return Parsed == Expected;
}

bool IsSupportedPath(FEXCore::Core::CpuStateFrame* Frame, const char* Path) noexcept {
  if (Path == nullptr) {
    return false;
  }
  if (std::strcmp(Path, "/proc/self/maps") == 0 || std::strcmp(Path, "/proc/thread-self/maps") == 0) {
    return true;
  }
  if (std::strncmp(Path, "/proc/", 6) != 0 || Frame == nullptr || Frame->Thread == nullptr) {
    return false;
  }

  constexpr char MapsSuffix[] = "/maps";
  const std::size_t PathLength = std::strlen(Path);
  constexpr std::size_t PrefixLength = sizeof("/proc/") - 1;
  constexpr std::size_t SuffixLength = sizeof(MapsSuffix) - 1;
  if (PathLength <= PrefixLength + SuffixLength || std::memcmp(Path + PathLength - SuffixLength, MapsSuffix, SuffixLength) != 0) {
    return false;
  }

  auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  if (ThreadObject == nullptr) {
    return false;
  }

  const char* ID = Path + PrefixLength;
  const std::size_t IDLength = PathLength - PrefixLength - SuffixLength;
  return MatchesCanonicalID(ID, IDLength, ThreadObject->ThreadInfo.PID) ||
         MatchesCanonicalID(ID, IDLength, ThreadObject->ThreadInfo.TID.load(std::memory_order_relaxed));
}

bool IsSupportedFlags(std::uint64_t Flags) noexcept {
  if ((Flags & O_ACCMODE) != O_RDONLY) {
    return false;
  }
#ifdef O_PATH
  if ((Flags & O_PATH) != 0) {
    return false;
  }
#endif

  std::uint64_t AllowedFlags {};
#ifdef O_CLOEXEC
  AllowedFlags |= O_CLOEXEC;
#endif
#ifdef O_LARGEFILE
  AllowedFlags |= O_LARGEFILE;
#endif
#ifdef O_NOFOLLOW
  AllowedFlags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
  AllowedFlags |= O_NONBLOCK;
#endif
#ifdef O_NOCTTY
  AllowedFlags |= O_NOCTTY;
#endif
  return (Flags & ~AllowedFlags) == static_cast<std::uint64_t>(O_RDONLY);
}

bool SameDirectoryIdentity(const struct stat& A, const struct stat& B) noexcept {
  return S_ISDIR(A.st_mode) && S_ISDIR(B.st_mode) && A.st_dev == B.st_dev && A.st_ino == B.st_ino;
}

bool IsCurrentProcDirectoryFD(FEXCore::Core::CpuStateFrame* Frame, int DirFD, std::uint64_t Flags) noexcept {
  if (DirFD == AT_FDCWD || Frame == nullptr || Frame->Thread == nullptr || !IsSupportedFlags(Flags)) {
    return false;
  }

  // Pin the descriptor while checking its identity so a concurrent close and
  // reuse cannot turn a proc-directory match into a foreign directory match.
  errno = 0;
  const int PinnedFD = ::fcntl(DirFD, F_DUPFD_CLOEXEC, 0);
  if (PinnedFD < 0) {
    return false;
  }
  ScopedFileDescriptor PinnedDirectory {PinnedFD};

  struct stat PinnedStat {};
  if (::fstat(PinnedFD, &PinnedStat) < 0 || !S_ISDIR(PinnedStat.st_mode)) {
    return false;
  }

  char FDPath[64];
  const int FDPathLength = std::snprintf(FDPath, sizeof(FDPath), "/proc/self/fd/%d", PinnedFD);
  if (FDPathLength < 0 || static_cast<std::size_t>(FDPathLength) >= sizeof(FDPath)) {
    return false;
  }

  char LinkTarget[128];
  const ssize_t LinkLength = ::readlink(FDPath, LinkTarget, sizeof(LinkTarget));
  if (LinkLength <= 0 || static_cast<std::size_t>(LinkLength) >= sizeof(LinkTarget)) {
    return false;
  }

  auto* ThreadObject = FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
  if (ThreadObject == nullptr) {
    return false;
  }
  const std::uint32_t PID = ThreadObject->ThreadInfo.PID;
  const std::uint32_t TID = ThreadObject->ThreadInfo.TID.load(std::memory_order_relaxed);
  if (PID == 0 || TID == 0) {
    return false;
  }

  char ExpectedPaths[3][96];
  const int PIDPathLength = std::snprintf(ExpectedPaths[0], sizeof(ExpectedPaths[0]), "/proc/%" PRIu32, PID);
  const int TIDPathLength = std::snprintf(ExpectedPaths[1], sizeof(ExpectedPaths[1]), "/proc/%" PRIu32, TID);
  const int ThreadPathLength = std::snprintf(ExpectedPaths[2], sizeof(ExpectedPaths[2]), "/proc/%" PRIu32 "/task/%" PRIu32, PID, TID);
  const int ExpectedLengths[] {PIDPathLength, TIDPathLength, ThreadPathLength};

  for (std::size_t Index = 0; Index < 3; ++Index) {
    const int ExpectedLength = ExpectedLengths[Index];
    if (ExpectedLength <= 0 || static_cast<std::size_t>(ExpectedLength) >= sizeof(ExpectedPaths[Index]) ||
        static_cast<ssize_t>(ExpectedLength) != LinkLength ||
        std::memcmp(ExpectedPaths[Index], LinkTarget, static_cast<std::size_t>(ExpectedLength)) != 0) {
      continue;
    }

    struct stat ExpectedStat {};
    if (::stat(ExpectedPaths[Index], &ExpectedStat) == 0 && SameDirectoryIdentity(PinnedStat, ExpectedStat)) {
      // Preserve the host kernel's procfs lookup and permission checks. If
      // this probe fails, let the ordinary open/openat path report its result.
      errno = 0;
      const int ProbeFD = ::openat(PinnedFD, "maps", static_cast<int>(Flags));
      if (ProbeFD < 0) {
        return false;
      }
      ScopedFileDescriptor Probe {ProbeFD};
      return true;
    }
  }
  return false;
}

int ReadMappingPath(const FEXCore::CPU::WasmGuestFileSource& FileSource, std::string& Output) {
  static_assert(PATH_MAX > 0);

  char LinkPath[64];
  const int LinkPathLength = std::snprintf(LinkPath, sizeof(LinkPath), "/proc/self/fd/%d", FileSource.GetFileDescriptor());
  if (LinkPathLength < 0 || static_cast<std::size_t>(LinkPathLength) >= sizeof(LinkPath)) {
    return EOVERFLOW;
  }

  // procfs d_path output is bounded by the kernel PATH_MAX buffer. Grow only
  // up to that bound; a full buffer at the limit indicates truncation.
  constexpr std::size_t InitialPathBufferSize = 256;
  constexpr std::size_t MaximumPathBufferSize = PATH_MAX;
  std::vector<char> Buffer(std::min(InitialPathBufferSize, MaximumPathBufferSize));
  for (;;) {
    errno = 0;
    const ssize_t Length = ::readlink(LinkPath, Buffer.data(), Buffer.size());
    if (Length < 0) {
      return errno != 0 ? errno : EIO;
    }
    if (Length == 0) {
      return EIO;
    }
    if (static_cast<std::size_t>(Length) < Buffer.size()) {
      Output.assign(Buffer.data(), static_cast<std::size_t>(Length));
      return 0;
    }
    if (Buffer.size() >= MaximumPathBufferSize) {
      return ENAMETOOLONG;
    }
    if (Buffer.size() > std::numeric_limits<std::size_t>::max() / 2) {
      return EOVERFLOW;
    }
    const std::size_t NextSize = std::min(Buffer.size() * 2, MaximumPathBufferSize);
    if (NextSize <= Buffer.size()) {
      return EOVERFLOW;
    }
    Buffer.resize(NextSize);
  }
}

void AppendEscapedMapsPath(std::string_view Path, std::string& Contents) {
  // Linux show_map_vma uses seq_path(..., "\n"), which octal-escapes only
  // newline bytes in the pathname.
  Contents.push_back(' ');
  for (const char Character : Path) {
    if (Character == '\n') {
      Contents.append("\\012");
    } else {
      Contents.push_back(Character);
    }
  }
}

std::uint64_t FormatMappings(const std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping>& Mappings,
                             FileManager& Manager, std::string& Contents) noexcept {
  try {
    for (const auto& Mapping : Mappings) {
      if (Mapping.Length > UINT64_MAX - Mapping.Base) {
        return ErrorResult(EIO);
      }
      const std::uint64_t End = Mapping.Base + Mapping.Length;
      const auto Device = Mapping.FileSource ? static_cast<dev_t>(Mapping.FileSource->GetDevice()) : dev_t {};
      const std::uint64_t Inode = Mapping.FileSource ? Mapping.FileSource->GetInode() : 0;
      const std::uint64_t FileOffset = Mapping.FileSource ? Mapping.FileOffset : 0;
      const unsigned DeviceMajor = static_cast<unsigned>(major(Device));
      const unsigned DeviceMinor = static_cast<unsigned>(minor(Device));
      char Permissions[5] {
        (Mapping.Protection & FEXCore::CPU::WasmGuestAddressSpace::Read) != 0 ? 'r' : '-',
        (Mapping.Protection & FEXCore::CPU::WasmGuestAddressSpace::Write) != 0 ? 'w' : '-',
        (Mapping.Protection & FEXCore::CPU::WasmGuestAddressSpace::Execute) != 0 ? 'x' : '-',
        Mapping.Shared ? 's' : 'p',
        '\0',
      };
      char Line[160];
      const int LineLength = std::snprintf(Line, sizeof(Line), "%08" PRIx64 "-%08" PRIx64 " %s %08" PRIx64 " %02x:%02x %" PRIu64,
                                           Mapping.Base, End, Permissions, FileOffset, DeviceMajor, DeviceMinor, Inode);
      if (LineLength < 0 || static_cast<std::size_t>(LineLength) >= sizeof(Line)) {
        return ErrorResult(EIO);
      }
      Contents.append(Line, static_cast<std::size_t>(LineLength));
      if (Mapping.FileSource) {
        std::string HostPath;
        const int PathError = ReadMappingPath(*Mapping.FileSource, HostPath);
        if (PathError != 0) {
          return ErrorResult(PathError);
        }

        fextl::string EmulatedPath {HostPath.data(), HostPath.size()};
        fextl::string GuestPath = Manager.GetHostPath(EmulatedPath, false);
        const std::string_view VisiblePath = GuestPath.empty()
                                               ? std::string_view {EmulatedPath.data(), EmulatedPath.size()}
                                               : std::string_view {GuestPath.data(), GuestPath.size()};
        AppendEscapedMapsPath(VisiblePath, Contents);
      }
      Contents.push_back('\n');
    }
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  } catch (const std::length_error&) {
    return ErrorResult(ENOMEM);
  }
  return 0;
}

std::uint64_t WriteAll(int FD, const char* Data, std::size_t Length) noexcept {
  std::size_t Written {};
  while (Written < Length) {
    errno = 0;
    const ssize_t Result = ::write(FD, Data + Written, Length - Written);
    if (Result < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int Error = errno;
      return ErrorResult(Error != 0 ? Error : EIO);
    }
    if (Result == 0) {
      return ErrorResult(EIO);
    }
    Written += static_cast<std::size_t>(Result);
  }
  return 0;
}

std::uint64_t CreateReadOnlySnapshot(const std::string& Contents, int Flags) noexcept {
  static_assert(sizeof(long) == sizeof(std::uint64_t));
  static_assert(sizeof(std::uintptr_t) == sizeof(std::uint64_t));

  errno = 0;
  const long WritableFD = FEXWasm::HostSyscall(SYS_memfd_create, static_cast<long>(reinterpret_cast<std::uintptr_t>("guest-proc-maps")),
                                              static_cast<long>(MFD_CLOEXEC));
  if (WritableFD < 0) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  ScopedFileDescriptor Writer {static_cast<int>(WritableFD)};

  const std::uint64_t WriteResult = WriteAll(Writer.Get(), Contents.data(), Contents.size());
  if (WriteResult != 0) {
    return WriteResult;
  }

  char ProcFDPath[64];
  const int PathLength = std::snprintf(ProcFDPath, sizeof(ProcFDPath), "/proc/self/fd/%d", Writer.Get());
  if (PathLength < 0 || static_cast<std::size_t>(PathLength) >= sizeof(ProcFDPath)) {
    return ErrorResult(EOVERFLOW);
  }

  int ReopenFlags = O_RDONLY;
#ifdef O_CLOEXEC
  ReopenFlags |= Flags & O_CLOEXEC;
#endif
#ifdef O_NONBLOCK
  ReopenFlags |= Flags & O_NONBLOCK;
#endif
#ifdef O_NOCTTY
  ReopenFlags |= Flags & O_NOCTTY;
#endif
  // O_NOFOLLOW applies to the guest maps path, which is a regular proc file.
  // The internal /proc/self/fd reopen necessarily traverses its fd symlink.
  errno = 0;
  const int ReadOnlyFD = ::open(ProcFDPath, ReopenFlags);
  if (ReadOnlyFD < 0) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }
  ScopedFileDescriptor Reader {ReadOnlyFD};
  return static_cast<std::uint64_t>(Reader.Release());
}
} // namespace

bool FEXWasmTryOpenGuestProcMaps(FEXCore::Core::CpuStateFrame* Frame, const char* OwnedHostPath, std::uint64_t Flags,
                                 std::uint64_t& Result) noexcept {
  if (!IsSupportedPath(Frame, OwnedHostPath) || !IsSupportedFlags(Flags)) {
    return false;
  }
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->WasmAddressSpace == nullptr) {
    Result = ErrorResult(EFAULT);
    return true;
  }
  if (FEX::HLE::_SyscallHandler == nullptr) {
    Result = ErrorResult(EIO);
    return true;
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  {
    auto Lock = FEXCore::GuardSignalDeferringSectionWithFallback(FEX::HLE::_SyscallHandler->VMATracking.Mutex, Frame->Thread);
    const int CaptureResult = Frame->WasmAddressSpace->CaptureMappings(Mappings);
    if (CaptureResult != 0) {
      const int Error = CaptureResult == std::numeric_limits<int>::min() ? EIO : -CaptureResult;
      Result = ErrorResult(Error > 0 ? Error : EIO);
      return true;
    }
  }

  std::string Contents;
  Result = FormatMappings(Mappings, FEX::HLE::_SyscallHandler->FM, Contents);
  if (Result != 0) {
    return true;
  }
  Result = CreateReadOnlySnapshot(Contents, Flags);
  return true;
}

bool FEXWasmTryOpenGuestProcMapsAt(FEXCore::Core::CpuStateFrame* Frame, std::int32_t DirFD, const char* OwnedHostPath,
                                   std::uint64_t Flags, std::uint64_t& Result) noexcept {
  if (!IsSupportedFlags(Flags)) {
    return false;
  }
  if (FEXWasmTryOpenGuestProcMaps(Frame, OwnedHostPath, Flags, Result)) {
    return true;
  }
  if (OwnedHostPath == nullptr || std::strcmp(OwnedHostPath, "maps") != 0 ||
      !IsCurrentProcDirectoryFD(Frame, DirFD, Flags)) {
    return false;
  }

  // Directory identity and the host procfs open were verified above. Reuse
  // the common snapshot builder without constructing a path from untrusted
  // dirfd text.
  return FEXWasmTryOpenGuestProcMaps(Frame, "/proc/self/maps", Flags, Result);
}

bool TryResolveGuestRIPMapping(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRIP,
                               char* OutName, std::size_t OutNameSize,
                               std::uint64_t* OutOffset,
                               std::uint64_t* OutMapBase,
                               std::uint64_t* OutFileOffset) noexcept {
  if (OutName == nullptr || OutNameSize == 0) {
    return false;
  }
  OutName[0] = '\0';
  if (OutOffset != nullptr) {
    *OutOffset = 0;
  }
  if (OutMapBase != nullptr) {
    *OutMapBase = 0;
  }
  if (OutFileOffset != nullptr) {
    *OutFileOffset = 0;
  }

  auto WriteName = [&](const char* Text) noexcept {
    std::snprintf(OutName, OutNameSize, "%s", Text ? Text : "[unknown]");
  };

  if (Frame == nullptr || Frame->Thread == nullptr || Frame->WasmAddressSpace == nullptr ||
      FEX::HLE::_SyscallHandler == nullptr) {
    WriteName("[unknown]");
    return false;
  }

  auto& VMATracking = FEX::HLE::_SyscallHandler->VMATracking;
  if (!VMATracking.Mutex.try_lock()) {
    WriteName("[busy]");
    return false;
  }

  std::vector<FEXCore::CPU::WasmGuestAddressSpace::Mapping> Mappings;
  int CaptureResult = -1;
  try {
    CaptureResult = Frame->WasmAddressSpace->CaptureMappings(Mappings);
  } catch (...) {
    VMATracking.Mutex.unlock();
    WriteName("[error]");
    return false;
  }
  VMATracking.Mutex.unlock();

  if (CaptureResult != 0) {
    WriteName("[unknown]");
    return false;
  }

  for (const auto& Mapping : Mappings) {
    if (GuestRIP >= Mapping.Base && GuestRIP - Mapping.Base < Mapping.Length) {
      if (OutOffset != nullptr) {
        *OutOffset = GuestRIP - Mapping.Base;
      }
      if (OutMapBase != nullptr) {
        *OutMapBase = Mapping.Base;
      }
      if (OutFileOffset != nullptr) {
        *OutFileOffset = Mapping.FileSource ? Mapping.FileOffset : 0;
      }
      if (!Mapping.FileSource) {
        std::snprintf(OutName, OutNameSize, "[anon:0x%" PRIx64 "]", Mapping.Base);
        return true;
      }
      try {
        std::string HostPath;
        if (ReadMappingPath(*Mapping.FileSource, HostPath) != 0) {
          WriteName("[file]");
          return true;
        }
        fextl::string EmulatedPath {HostPath.data(), HostPath.size()};
        fextl::string GuestPath = FEX::HLE::_SyscallHandler->FM.GetHostPath(EmulatedPath, false);
        std::string_view Visible = GuestPath.empty()
                                     ? std::string_view {EmulatedPath.data(), EmulatedPath.size()}
                                     : std::string_view {GuestPath.data(), GuestPath.size()};
        if (Visible.size() >= OutNameSize) {
          const auto Slash = Visible.rfind('/');
          if (Slash != std::string_view::npos && Slash + 1 < Visible.size()) {
            Visible = Visible.substr(Slash + 1);
          }
        }
        std::snprintf(OutName, OutNameSize, "%.*s",
                      static_cast<int>(std::min<std::size_t>(Visible.size(), OutNameSize - 1)),
                      Visible.data());
        return true;
      } catch (...) {
        WriteName("[file]");
        return true;
      }
    }
  }

  if (OutOffset != nullptr) {
    *OutOffset = GuestRIP;
  }
  WriteName("[unmapped]");
  return false;
}
} // namespace FEX::HLE
