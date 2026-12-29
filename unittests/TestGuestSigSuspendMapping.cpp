// SPDX-License-Identifier: MIT
#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>
#include "LinuxSyscalls/Guest/GuestSyscallTable.h"

using FEXCore::GuestArch;
using FEX::HLE::TranslateGuestSyscallToX32;
using FEX::HLE::TranslateGuestSyscallToX64;

static_assert(TranslateGuestSyscallToX64(GuestArch::Arm64, 133) == 130);
static_assert(TranslateGuestSyscallToX64(GuestArch::RiscV64, 133) == 130);
static_assert(TranslateGuestSyscallToX32(GuestArch::Arm32, 179) == 179);
static_assert(TranslateGuestSyscallToX32(GuestArch::RiscV32, 133) == 179);
static_assert(TranslateGuestSyscallToX64(GuestArch::X86_64, 130) == 130);
static_assert(TranslateGuestSyscallToX32(GuestArch::X86_32, 179) == 179);
// Adjacent signal syscalls must retain their own mappings.
static_assert(TranslateGuestSyscallToX64(GuestArch::Arm64, 134) == 13);
static_assert(TranslateGuestSyscallToX64(GuestArch::Arm64, 135) == 14);

int main() {
  const std::filesystem::path RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
  std::ifstream In(RepoRoot / "Source/Tools/LinuxEmulation/GuestAffinity.cpp");
  assert(In.is_open());
  const std::string AffinitySrc((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
  assert(AffinitySrc.find("std::byte Dummy {};\n    errno = 0;\n    const long Result =\n      Wafex::HostSyscall(SYS_sched_getaffinity") !=
         std::string::npos);
  return 0;
}
