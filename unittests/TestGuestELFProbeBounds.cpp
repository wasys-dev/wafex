// SPDX-License-Identifier: MIT
#include "Tools/GuestELFProbe/ELFProbeBounds.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

namespace {

void RequireTrue(bool Cond, const char* Expr, int Line) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", Line, Expr);
    std::exit(1);
  }
}

#define REQUIRE(expr) RequireTrue((expr), #expr, __LINE__)

} // namespace

int main() {
  using namespace Wafex::GuestELFProbe;
  constexpr uint64_t MaxU64 = std::numeric_limits<uint64_t>::max();

  // Case 1: CheckedAdd / CheckedMul / HasByteRange overflow rejection.
  uint64_t Out = 0;
  REQUIRE(CheckedAdd(10, 20, Out) && Out == 30);
  REQUIRE(!CheckedAdd(MaxU64, 1, Out));
  REQUIRE(!CheckedAdd(MaxU64 - 0xFFULL, 0x200ULL, Out));
  REQUIRE(CheckedMul(0, MaxU64, Out) && Out == 0);
  REQUIRE(!CheckedMul(MaxU64 / 2 + 1, 2, Out));
  REQUIRE(HasByteRange(128, 64, 64));
  REQUIRE(!HasByteRange(128, 65, 64));
  REQUIRE(!HasByteRange(128, MaxU64 - 0x10ULL, 0x20ULL)); // wraps past FileSize

  // Case 2: TableEntryOffset rejects undersized entry size and wrapping table offsets.
  size_t Off = 0;
  REQUIRE(TableEntryOffset(64, 56, 56, 1, 256, Off) && Off == 120);
  REQUIRE(!TableEntryOffset(64, 55, 56, 0, 256, Off));
  REQUIRE(!TableEntryOffset(MaxU64 - 16, 64, 64, 1, 256, Off));
  REQUIRE(!TableEntryOffset(64, 64, 64, (MaxU64 / 64) + 1, 256, Off));
  REQUIRE(!TableEntryOffset(200, 64, 64, 0, 256, Off));

  // Case 3: RangeContains handles overflowed outer/inner ends cleanly.
  REQUIRE(RangeContains(0x1000, 0x2000, 0x1500, 0x500));
  REQUIRE(!RangeContains(0x1000, 0x2000, 0x0FF0, 0x100));
  REQUIRE(!RangeContains(0x1000, 0x2000, 0x2000, 0x1001));
  REQUIRE(!RangeContains(0x1000, 0x2000, 0x1000, MaxU64));
  REQUIRE(!RangeContains(MaxU64 - 0x100, 0x100, MaxU64 - 0x80, 0x81));

  // Case 4: ReadBoundedCString rejects unterminated string tables and overflowing ranges.
  const std::vector<uint8_t> GoodTab {'\0', 'm', 'a', 'i', 'n', '\0', 'f', 'o', 'o'};
  std::string Name;
  REQUIRE(ReadBoundedCString(GoodTab.data(), GoodTab.size(), 0, GoodTab.size(), 1, Name) && Name == "main");
  REQUIRE(!ReadBoundedCString(GoodTab.data(), GoodTab.size(), 0, GoodTab.size(), 0, Name)); // empty
  REQUIRE(!ReadBoundedCString(GoodTab.data(), GoodTab.size(), 0, GoodTab.size(), 6, Name)); // unterminated "foo"
  REQUIRE(!ReadBoundedCString(GoodTab.data(), GoodTab.size(), 0, GoodTab.size(), GoodTab.size(), Name));
  REQUIRE(!ReadBoundedCString(GoodTab.data(), GoodTab.size(), MaxU64 - 4, 8, 0, Name)); // wrapped strtab

  // Valid NUL-terminated string inside a sub-slice even if bytes after StrTabSize lack NUL.
  REQUIRE(ReadBoundedCString(GoodTab.data(), GoodTab.size(), 0, 6, 1, Name) && Name == "main");
  // Reject if terminator is only after StrTabSize.
  REQUIRE(!ReadBoundedCString(GoodTab.data(), GoodTab.size(), 0, 5, 1, Name));

  // Case 5: ComputeMemoryPages saturates to 4096 on MaxEnd near UINT64_MAX.
  REQUIRE(ComputeMemoryPages(0) == 1024);
  REQUIRE(ComputeMemoryPages(MaxU64) == 4096);
  REQUIRE(ComputeMemoryPages(MaxU64 - 35ULL * 1024 * 1024 + 1) == 4096);
  REQUIRE(ComputeMemoryPages(MaxU64 - 35ULL * 1024 * 1024) == 4096);
  REQUIRE(ComputeMemoryPages(100ULL * 1024 * 1024) == (135ULL * 1024 * 1024 + 65535ULL) / 65536ULL);

  std::printf("PASS GuestELFProbeBounds cases=5\n");
  return 0;
}
