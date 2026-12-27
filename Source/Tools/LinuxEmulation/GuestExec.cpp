// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestExec.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>

#if defined(ARCHITECTURE_wasm64)
#include "CodeLoader.h"
#include "Tools/LinuxEmulation/GuestExecFilename.h"
#include "Tools/LinuxEmulation/GuestInProcessExec.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/GuestFork.h"
#include "Linux/Utils/ELFContainer.h"
#include <FEXCore/Core/Context.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/xattr.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>
#include <limits.h>

namespace {
constexpr std::uint64_t GuestPageSize = 4096;
constexpr std::uint64_t GuestPageMask = GuestPageSize - 1;
constexpr std::uint64_t X86MaxArgStringBytes = GuestPageSize * 32; // MAX_ARG_STRLEN for the x86-64 guest ABI, including NUL.
constexpr std::uint64_t LinuxMaxArgStrings = 0x7FFFFFFF;           // linux/binfmts.h MAX_ARG_STRINGS.

// Mirrored from arch/wasm/kernel/binfmt_wasm.c. Its process_size is limited to
// 256 KiB and includes this header, 50 wasm64 auxv words, AT_RANDOM, the
// argument strings, and argc+envc+2 pointers. Wasm pages are 64 KiB; the 4 KiB
// boundary below is only for x86 guest string-copy chunks.
constexpr std::uint64_t WasmArgBlobLimit = 256 * 1024;
constexpr std::uint64_t WasmAuxvBytes = 50 * sizeof(std::uint64_t);
constexpr std::uint64_t WasmAtRandomBytes = 16;

struct WasmProcessArgsHeader {
  std::int32_t Length;
  std::int32_t EnvironmentCount;
  std::int32_t ArgumentCount;
  char** Arguments;
  char** Environment;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t), "execve guest adapter requires wasm64 host pointers");
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(WasmProcessArgsHeader) == 32, "binfmt_wasm wasm64 process_args header changed");
static_assert(PATH_MAX == 4096, "x86-64 pathname limit must be 4096 bytes");
static_assert(WasmArgBlobLimit > sizeof(WasmProcessArgsHeader) + WasmAuxvBytes + WasmAtRandomBytes);

constexpr std::uint64_t WasmArgPayloadLimit = WasmArgBlobLimit - sizeof(WasmProcessArgsHeader) - WasmAuxvBytes - WasmAtRandomBytes;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t HostErrorResult(int Error = errno) noexcept {
  return ErrorResult(Error != 0 ? Error : EIO);
}

int AppendGuestCString(std::uint64_t GuestString, std::uint64_t MaxStringBytes, std::uint64_t MaxAggregateBytes, std::uint32_t GuestPointerSize,
                       int TooLongError, std::vector<char>& Storage, std::size_t& StringOffset, std::uint64_t& CopiedBytes) {
  if (GuestString == 0) {
    return EFAULT;
  }

  const std::uint64_t MaxGuestAddress =
    GuestPointerSize == sizeof(std::uint32_t) ? std::numeric_limits<std::uint32_t>::max() : std::numeric_limits<std::uint64_t>::max();
  if (GuestString > MaxGuestAddress) {
    return EFAULT;
  }

  StringOffset = Storage.size();
  CopiedBytes = 0;
  std::array<char, GuestPageSize> Buffer;
  while (CopiedBytes < MaxStringBytes) {
    if (CopiedBytes == MaxAggregateBytes) {
      return E2BIG;
    }
    if (CopiedBytes > MaxGuestAddress - GuestString) {
      return EFAULT;
    }

    const std::uint64_t CurrentAddress = GuestString + CopiedBytes;
    const std::uint64_t PageRemaining = GuestPageSize - (CurrentAddress & GuestPageMask);
    const std::uint64_t StringRemaining = MaxStringBytes - CopiedBytes;
    const std::uint64_t AggregateRemaining = MaxAggregateBytes - CopiedBytes;
    const std::uint64_t ChunkBytes = std::min({PageRemaining, StringRemaining, AggregateRemaining});
    if (ChunkBytes == 0 || ChunkBytes - 1 > MaxGuestAddress - CurrentAddress) {
      return EFAULT;
    }

    const int CopyError = Wasm64CopyFromUser(Buffer.data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(CurrentAddress)),
                                              static_cast<std::size_t>(ChunkBytes));
    if (CopyError != 0) {
      return CopyError;
    }

    const auto* Null = static_cast<const char*>(std::memchr(Buffer.data(), '\0', static_cast<std::size_t>(ChunkBytes)));
    if (Null != nullptr) {
      const std::uint64_t BytesBeforeNull = static_cast<std::uint64_t>(Null - Buffer.data());
      Storage.insert(Storage.end(), Buffer.begin(), Buffer.begin() + static_cast<std::ptrdiff_t>(BytesBeforeNull));
      Storage.push_back('\0');
      CopiedBytes += BytesBeforeNull + 1;
      return 0;
    }

    Storage.insert(Storage.end(), Buffer.begin(), Buffer.begin() + static_cast<std::ptrdiff_t>(ChunkBytes));
    CopiedBytes += ChunkBytes;
  }

  return TooLongError;
}

