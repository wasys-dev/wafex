// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/ThunkHelpers.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

void RequireTrue(bool Cond, const char* Msg) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL: %s\n", Msg);
    std::exit(1);
  }
}

} // namespace

int main() {
  using FEX::HLE::HashSHA256Truncating;
  using FEX::HLE::IsValidThunkLibraryName;

  int Cases = 0;

  // 1. Unaligned SHA256 hash truncation produces exact native-endian prefix without UB.
  {
    alignas(16) std::array<uint8_t, 64> Backing {};
    for (size_t i = 0; i < Backing.size(); ++i) {
      Backing[i] = static_cast<uint8_t>(0xA0u + i);
    }
    for (size_t Offset = 0; Offset < 16; ++Offset) {
      std::array<uint8_t, 32> Sum {};
      std::memcpy(Sum.data(), Backing.data() + Offset, Sum.size());
      size_t Expected = 0;
      std::memcpy(&Expected, Sum.data(), sizeof(Expected));
      RequireTrue(HashSHA256Truncating(Sum) == Expected, "HashSHA256Truncating(array) matches memcpy");
      struct RawSha256 { uint8_t data[32]; } Raw {};
      std::memcpy(Raw.data, Sum.data(), sizeof(Raw.data));
      RequireTrue(HashSHA256Truncating(Raw.data) == Expected, "HashSHA256Truncating(uint8_t[32]) matches memcpy");
    }
    ++Cases;
  }

  // 2. Reject empty, dot, dot-dot, slash, backslash, and embedded NUL library names.
  {
    RequireTrue(!IsValidThunkLibraryName(""), "reject empty name");
    RequireTrue(!IsValidThunkLibraryName("."), "reject dot");
    RequireTrue(!IsValidThunkLibraryName(".."), "reject dot-dot");
    RequireTrue(!IsValidThunkLibraryName("../evil"), "reject parent traversal");
    RequireTrue(!IsValidThunkLibraryName("sub/lib"), "reject slash");
    RequireTrue(!IsValidThunkLibraryName("sub\\lib"), "reject backslash");
    const std::string_view EmbeddedNul {"libGL\0evil", 10};
    RequireTrue(!IsValidThunkLibraryName(EmbeddedNul), "reject embedded NUL");
    ++Cases;
  }

  // 3. Accept valid thunk library names including dashes and version dots.
  {
    RequireTrue(IsValidThunkLibraryName("libGL"), "accept libGL");
    RequireTrue(IsValidThunkLibraryName("libvulkan"), "accept libvulkan");
    RequireTrue(IsValidThunkLibraryName("libdrm-intel"), "accept dashed name");
    RequireTrue(IsValidThunkLibraryName("libasound.2"), "accept dotted version");
    RequireTrue(IsValidThunkLibraryName("lib..foo"), "accept double dot inside single filename");
    ++Cases;
  }

  std::printf("THUNK_HELPERS_TEST_PASS cases=%d\n", Cases);
  return 0;
}
