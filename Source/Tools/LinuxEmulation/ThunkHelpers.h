// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace FEX::HLE {

inline size_t HashSHA256Truncating(const uint8_t (&Sum)[32]) noexcept {
  size_t Result {};
  std::memcpy(&Result, Sum, sizeof(Result));
  return Result;
}

inline size_t HashSHA256Truncating(const std::array<uint8_t, 32>& Sum) noexcept {
  size_t Result {};
  std::memcpy(&Result, Sum.data(), sizeof(Result));
  return Result;
}

inline bool IsValidThunkLibraryName(std::string_view Name) noexcept {
  if (Name.empty() || Name == "." || Name == "..") {
    return false;
  }
  for (const char Ch : Name) {
    if (Ch == '/' || Ch == '\\' || Ch == '\0') {
      return false;
    }
  }
  return true;
}

} // namespace FEX::HLE