int CaptureGuestVector(std::uint64_t GuestVector, std::vector<char>& StringStorage, std::vector<std::size_t>& StringOffsets,
                       std::uint32_t GuestPointerSize, std::uint64_t ArgMax, std::uint64_t WasmPayloadMax, std::uint64_t PathBytes,
                       std::uint64_t& GuestPointerBytes, std::uint64_t& WasmPointerBytes, std::uint64_t& ArgumentStringBytes,
                       std::uint64_t& StringCount) {
  if (GuestVector == 0) {
    return 0;
  }

  if (GuestPointerSize != sizeof(std::uint32_t) && GuestPointerSize != sizeof(std::uint64_t)) {
    return EINVAL;
  }
  const std::uint64_t MaxGuestAddress =
    GuestPointerSize == sizeof(std::uint32_t) ? std::numeric_limits<std::uint32_t>::max() : std::numeric_limits<std::uint64_t>::max();
  if (GuestVector > MaxGuestAddress) {
    return EFAULT;
  }

  for (std::uint64_t Index = 0;; ++Index) {
    if (Index > (MaxGuestAddress - GuestVector) / GuestPointerSize) {
      return EFAULT;
    }
    const std::uint64_t PointerAddress = GuestVector + Index * GuestPointerSize;
    if (GuestPointerSize - 1 > MaxGuestAddress - PointerAddress) {
      return EFAULT;
    }
    std::uint64_t GuestString {};
    int PointerCopyError {};
    if (GuestPointerSize == sizeof(std::uint32_t)) {
      std::uint32_t GuestString32 {};
      PointerCopyError =
        Wasm64CopyFromUser(&GuestString32, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(PointerAddress)), sizeof(GuestString32));
      GuestString = GuestString32;
    } else {
      PointerCopyError =
        Wasm64CopyFromUser(&GuestString, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(PointerAddress)), sizeof(GuestString));
    }
    if (PointerCopyError != 0) {
      return PointerCopyError;
    }
    if (GuestString == 0) {
      return 0;
    }

    if (StringCount >= LinuxMaxArgStrings || GuestPointerBytes > ArgMax || GuestPointerSize > ArgMax - GuestPointerBytes ||
        WasmPointerBytes > WasmPayloadMax || sizeof(std::uint64_t) > WasmPayloadMax - WasmPointerBytes) {
      return E2BIG;
    }
    GuestPointerBytes += GuestPointerSize;
    WasmPointerBytes += sizeof(std::uint64_t);
    if (GuestPointerBytes > ArgMax || PathBytes > ArgMax - GuestPointerBytes ||
        ArgumentStringBytes > ArgMax - GuestPointerBytes - PathBytes || WasmPointerBytes > WasmPayloadMax ||
        PathBytes > WasmPayloadMax - WasmPointerBytes || ArgumentStringBytes > WasmPayloadMax - PathBytes - WasmPointerBytes) {
      return E2BIG;
    }

    const std::uint64_t RemainingArgBytes = ArgMax - PathBytes - GuestPointerBytes - ArgumentStringBytes;
    const std::uint64_t RemainingWasmBytes = WasmPayloadMax - PathBytes - WasmPointerBytes - ArgumentStringBytes;
    const std::uint64_t RemainingBytes = std::min(RemainingArgBytes, RemainingWasmBytes);
    std::size_t StringOffset {};
    std::uint64_t StringBytes {};
    const int StringCopyError =
      AppendGuestCString(GuestString, X86MaxArgStringBytes, RemainingBytes, GuestPointerSize, E2BIG, StringStorage, StringOffset, StringBytes);
    if (StringCopyError != 0) {
      return StringCopyError;
    }
    StringOffsets.push_back(StringOffset);
    ArgumentStringBytes += StringBytes;
    ++StringCount;
  }
}

