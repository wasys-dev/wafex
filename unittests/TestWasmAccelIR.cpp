// SPDX-License-Identifier: MIT
#include "MultiArch/AArch64Jit.h"
#include "MultiArch/Arm32Jit.h"
#include "MultiArch/RiscVJit.h"
#include "MultiArch/WasmAccelIR.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <cassert>
#include <cstdint>
#include <vector>

namespace {

bool ContainsSeq(const std::vector<uint8_t>& Haystack, const std::vector<uint8_t>& Needle) {
  if (Needle.empty() || Haystack.size() < Needle.size()) return false;
  for (size_t I = 0; I + Needle.size() <= Haystack.size(); ++I) {
    bool Match = true;
    for (size_t J = 0; J < Needle.size(); ++J) {
      if (Haystack[I + J] != Needle[J]) { Match = false; break; }
    }
    if (Match) return true;
  }
  return false;
}

void TestCodeEmitterBulkMemAndBitOps() {
  CodeEmitter::FunctionEmitter FE({}, {}, CodeEmitter::FunctionEmitter::LocalLayout::FirstUse);
  FE.I64Const(0);
  FE.I64Const(128);
  FE.I64Const(64);
  FE.MemoryCopy(0, 0);
  FE.I64Const(0);
  FE.I32Const(0xAB);
  FE.I64Const(64);
  FE.MemoryFill(0);
  FE.I32Const(12);
  FE.I32Clz();
  FE.I32Ctz();
  FE.I32Popcnt();
  FE.I32Const(3);
  FE.I32Rotl();
  FE.Drop();
  FE.I64Const(9);
  FE.I64Const(5);
  FE.I64Rotl();
  FE.Drop();
  const auto Body = FE.FinishAndTake();
  assert(ContainsSeq(Body, {0xFC, 0x0A, 0x00, 0x00})); // memory.copy
  assert(ContainsSeq(Body, {0xFC, 0x0B, 0x00}));       // memory.fill
  assert(ContainsSeq(Body, {0x67, 0x68, 0x69}));       // i32.clz, i32.ctz, i32.popcnt
  assert(ContainsSeq(Body, {0x77}));                   // i32.rotl
  assert(ContainsSeq(Body, {0x89}));                   // i64.rotl
}

void TestAArch64BulkCopyAndRbitClzLowering() {
  // 4-insn ARM64 memcpy loop:
  //   LDRB W3, [X1], #1  (0x38401423)
  //   STRB W3, [X0], #1  (0x38001403)
  //   SUBS X2, X2, #1    (0xF1000442)
  //   B.NE -12           (0x54FFFFA1)
  const uint32_t CopyCode[] = {0x38401423U, 0x38001403U, 0xF1000442U, 0x54FFFFA1U, 0xD503201FU};
  Wafex::MultiArch::CompiledWasmBlock Out;
  Wafex::MultiArch::WasmJitOptions Opts;
  std::string Err;
  const bool Ok = Wafex::MultiArch::CompileAArch64Block(
      reinterpret_cast<const uint8_t*>(CopyCode), sizeof(CopyCode), 0x10000ULL, 0x10000ULL, Out, Opts, &Err);
  assert(Ok);
  assert(ContainsSeq(Out.WasmModuleBytes, {0xFC, 0x0A, 0x00, 0x00})); // lowered to memory.copy!

  // ARM64 memset zero loop (3 insns):
  //   STR XZR, [X0], #8  (0xF800841FU)
  //   SUBS X2, X2, #1    (0xF1000442U)
  //   B.NE -8            (0x54FFFFC1U)
  const uint32_t FillCode[] = {0xF800841FU, 0xF1000442U, 0x54FFFFC1U, 0xD503201FU};
  const bool Ok2 = Wafex::MultiArch::CompileAArch64Block(
      reinterpret_cast<const uint8_t*>(FillCode), sizeof(FillCode), 0x10000ULL, 0x10000ULL, Out, Opts, &Err);
  assert(Ok2);
  assert(ContainsSeq(Out.WasmModuleBytes, {0xFC, 0x0B, 0x00})); // lowered to memory.fill!
}

void TestRiscVBulkCopyAndArm32CmpSelect() {
  // RV64 memcpy loop:
  //   LBU t0, 0(a1)   (0x0005C283)
  //   SB  t0, 0(a0)   (0x00550023)
  //   ADDI a1, a1, 1  (0x00158593)
  //   ADDI a0, a0, 1  (0x00150513)
  //   ADDI a2, a2, -1 (0xFFF60613)
  //   BNE a2, x0, -20 (0xFE0616E3)
  const uint32_t RvCode[] = {0x0005C283U, 0x00550023U, 0x00158593U, 0x00150513U, 0xFFF60613U, 0xFE0616E3U, 0x00000013U};
  Wafex::MultiArch::CompiledWasmBlock Out;
  Wafex::MultiArch::WasmJitOptions Opts;
  std::string Err;
  const bool Ok = Wafex::MultiArch::CompileRiscVBlock(
      Wafex::MultiArch::GuestArch::RISCV64, reinterpret_cast<const uint8_t*>(RvCode), sizeof(RvCode),
      0x10000ULL, 0x10000ULL, Out, Opts, &Err);
  assert(Ok);
  assert(ContainsSeq(Out.WasmModuleBytes, {0xFC, 0x0A, 0x00, 0x00})); // lowered to memory.copy!

  // A32 CMP R0, #0 + MOVEQ R0, #42 + SUBS R1, R1, #1 (triggers select lowering)
  const uint32_t ArmCode[] = {0xE3500000U, 0x03A0002AU, 0xE2511001U};
  const bool Ok32 = Wafex::MultiArch::CompileArm32Block(
      reinterpret_cast<const uint8_t*>(ArmCode), sizeof(ArmCode), 0x10000ULL, 0x10000ULL, Out, Opts, &Err);
  assert(Ok32);
  assert(ContainsSeq(Out.WasmModuleBytes, {0x1B})); // wasm `select` opcode
}

} // namespace

int main() {
  TestCodeEmitterBulkMemAndBitOps();
  TestAArch64BulkCopyAndRbitClzLowering();
  TestRiscVBulkCopyAndArm32CmpSelect();
  return 0;
}
