// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestExecFilename.h"
#include "Interface/Core/Runtime/HostSyscall.h"

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <fcntl.h>
#include <linux/limits.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace FEX::HLE {
namespace {
// An exec pathname ending in a slash cannot have named an executable file.
constexpr std::string_view FDExecFrameMarker = "/__wafex_fd_exec_v1__/";
std::string ProcExePath;

bool ValidFDExecName(std::string_view Name) noexcept {
  return !Name.empty() && Name.size() < PATH_MAX && !Name.ends_with('/') && Name.find('\0') == std::string_view::npos;
}
} // namespace

bool IsWasmGuestExecFilenameEnvironment(std::string_view Entry) noexcept {
  const auto Separator = Entry.find('=');
  return Separator != std::string_view::npos && Entry.substr(0, Separator) == WasmGuestExecFilenameEnvironment;
}

bool HasWasmGuestExecFilenameEnvironment(char* const* Envp) noexcept {
  if (!Envp) {
    return false;
  }
  for (auto Entry = Envp; *Entry; ++Entry) {
    if (IsWasmGuestExecFilenameEnvironment(*Entry)) {
      return true;
    }
  }
  return false;
}

int BuildWasmGuestExecFilename(int DirFD, std::string_view Pathname, std::string& Result) noexcept {
  try {
    if (DirFD == AT_FDCWD || (!Pathname.empty() && Pathname.front() == '/')) {
      Result.assign(Pathname);
      return 0;
    }

    Result.assign("/dev/fd/");
    char FDString[32];
    const auto [End, Error] = std::to_chars(FDString, FDString + sizeof(FDString), DirFD);
    if (Error != std::errc {}) {
      return EOVERFLOW;
    }
    Result.append(FDString, End);
    if (!Pathname.empty()) {
      Result.push_back('/');
      Result.append(Pathname);
    }
    return 0;
  } catch (const std::bad_alloc&) {
    return ENOMEM;
  } catch (const std::length_error&) {
    return ENOMEM;
  }
}

int OpenWasmRelativeExecutable(int DirFD, const char* Pathname, int Flags, int& FD) noexcept {
  FD = -1;
  if (Flags & ~(AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW)) {
    return EINVAL;
  }
  const int OpenFlags = O_PATH | O_CLOEXEC | ((Flags & AT_SYMLINK_NOFOLLOW) ? O_NOFOLLOW : 0);
  const int PathFD = openat(DirFD, Pathname, OpenFlags);
  if (PathFD < 0) {
    return errno;
  }

  const auto Finish = [PathFD](int Error) {
    close(PathFD);
    return Error;
  };
  struct stat Stat {};
  if (fstat(PathFD, &Stat) == -1) {
    return Finish(errno);
  }
  if (S_ISLNK(Stat.st_mode)) {
    return Finish(ELOOP);
  }
  if (!S_ISREG(Stat.st_mode)) {
    return Finish(EACCES);
  }
  if (Wafex::HostSyscall(SYS_faccessat2, PathFD, reinterpret_cast<long>(""), X_OK, AT_EMPTY_PATH | AT_EACCESS) == -1) {
    return Finish(errno);
  }

  // Read the inode already held by O_PATH, even if the original path has
  // been renamed or replaced since openat.
  FD = ReopenWasmExecutablePathFD(PathFD);
  if (FD < 0 && errno != EACCES && errno != EPERM) {
    return Finish(errno);
  }
  return Finish(0);
}

int ReopenWasmExecutablePathFD(int PathFD) noexcept {
  char ProcFDPath[64];
  std::snprintf(ProcFDPath, sizeof(ProcFDPath), "/proc/self/fd/%d", PathFD);
  return open(ProcFDPath, O_RDONLY | O_CLOEXEC);
}

