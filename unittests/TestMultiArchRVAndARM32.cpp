// SPDX-License-Identifier: MIT
#include "MultiArch/Arm32Jit.h"
#include "MultiArch/GuestArch.h"
#include "MultiArch/RiscVJit.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

void TestExpandRVC16() {
  // C.NOP = 0x0001 -> ADDI x0, x0, 0 = 0x00000013
  assert(Wafex::MultiArch::ExpandRVC16(0x0001, true) == 0x00000013U);
  // C.LI a0, 5 = 0x4515 -> ADDI x10, x0, 5 = 0x00500513
  assert(Wafex::MultiArch::ExpandRVC16(0x4515, true) == 0x00500513U);
  // C.JR ra = 0x8082 -> JALR x0, 0(x1) = 0x00008067
  assert(Wafex::MultiArch::ExpandRVC16(0x8082, true) == 0x00008067U);
}

void TestCompileRiscV64And32() {
  // Hand-assembled RV loop:
  //   0x1000: addi a0, x0, 0   (0x00000513)
  //   0x1004: addi a1, x0, 10  (0x00a00593)
  //   0x1008: add  a0, a0, a1  (0x00b50533)
  //   0x100c: addi a1, a1, -1  (0xfff58593)
  //   0x1010: bne  a1, x0, -8  (0xfe059ce3)
  //   0x1014: addi a7, x0, 94  (0x05e00893)
  //   0x1018: ecall            (0x00000073)
  const uint32_t Insns[] = {
    0x00000513U,
    0x00a00593U,
    0x00b50533U,
    0xfff58593U,
    0xfe059ce3U,
    0x05e00893U,
    0x00000073U,
  };
  std::vector<uint8_t> Mem(0x4000, 0);
  std::memcpy(Mem.data() + 0x1000, Insns, sizeof(Insns));

  for (auto Arch : {Wafex::MultiArch::GuestArch::RISCV64, Wafex::MultiArch::GuestArch::RISCV32}) {
    Wafex::MultiArch::CompiledWasmBlock Block;
    std::string Err;
    assert(Wafex::MultiArch::CompileRiscVBlock(Arch, Mem.data(), Mem.size(), 0, 0x1000, Block, {}, &Err));
    assert(Block.WasmModuleBytes.size() > 8);

    Wafex::MultiArch::CompiledWasmProgram Prog;
    assert(Wafex::MultiArch::CompileRiscVRegion(Arch, Mem.data(), Mem.size(), 0, 0x1000, {}, Prog, {}, &Err));
    assert(Prog.BlockPCs.size() >= 2);
    assert(Prog.WasmModuleBytes.size() > 8);
  }
}

void TestCompileArm32() {
  // Hand-assembled A32 loop:
  //   0x1000: mov r0, #0        (0xe3a00000)
  //   0x1004: mov r1, #10       (0xe3a0100a)
  //   0x1008: add r0, r0, r1    (0xe0800001)
  //   0x100c: subs r1, r1, #1   (0xe2511001)
  //   0x1010: bne 0x1008        (0x1afffffc)
  //   0x1014: mov r7, #248      (0xe3a070f8)
  //   0x1018: svc #0            (0xef000000)
  const uint32_t Insns[] = {
    0xe3a00000U,
    0xe3a0100aU,
    0xe0800001U,
    0xe2511001U,
    0x1afffffcU,
    0xe3a070f8U,
    0xef000000U,
  };
  std::vector<uint8_t> Mem(0x4000, 0);
  std::memcpy(Mem.data() + 0x1000, Insns, sizeof(Insns));

  Wafex::MultiArch::CompiledWasmBlock Block;
  std::string Err;
  assert(Wafex::MultiArch::CompileArm32Block(Mem.data(), Mem.size(), 0, 0x1000, Block, {}, &Err));
  assert(Block.WasmModuleBytes.size() > 8);

  Wafex::MultiArch::CompiledWasmProgram Prog;
  assert(Wafex::MultiArch::CompileArm32Region(Mem.data(), Mem.size(), 0, 0x1000, {}, Prog, {}, &Err));
  assert(Prog.BlockPCs.size() >= 2);
  assert(Prog.WasmModuleBytes.size() > 8);
}

} // namespace

int main() {
  TestExpandRVC16();
  TestCompileRiscV64And32();
  TestCompileArm32();
  std::printf("TestMultiArchRVAndARM32: all checks passed\n");
  return 0;
}
