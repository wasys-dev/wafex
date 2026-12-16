// SPDX-License-Identifier: MIT
#pragma once

#include "GuestArch.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Wafex::MultiArch {

struct ELFCodeSegment {
  uint64_t GuestVAddr {0};
  uint64_t FileSize {0};
  uint64_t MemSize {0};
  uint32_t Flags {0};
  size_t MemoryOffset {0};
};

struct LoadedELFImage {
  GuestArch Arch {GuestArch::Unknown};
  bool Is64Bit {false};
  bool IsPIE {false};
  uint64_t EntryPC {0};
  uint64_t StackPointer {0};
  uint64_t BrkBase {0};
  uint64_t LoadBias {0};
  uint64_t PhdrVAddr {0};
  uint16_t PhentSize {0};
  uint16_t Phnum {0};
  uint64_t GuestMemBaseVAddr {0};
  std::vector<uint8_t> Memory;
  std::vector<ELFCodeSegment> Segments;
};

bool LoadStaticELF(const uint8_t* Data,
                   size_t Size,
                   LoadedELFImage& OutImage,
                   const std::vector<std::string>& Argv,
                   const std::vector<std::string>& Envp,
                   size_t GuestMemorySizeBytes = 32ULL * 1024ULL * 1024ULL,
                   std::string* ErrorOut = nullptr);

} // namespace Wafex::MultiArch
