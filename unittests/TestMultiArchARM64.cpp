// SPDX-License-Identifier: MIT
#include "MultiArch/AArch64Jit.h"
#include "MultiArch/GuestArch.h"
#include "MultiArch/GuestELF.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

void TestDetectELFArch() {
  uint8_t Hdr[64] {};
  Hdr[0] = 0x7F;
  Hdr[1] = 'E';
  Hdr[2] = 'L';
  Hdr[3] = 'F';
  Hdr[4] = 2; // ELFCLASS64
  Hdr[5] = 1; // ELFDATA2LSB

  // EM_AARCH64 = 183
  Hdr[18] = 183;
  Hdr[19] = 0;
  assert(Wafex::MultiArch::DetectELFArch(Hdr, sizeof(Hdr)) == Wafex::MultiArch::GuestArch::ARM64);

  // EM_RISCV (64-bit) = 243
  Hdr[18] = 243;
  Hdr[19] = 0;
  assert(Wafex::MultiArch::DetectELFArch(Hdr, sizeof(Hdr)) == Wafex::MultiArch::GuestArch::RISCV64);

  // ELFCLASS32
  Hdr[4] = 1;
  Hdr[18] = 40; // EM_ARM
  Hdr[19] = 0;
  assert(Wafex::MultiArch::DetectELFArch(Hdr, sizeof(Hdr)) == Wafex::MultiArch::GuestArch::ARM32);

  Hdr[18] = 243; // EM_RISCV (32-bit)
  assert(Wafex::MultiArch::DetectELFArch(Hdr, sizeof(Hdr)) == Wafex::MultiArch::GuestArch::RISCV32);
}

void TestDecodeBitMasks() {
  uint64_t WMask = 0, TMask = 0;
  // 64-bit 0xFF (N=1, imms=7, immr=0)
  assert(Wafex::MultiArch::DecodeA64BitMasks(64, 1, 7, 0, true, WMask, TMask));
  assert(WMask == 0xFFULL);

  // 64-bit 0xFFFFFFFF00000000 (N=1, imms=31, immr=32)
  assert(Wafex::MultiArch::DecodeA64BitMasks(64, 1, 31, 32, true, WMask, TMask));
  assert(WMask == 0xFFFFFFFF00000000ULL);

  // 32-bit 0x55555555 (N=0, imms=0b111100=60 (ESize=2, S=0), immr=0)
  assert(Wafex::MultiArch::DecodeA64BitMasks(32, 0, 0x3C, 0, true, WMask, TMask));
  assert(WMask == 0x55555555ULL);
}

void TestCompileSimpleA64BlockAndRegion() {
  // Hand-assembled AArch64 loop:
  //   0x1000: movz x0, #0        (0xD2800000)
  //   0x1004: movz x1, #10       (0xD2800141)
  //   0x1008: add  x0, x0, x1    (0x8B010000)
  //   0x100C: subs x1, x1, #1    (0xF1000421)
  //   0x1010: b.ne 0x1008        (0x54FFFFC1)
  //   0x1014: movz x8, #93       (0xD2800BA8)
  //   0x1018: svc  #0            (0xD4000001)
  const uint32_t Insns[] = {
    0xD2800000U,
    0xD2800141U,
    0x8B010000U,
    0xF1000421U,
    0x54FFFFC1U,
    0xD2800BA8U,
    0xD4000001U,
  };
  std::vector<uint8_t> Mem(0x4000, 0);
  std::memcpy(Mem.data() + 0x1000, Insns, sizeof(Insns));

  Wafex::MultiArch::CompiledWasmBlock Block;
  std::string Err;
  assert(Wafex::MultiArch::CompileAArch64Block(Mem.data(), Mem.size(), 0, 0x1000, Block, {}, &Err));
  assert(Block.WasmModuleBytes.size() > 8);
  assert(Block.WasmModuleBytes[0] == 0x00 && Block.WasmModuleBytes[1] == 'a' &&
         Block.WasmModuleBytes[2] == 's' && Block.WasmModuleBytes[3] == 'm');

  Wafex::MultiArch::CompiledWasmProgram Prog;
  assert(Wafex::MultiArch::CompileAArch64Region(Mem.data(), Mem.size(), 0, 0x1000, {}, Prog, {}, &Err));
  assert(Prog.BlockPCs.size() >= 2);
  assert(Prog.TotalInsns >= 7);
  assert(Prog.WasmModuleBytes.size() > 8);
}

} // namespace

int main() {
  TestDetectELFArch();
  TestDecodeBitMasks();
  TestCompileSimpleA64BlockAndRegion();
  std::printf("TestMultiArchARM64: all checks passed\n");
  return 0;
}