int BuildHostPointerVector(const std::vector<std::size_t>& StringOffsets, const std::vector<char>& StringStorage,
                           bool GuestVectorWasPresent, std::vector<char*>& HostVector, char* const*& HostPointer) {
  if (!GuestVectorWasPresent) {
    HostPointer = nullptr;
    return 0;
  }

  HostVector.reserve(StringOffsets.size() + 1);
  for (std::size_t Offset : StringOffsets) {
    if (Offset >= StringStorage.size()) {
      return EFAULT;
    }
    HostVector.push_back(const_cast<char*>(StringStorage.data() + Offset));
  }
  HostVector.push_back(nullptr);
  HostPointer = HostVector.data();
  return 0;
}

int GetHostArgMax(std::uint64_t& ArgMax) noexcept {
  errno = 0;
  static const long CachedArgMax = []() noexcept -> long {
    const long Value = ::sysconf(_SC_ARG_MAX);
    return Value > 0 ? Value : 0;
  }();
  const long Result = CachedArgMax > 0 ? CachedArgMax : ::sysconf(_SC_ARG_MAX);
  if (Result < 0) {
    if (errno != 0) {
      return errno;
    }
    // POSIX uses -1 with errno unchanged to indicate no finite limit. The
    // stricter binfmt_wasm payload bound still caps this adapter's snapshot.
    ArgMax = std::numeric_limits<std::uint64_t>::max();
    return 0;
  }
  ArgMax = static_cast<std::uint64_t>(Result);
  return ArgMax == 0 ? E2BIG : 0;
}

#if defined(ARCHITECTURE_wasm64)
struct ScopedExecFD {
  int FD;

  ~ScopedExecFD() { Close(); }

  void Close() noexcept {
    if (FD >= 0) {
      close(FD);
      FD = -1;
    }
  }
};

std::optional<std::uint64_t> TryExecPinnedELF(FEXCore::Core::CpuStateFrame* Frame, int OriginalFD, int Flags,
                                            char* const* Argv, char* const* Envp, const char* NamedGuestPath = nullptr) {
  using namespace FEX::HLE;
  if (OriginalFD < 0 || !(Flags & AT_EMPTY_PATH) || (Flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW))) {
    return std::nullopt;
  }
  bool AllowReadOnlyFD = false;
#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
  AllowReadOnlyFD = !NamedGuestPath && IsWasmBorrowedForkFrame(Frame);
