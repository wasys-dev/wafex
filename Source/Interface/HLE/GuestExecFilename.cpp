// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecFilename.h"
#include "FEXWasm/HostSyscall.h"

#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>

namespace FEX::HLE {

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
  if (FEXWasm::HostSyscall(SYS_faccessat2, PathFD, reinterpret_cast<long>(""), X_OK, AT_EMPTY_PATH | AT_EACCESS) == -1) {
    return Finish(errno);
  }

  // Read the inode already held by O_PATH, even if the original path has
  // been renamed or replaced since openat.
  char ProcFDPath[64];
  std::snprintf(ProcFDPath, sizeof(ProcFDPath), "/proc/self/fd/%d", PathFD);
  FD = open(ProcFDPath, O_RDONLY | O_CLOEXEC);
  if (FD < 0 && errno != EACCES && errno != EPERM) {
    return Finish(errno);
  }
  return Finish(0);
}

int ConsumeWasmGuestExecFilename(char* const* Envp, bool IsFDLaunch, std::string& Result, bool& Present) noexcept {
  Present = false;
  Result.clear();
  if (!IsFDLaunch || !Envp) {
    return 0;
  }

  try {
    for (auto Entry = Envp; *Entry; ++Entry) {
      const std::string_view Value {*Entry};
      if (!IsWasmGuestExecFilenameEnvironment(Value)) {
        continue;
      }
      Result.assign(Value.substr(Value.find('=') + 1));
      Present = true;
      break;
    }
  } catch (const std::bad_alloc&) {
    return ENOMEM;
  } catch (const std::length_error&) {
    return ENOMEM;
  }

  if (Present && ::unsetenv(WasmGuestExecFilenameEnvironment) != 0) {
    return errno;
  }
  return 0;
}

} // namespace FEX::HLE
