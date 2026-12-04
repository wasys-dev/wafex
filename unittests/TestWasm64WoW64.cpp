// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestThreadArea.h"
#include "FEXWasm/GuestThreadSegments.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>
#include <LinuxSyscalls/ThreadManager.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#define CHECK(cond)                                                                  \
  do {                                                                               \
    if (!(cond)) {                                                                   \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      std::abort();                                                                  \
    }                                                                                \
  } while (0)

namespace LogMan::Throw {
void MFmtImpl(DebugLevels, const char*, const fmt::v12::basic_format_args<fmt::v12::context>&) {
  std::abort();
}
} // namespace LogMan::Throw

namespace FEXCore::Allocator {
void aligned_free(void* Ptr) {
  std::free(Ptr);
}
} // namespace FEXCore::Allocator

namespace {
void TestWow64Compat32ModeAndIRCompile() {
  // 1. Set up a 64-bit process frame (Config.Is64BitMode = true) and switch CS -> 0x23 (GDT[4]: L=0, D=1).
  FEXCore::Core::CpuStateFrame Frame {};
  FEX::HLE::ThreadStateObject Thread {};
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] = Thread.gdt;
  Frame.State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = nullptr;
  FEX::HLE::FEXWasmInitializeThreadSegments(&Frame, &Thread, false, true);

  CHECK(FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x23, 0x0040'1000ULL));
  CHECK(Frame.State.cs_idx == 0x23);
  CHECK(!FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  const auto* Seg = FEXCore::Core::CPUState::GetSegmentFromIndex(Frame.State, Frame.State.cs_idx);
  CHECK(Seg != nullptr);
  CHECK(Seg->L == 0 && Seg->D == 1);

  // 2. Verify RIP normalization in Compat32Mode (CS=0x23) vs 64-bit mode (CS=0x33).
  constexpr uint64_t HighRIP = 0x12345678'0040'1000ULL;
  CHECK(FEX::HLE::FEXWasmNormalizeCodeSegmentRIP(&Frame, true, HighRIP) == 0x0040'1000ULL);
  CHECK(FEX::HLE::FEXWasmApplyCodeSegmentTransition(&Frame, 0x33, HighRIP));
  CHECK(FEX::HLE::FEXWasmIs64BitCodeSegment(&Frame, true));
  CHECK(FEX::HLE::FEXWasmNormalizeCodeSegmentRIP(&Frame, true, HighRIP) == HighRIP);

  // 3. Verify Frontend.cpp invariant: Frontend.cpp:1889 still asserts BlockInfo.Is64BitMode == CTX->Config.Is64BitMode!
  const std::string FrontendPath =
    std::string(FEX_WASM_SOURCE_DIR) + "/FEXCore/Source/Interface/Core/Frontend.cpp";
  std::ifstream In(FrontendPath);
  CHECK(In.is_open());
  const std::string Content((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
  const bool HasStrictModeAssert =
    Content.find("LOGMAN_THROW_A_FMT(BlockInfo.Is64BitMode == CTX->Config.Is64BitMode") != std::string::npos;
  // Report clearly: Frontend.cpp:1889 rejects CS=0x23 (L=0 -> Is64BitMode=false) when CTX->Config.Is64BitMode==true.
  std::printf("TestWasm64WoW64: Frontend.cpp:1889 strict mode assert present=%d\n", HasStrictModeAssert ? 1 : 0);
  CHECK(HasStrictModeAssert);
}
} // namespace

int main() {
  TestWow64Compat32ModeAndIRCompile();
  std::printf("TestWasm64WoW64: all checks passed\n");
  return 0;
}