#endif
  const auto CanPin = [AllowReadOnlyFD](int OpenFlags) {
    return (OpenFlags & O_PATH) || (AllowReadOnlyFD && (OpenFlags & O_ACCMODE) == O_RDONLY);
  };
  const int OriginalFlags = fcntl(OriginalFD, F_GETFL);
  if (OriginalFlags < 0 || !CanPin(OriginalFlags)) {
    return std::nullopt;
  }
  errno = 0;
  ScopedExecFD Path {fcntl(OriginalFD, F_DUPFD_CLOEXEC, 3)};
  if (Path.FD < 0) {
    return HostErrorResult();
  }
  errno = 0;
  const int PinnedFlags = fcntl(Path.FD, F_GETFL);
  if (PinnedFlags < 0) {
    return HostErrorResult();
  }
  if (!CanPin(PinnedFlags)) {
    return std::nullopt;
  }

  struct stat Held {};
  errno = 0;
  if (fstat(Path.FD, &Held) == -1) {
    return HostErrorResult();
  }
  if (!S_ISREG(Held.st_mode)) {
    if (NamedGuestPath) {
      return ErrorResult(S_ISLNK(Held.st_mode) ? ELOOP : EACCES);
    }
    return std::nullopt;
  }
  // Check execution against the pinned mount and effective credentials.
  // Apply the result after identifying a guest ELF, leaving other formats to
  // their existing route.
  errno = 0;
  const long Access = Wafex::HostSyscall(SYS_faccessat2, Path.FD, reinterpret_cast<long>(""), X_OK, AT_EMPTY_PATH | AT_EACCESS);
  const int AccessError = Access < 0 ? (errno != 0 ? errno : EIO) : 0;
  // Reopen the pinned inode with its own file offset. A borrowed child's
  // inherited read-only descriptor can share its offset with the parent.
  errno = 0;
  ScopedExecFD Readable {ReopenWasmExecutablePathFD(Path.FD)};
  if (Readable.FD < 0) {
    const int ReopenError = errno;
    if (ReopenError == EACCES || ReopenError == EPERM) {
      return std::nullopt;
    }
    return HostErrorResult(ReopenError);
  }
  struct stat Reopened {};
  errno = 0;
  if (fstat(Readable.FD, &Reopened) == -1) {
    return HostErrorResult();
  }
  if (!S_ISREG(Reopened.st_mode) || Reopened.st_dev != Held.st_dev || Reopened.st_ino != Held.st_ino) {
    return ErrorResult(EAGAIN);
  }
  Path.Close();

  const auto Type = ELFLoader::ELFContainer::GetELFType(Readable.FD);
  if (!ELFLoader::ELFContainer::IsSupportedELFType(Type)) {
    return std::nullopt;
  }
  if (AccessError != 0) {
    return ErrorResult(AccessError);
  }
  // Executing FEX itself cannot apply the target file's credential changes.
  if ((Held.st_mode | Reopened.st_mode) & (S_ISUID | S_ISGID)) {
    return ErrorResult(EOPNOTSUPP);
  }
  errno = 0;
  if (fgetxattr(Readable.FD, "security.capability", nullptr, 0) >= 0) {
    return ErrorResult(EOPNOTSUPP);
  }
  if (errno != ENODATA && errno != EOPNOTSUPP) {
    return ErrorResult(errno != 0 ? errno : EIO);
  }

  std::string GuestName;
  if (const int Error = BuildWasmGuestExecFilename(NamedGuestPath ? AT_FDCWD : OriginalFD, NamedGuestPath ? NamedGuestPath : "", GuestName);
      Error != 0) {
    return ErrorResult(Error);
  }
  auto* Handler = _SyscallHandler;
  if (Handler == nullptr || Handler->GetCodeLoader() == nullptr) {
    return ErrorResult(EIO);
  }
  char ReadablePath[64];
  std::snprintf(ReadablePath, sizeof(ReadablePath), "/proc/self/fd/%d", Readable.FD);
  std::array<char, PATH_MAX> ProcLink;
  errno = 0;
  const ssize_t LinkSize = readlink(ReadablePath, ProcLink.data(), ProcLink.size());
  if (LinkSize < 0) {
    return HostErrorResult();
  }
  if (static_cast<std::size_t>(LinkSize) == ProcLink.size()) {
    return ErrorResult(ENAMETOOLONG);
  }
  fextl::string ProcessPath {ProcLink.data(), static_cast<std::size_t>(LinkSize)};
  if (!NamedGuestPath && ProcessPath.starts_with("/memfd:") && ProcessPath.ends_with(" (deleted)")) {
    // Keep the existing anonymous file path outside this named-file handoff.
    return std::nullopt;
  }
  if (auto GuestPath = Handler->FM.GetHostPath(ProcessPath, false); !GuestPath.empty()) {
    ProcessPath = std::move(GuestPath);
  }

  {
    static const bool InProcessExecDisabled = []() noexcept {
      const char* Val = std::getenv("WAFEX_DISABLE_INPROCESS_EXEC");
      return Val && Val[0] != '\0' && std::strcmp(Val, "0") != 0 && std::strcmp(Val, "false") != 0;
    }();
    const bool Borrowed =
#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
      IsWasmBorrowedForkFrame(Frame);
#else
      false;
#endif
    auto* ThreadObject = ThreadManager::GetStateObjectFromCPUState(Frame);
    const bool TargetIs64Bit = ELFLoader::ELFContainer::Is64BitELFType(Type);
    if (!InProcessExecDisabled && !Borrowed && Frame->WasmSyscallDepth == 1 && Frame->WasmSignalHandlerDepth == 0 &&
        ThreadObject != nullptr && !ThreadObject->ExecutionThread && Handler->TM.IsOnlyWasmThread(ThreadObject) &&
        TargetIs64Bit == Handler->Is64BitMode() && !Handler->SeccompEmulator.HasFilter(Frame)) {
      const WasmInProcessExecRequest Request {
        .ExecFD = Readable.FD,
        .ProcessPath = ProcessPath,
        .GuestName = GuestName,
        .Argv = Argv,
        .Envp = Envp,
        .TargetIs64Bit = TargetIs64Bit,
      };
      if (const auto Result = TryWasmInProcessExec(Frame, Request)) {
        return *Result;
      }
    }
  }

  std::array<std::string, 2> NameEnvironment;
  if (const int Error = BuildWasmFDExecFilenameEnvironment(GuestName, ProcessPath, NameEnvironment); Error != 0) {
    return ErrorResult(Error);
  }
  auto Arguments = Handler->GetCodeLoader()->GetExecveArguments();
  // The FD loader drops this placeholder before initializing guest argv.
  Arguments.emplace_back("");
  if (Argv && *Argv) {
    for (auto Entry = Argv; *Entry; ++Entry) {
      Arguments.emplace_back(*Entry);
    }
  } else {
    Arguments.emplace_back("");
  }
  Arguments.emplace_back(nullptr);

