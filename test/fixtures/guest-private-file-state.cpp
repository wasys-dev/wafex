// SPDX-License-Identifier: MIT
// Native bitmap regression for WasmGuestPrivateFileState. Build with:
//   c++ -std=c++20 -fsanitize=address -g -O1 -ISource \
//     -IExternal/FEX/FEXCore/include test/fixtures/guest-private-file-state.cpp \
//     Source/Interface/Core/Runtime/GuestBacking.cpp -o /tmp/guest-private-file-state
//   /tmp/guest-private-file-state
#include "Interface/Core/Runtime/GuestBacking.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <memory>

namespace {
constexpr std::uint64_t PageSize = 4096;
constexpr std::uint64_t LargeImagePages = 130;
using State = FEXCore::CPU::WasmGuestPrivateFileState;

int Fail(const char* Stage) {
  std::fprintf(stderr, "private-file-state failure: %s (errno=%d)\n", Stage, errno);
  return 1;
}
} // namespace

int main() {
  auto Small = State::Create(PageSize, PageSize);
  if (!Small) {
    return Fail("create one-page state");
  }
  if (Small->IsCowPage(0)) {
    return Fail("one-page state starts clean");
  }

  auto Large = State::Create(LargeImagePages * PageSize, LargeImagePages * PageSize);
  if (!Large) {
    return Fail("create multiword state");
  }
  for (std::uint64_t Page = 0; Page < LargeImagePages; ++Page) {
    if (Large->IsCowPage(Page * PageSize)) {
      return Fail("all multiword pages start clean");
    }
  }

  Large->MarkCowRange(63 * PageSize, PageSize);
  Large->MarkCowRange(64 * PageSize, PageSize);
  Large->MarkCowRange(129 * PageSize, PageSize);
  if (!Large->IsCowPage(63 * PageSize) || !Large->IsCowPage(64 * PageSize) || !Large->IsCowPage(129 * PageSize) ||
      Large->IsCowPage(62 * PageSize) || Large->IsCowPage(65 * PageSize) || Large->IsCowPage(128 * PageSize)) {
    return Fail("mark pages at bitmap word boundaries");
  }

  Large->ClearCowRange(64 * PageSize, PageSize);
  if (!Large->IsCowPage(63 * PageSize) || Large->IsCowPage(64 * PageSize) || !Large->IsCowPage(129 * PageSize)) {
    return Fail("clear one page without affecting neighboring words");
  }

  Large->MarkCowRange(64 * PageSize, PageSize);
  Large->ClearCowRange(63 * PageSize + PageSize - 1, 2);
  if (Large->IsCowPage(63 * PageSize) || Large->IsCowPage(64 * PageSize) || !Large->IsCowPage(129 * PageSize)) {
    return Fail("clear a cross-word boundary range");
  }

  std::puts("PRIVATE_FILE_STATE_BITMAP_OK");
  return 0;
}