int BuildWasmFDExecFilenameEnvironment(std::string_view Name, std::string_view ProcPath,
                                      std::array<std::string, 2>& Result) noexcept {
  if (!ValidFDExecName(Name) || !ProcPath.starts_with('/') || ProcPath.size() >= PATH_MAX ||
      ProcPath.find('\0') != std::string_view::npos) {
    return EINVAL;
  }
  try {
    const auto Prefix = std::string {WasmGuestExecFilenameEnvironment} + '=';
    Result[0] = Prefix + std::string {FDExecFrameMarker};
    Result[1] = Prefix + std::to_string(Name.size()) + ':';
    Result[1].append(Name);
    Result[1].append(ProcPath);
    return 0;
  } catch (const std::bad_alloc&) {
    return ENOMEM;
  } catch (const std::length_error&) {
    return ENOMEM;
  }
}

std::string_view WasmGuestProcExePath() noexcept {
  return ProcExePath;
}

void SetWasmGuestProcExePath(std::string_view Path) noexcept {
  try {
    ProcExePath.assign(Path);
  } catch (...) {
  }
}

int ConsumeWasmGuestExecFilename(char* const* Envp, bool IsFDLaunch, std::string& Result, bool& Present,
                                 int FEXFD, int AuxExecFD) noexcept {
  Present = false;
  Result.clear();
  ProcExePath.clear();
  if (!IsFDLaunch || !Envp) {
    return 0;
  }

  auto Entry = Envp;
  while (*Entry && !IsWasmGuestExecFilenameEnvironment(*Entry)) {
    ++Entry;
  }
  if (*Entry) {
    constexpr std::size_t PrefixSize = sizeof(WasmGuestExecFilenameEnvironment);
    std::string_view Name = std::string_view {*Entry++}.substr(PrefixSize);
    std::string_view Path;
    if (Name == FDExecFrameMarker) {
      if (!*Entry || !IsWasmGuestExecFilenameEnvironment(*Entry)) {
        return EINVAL;
      }
      auto Record = std::string_view {*Entry++}.substr(PrefixSize);
      const auto Separator = Record.find(':');
      if (Separator == std::string_view::npos) {
        return EINVAL;
      }
      std::size_t NameSize {};
      const auto [End, Error] = std::from_chars(Record.data(), Record.data() + Separator, NameSize);
      if (Error != std::errc {} || End != Record.data() + Separator) {
        return EINVAL;
      }
      Record.remove_prefix(Separator + 1);
      if (NameSize >= Record.size()) {
        return EINVAL;
      }
      Name = Record.substr(0, NameSize);
      Path = Record.substr(NameSize);
      if (!ValidFDExecName(Name) || !Path.starts_with('/') || Path.size() >= PATH_MAX) {
        return EINVAL;
      }
    }
    for (; *Entry; ++Entry) {
      if (IsWasmGuestExecFilenameEnvironment(*Entry)) {
        return EINVAL;
      }
    }

    try {
      // Read both entries before unsetenv: libc can move the envp pointers.
      std::string GuestName {Name};
      std::string GuestProc {Path};
      if (::unsetenv(WasmGuestExecFilenameEnvironment) != 0) {
        return errno;
      }
      Result = std::move(GuestName);
      ProcExePath = std::move(GuestProc);
      Present = true;
    } catch (const std::bad_alloc&) {
      return ENOMEM;
    } catch (const std::length_error&) {
      return ENOMEM;
    }
  }

  if (ProcExePath.empty()) {
    const int ExecFD = FEXFD >= 0 ? FEXFD : AuxExecFD;
    if (ExecFD >= 0) {
      char ProcFDPath[64];
      std::snprintf(ProcFDPath, sizeof(ProcFDPath), "/proc/self/fd/%d", ExecFD);
      char Buf[PATH_MAX];
      const ssize_t N = ::readlink(ProcFDPath, Buf, sizeof(Buf));
      if (N > 0 && static_cast<std::size_t>(N) < sizeof(Buf)) {
        const std::string_view Link {Buf, static_cast<std::size_t>(N)};
        if (Link.starts_with('/') && (FEXFD >= 0 || Link.starts_with("/memfd:"))) {
          try {
            ProcExePath.assign(Link);
          } catch (const std::bad_alloc&) {
            return ENOMEM;
          } catch (const std::length_error&) {
            return ENOMEM;
          }
        }
      }
    }
  }

  return 0;
}

} // namespace FEX::HLE