#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
  if (!IsWasmBorrowedForkFrame(Frame)) {
    Frame->Thread->CTX->FlushAndCloseCodeMap();
  }
#else
  Frame->Thread->CTX->FlushAndCloseCodeMap();
#endif
  const auto Serialized = Handler->SeccompEmulator.SerializeFilters(Frame);
  ScopedExecFD Seccomp {Serialized.value_or(-1)};
  if (Serialized && Seccomp.FD < 0) {
    return ErrorResult(EIO);
  }
  errno = 0;
  ScopedExecFD Inherited {fcntl(Readable.FD, F_DUPFD, 3)};
  if (Inherited.FD < 0) {
    return HostErrorResult();
  }
  Readable.Close();

  const auto FDEnvironment = "FEX_EXECVEFD=" + std::to_string(Inherited.FD);
  std::string SeccompEnvironment;
  std::vector<const char*> Environment;
  if (Envp) {
    for (auto Entry = Envp; *Entry; ++Entry) {
      const std::string_view Value {*Entry};
      if (!Value.starts_with("FEX_EXECVEFD=") && !Value.starts_with("FEX_SECCOMPFD=") && !IsWasmGuestExecFilenameEnvironment(Value)) {
        Environment.emplace_back(*Entry);
      }
    }
  }
  for (const auto& Entry : NameEnvironment) {
    Environment.emplace_back(Entry.c_str());
  }
  Environment.emplace_back(FDEnvironment.c_str());
  if (Seccomp.FD >= 0) {
    SeccompEnvironment = "FEX_SECCOMPFD=" + std::to_string(Seccomp.FD);
    Environment.emplace_back(SeccompEnvironment.c_str());
  }
  Environment.emplace_back(nullptr);

