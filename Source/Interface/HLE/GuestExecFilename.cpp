// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestExecFilename.h"

#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>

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
