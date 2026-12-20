// SPDX-License-Identifier: MIT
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

int main() { return 0; }