#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
  if (IsWasmBorrowedForkFrame(Frame)) {
    if (Seccomp.FD >= 0) {
      return ErrorResult(EOPNOTSUPP);
    }
    const auto Queued = TryQueueWasmBorrowedExec(Frame, AT_FDCWD, "/proc/self/exe",
      const_cast<char* const*>(Arguments.data()), const_cast<char* const*>(Environment.data()), 0, Inherited.FD);
    if (Queued && *Queued == 0) {
      Inherited.FD = -1;
    }
    return Queued.value_or(ErrorResult(EIO));
  }
#endif
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_execveat, AT_FDCWD, reinterpret_cast<long>("/proc/self/exe"),
                                            reinterpret_cast<long>(Arguments.data()), reinterpret_cast<long>(Environment.data()), 0);
  return Result < 0 ? HostErrorResult() : static_cast<std::uint64_t>(Result);
}

bool IsGuestProcSelfExePath(const char* Path) noexcept {
  if (!Path) {
    return false;
  }
  if (std::strcmp(Path, "/proc/self/exe") == 0 || std::strcmp(Path, "/proc/thread-self/exe") == 0) {
    return true;
  }
  char PidSelfPath[64];
  std::snprintf(PidSelfPath, sizeof(PidSelfPath), "/proc/%d/exe", getpid());
  return std::strcmp(Path, PidSelfPath) == 0;
}

std::optional<std::uint64_t> TryExecNativeWasmBinary(FEXCore::Core::CpuStateFrame* Frame, int DirFD,
                                                     const char* HostPath, int Flags, char* const* Argv,
                                                     char* const* Envp) {
  using namespace FEX::HLE;
  if (!HostPath || (Flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) != 0) {
    return std::nullopt;
  }
  if (IsGuestProcSelfExePath(HostPath)) {
    return std::nullopt;
  }
  ScopedExecFD File {-1};
  if (HostPath[0] != '\0') {
    const int OpenFlags = O_RDONLY | O_CLOEXEC | ((Flags & AT_SYMLINK_NOFOLLOW) ? O_NOFOLLOW : 0);
    File.FD = openat(DirFD, HostPath, OpenFlags);
  } else if ((Flags & AT_EMPTY_PATH) != 0) {
    File.FD = ReopenWasmExecutablePathFD(DirFD);
  }
  if (File.FD < 0) {
    return std::nullopt;
  }
  struct stat Stat {};
  if (fstat(File.FD, &Stat) != 0 || !S_ISREG(Stat.st_mode)) {
    return std::nullopt;
  }
  std::array<std::uint8_t, 8> Magic {};
  const ssize_t ReadBytes = pread(File.FD, Magic.data(), Magic.size(), 0);
  File.Close();
  static constexpr std::array<std::uint8_t, 8> WasmMagic {0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00};
  if (ReadBytes != static_cast<ssize_t>(Magic.size()) || Magic != WasmMagic) {
    return std::nullopt;
  }
#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
  if (IsWasmBorrowedForkFrame(Frame)) {
    if (DirFD == AT_FDCWD && Flags == 0 && HostPath[0] != '\0') {
      return TryQueueWasmBorrowedExec(Frame, AT_FDCWD, HostPath, Argv, Envp, 0, -1).value_or(ErrorResult(EIO));
    }
    return ErrorResult(EOPNOTSUPP);
  }
#endif
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_execveat, DirFD, reinterpret_cast<long>(HostPath),
                                            reinterpret_cast<long>(Argv), reinterpret_cast<long>(Envp), Flags);
  return Result < 0 ? HostErrorResult() : static_cast<std::uint64_t>(Result);
}
#endif
} // namespace

#if defined(ARCHITECTURE_wasm64)
std::uint64_t WafexExecNamedELF(FEXCore::Core::CpuStateFrame* Frame, const char* ResolvedPath,
                                 const char* GuestPath, char* const* Argv, char* const* Envp, int Flags) {
  if (Flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) {
    return ErrorResult(EINVAL);
  }
  const int OpenFlags = O_PATH | O_CLOEXEC | ((Flags & AT_SYMLINK_NOFOLLOW) ? O_NOFOLLOW : 0);
  errno = 0;
  const ScopedExecFD Path {open(ResolvedPath, OpenFlags)};
  if (Path.FD < 0) {
    return HostErrorResult();
  }
  // The same opened file supplies the permission check and the new image.
  return TryExecPinnedELF(Frame, Path.FD, Flags | AT_EMPTY_PATH, Argv, Envp, GuestPath).value_or(ErrorResult(ENOEXEC));
}
#endif

static std::uint64_t GuestExecveImpl(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath, std::uint64_t GuestArgv,
                                     std::uint64_t GuestEnvp, std::int32_t DirFD, std::int32_t Flags, std::uint32_t GuestPointerSize) {
  if (Frame == nullptr || GuestPath == 0) {
    return ErrorResult(EFAULT);
  }
  if (GuestPointerSize != sizeof(std::uint32_t) && GuestPointerSize != sizeof(std::uint64_t)) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  try {
    std::vector<char> StringStorage;
    StringStorage.reserve(1024);
    std::size_t PathOffset {};
    std::uint64_t PathBytes {};
    const std::uint64_t InitialGuestPointerBytes = 2 * GuestPointerSize;
    const std::uint64_t InitialWasmPointerBytes = 2 * sizeof(std::uint64_t);
    if (InitialWasmPointerBytes > WasmArgPayloadLimit) {
      return ErrorResult(E2BIG);
    }
    const int PathError = AppendGuestCString(GuestPath, PATH_MAX, WasmArgPayloadLimit - InitialWasmPointerBytes, GuestPointerSize,
                                             ENAMETOOLONG, StringStorage, PathOffset, PathBytes);
    if (PathError != 0) {
      return ErrorResult(PathError);
    }

    std::uint64_t ArgMax {};
    const int ArgMaxError = GetHostArgMax(ArgMax);
    if (ArgMaxError != 0) {
      return ErrorResult(ArgMaxError);
    }
    if (PathBytes > ArgMax || InitialGuestPointerBytes > ArgMax - PathBytes || PathBytes > WasmArgPayloadLimit ||
        InitialWasmPointerBytes > WasmArgPayloadLimit - PathBytes) {
      return ErrorResult(E2BIG);
    }

    std::uint64_t GuestPointerBytes = InitialGuestPointerBytes;
    std::uint64_t WasmPointerBytes = InitialWasmPointerBytes;
    std::uint64_t ArgumentStringBytes {};
    std::uint64_t StringCount {};
    std::vector<std::size_t> ArgumentOffsets;
    std::vector<std::size_t> EnvironmentOffsets;
    ArgumentOffsets.reserve(16);
    EnvironmentOffsets.reserve(32);
    int CaptureError = CaptureGuestVector(GuestArgv, StringStorage, ArgumentOffsets, GuestPointerSize, ArgMax, WasmArgPayloadLimit,
                                          PathBytes, GuestPointerBytes, WasmPointerBytes, ArgumentStringBytes, StringCount);
    if (CaptureError != 0) {
      return ErrorResult(CaptureError);
    }

    // Linux adds argv[0]="" when execve receives an empty argv vector.
    // Reserve that string and pointer slot for the bounded Wasm process blob,
    // while preserving the caller's original null/non-null argv to the handler.
    if (ArgumentOffsets.empty()) {
      const auto CanReserveEmptyArgument = [&](std::uint64_t Limit, std::uint64_t CurrentPointerBytes, std::uint64_t AddedPointerBytes) {
        if (CurrentPointerBytes > Limit || AddedPointerBytes > Limit - CurrentPointerBytes) {
          return false;
        }
        const std::uint64_t AfterPointer = Limit - CurrentPointerBytes - AddedPointerBytes;
        if (PathBytes > AfterPointer) {
          return false;
        }
        const std::uint64_t StringSpace = AfterPointer - PathBytes;
        return ArgumentStringBytes < StringSpace;
      };
      if (!CanReserveEmptyArgument(ArgMax, GuestPointerBytes, GuestPointerSize) ||
          !CanReserveEmptyArgument(WasmArgPayloadLimit, WasmPointerBytes, sizeof(std::uint64_t))) {
        return ErrorResult(E2BIG);
      }
      GuestPointerBytes += GuestPointerSize;
      WasmPointerBytes += sizeof(std::uint64_t);
      ArgumentStringBytes += 1;
      ++StringCount;
    }

    CaptureError = CaptureGuestVector(GuestEnvp, StringStorage, EnvironmentOffsets, GuestPointerSize, ArgMax, WasmArgPayloadLimit,
                                      PathBytes, GuestPointerBytes, WasmPointerBytes, ArgumentStringBytes, StringCount);
    if (CaptureError != 0) {
      return ErrorResult(CaptureError);
    }

    std::vector<char*> HostArgv;
    std::vector<char*> HostEnvp;
    char* const* HostArgvPointer {};
    char* const* HostEnvpPointer {};
    const int ArgvBuildError = BuildHostPointerVector(ArgumentOffsets, StringStorage, GuestArgv != 0, HostArgv, HostArgvPointer);
    if (ArgvBuildError != 0) {
      return ErrorResult(ArgvBuildError);
    }
    const int EnvpBuildError = BuildHostPointerVector(EnvironmentOffsets, StringStorage, GuestEnvp != 0, HostEnvp, HostEnvpPointer);
    if (EnvpBuildError != 0) {
      return ErrorResult(EnvpBuildError);
    }

    auto* HostPath = StringStorage.data() + PathOffset;
#if defined(ARCHITECTURE_wasm64)
#if defined(WAFEX_SHARED_GUEST_VFORK) && WAFEX_SHARED_GUEST_VFORK
    if (FEX::HLE::IsWasmBorrowedForkFrame(Frame) && (DirFD != AT_FDCWD || Flags != 0)) {
      // Borrowed execution can hand off a verified guest ELF descriptor.
      // Keep other execveat forms outside the generic host exec fallback.
      if (HostPath[0] != '\0' || Flags != AT_EMPTY_PATH) {
        return ErrorResult(EOPNOTSUPP);
      }
      return TryExecPinnedELF(Frame, DirFD, Flags, HostArgvPointer, HostEnvpPointer).value_or(ErrorResult(EOPNOTSUPP));
    }
#endif
    if (HostPath[0] == '\0') {
      if (const auto Result = TryExecPinnedELF(Frame, DirFD, Flags, HostArgvPointer, HostEnvpPointer)) {
        return *Result;
      }
    }
#endif
    if (GuestArgv == 0 && (Flags & AT_EMPTY_PATH) != 0 && HostPath[0] == '\0') {
      // Linux supplies an empty argv[0] when execveat is given a null argv.
      // Keep a real one-element host vector so the FD re-exec path can carry
      // the empty argument through its filename placeholder.
      HostArgv.push_back(nullptr);
      HostArgvPointer = HostArgv.data();
    }

#if defined(ARCHITECTURE_wasm64)
    if (const auto Result = TryExecNativeWasmBinary(Frame, DirFD, HostPath, Flags, HostArgvPointer, HostEnvpPointer)) {
      return *Result;
    }
#endif
    const FEX::HLE::ExecveAtArgs AtArgs {.dirfd = DirFD, .flags = Flags};
    return FEX::HLE::ExecveHandler(Frame, HostPath, HostArgvPointer, HostEnvpPointer, AtArgs);
  } catch (const std::bad_alloc&) {
    return ErrorResult(ENOMEM);
  } catch (const std::length_error&) {
    return ErrorResult(E2BIG);
  }
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestExecve64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath,
                                                                     std::uint64_t GuestArgv, std::uint64_t GuestEnvp, std::int32_t DirFD,
                                                                     std::int32_t Flags) {
  return GuestExecveImpl(Frame, GuestPath, GuestArgv, GuestEnvp, DirFD, Flags, sizeof(std::uint64_t));
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestExecve32(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestPath,
                                                                     std::uint64_t GuestArgv, std::uint64_t GuestEnvp, std::int32_t DirFD,
                                                                     std::int32_t Flags) {
  return GuestExecveImpl(Frame, GuestPath, GuestArgv, GuestEnvp, DirFD, Flags, sizeof(std::uint32_t));
}
