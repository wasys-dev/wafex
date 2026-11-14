// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Context/Context.h"
#include "Interface/Core/JIT/IRCompiler.h"
#include "Interface/Core/OpcodeDispatcher.h"
#include "Interface/IR/IntrusiveIRList.h"
#include "Interface/IR/PassManager.h"

#include <CodeEmitter/Wasm/Emitter.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <optional>
#include <string>
#include <utility>

namespace FEXCore::CPU::Wasm64::Probe {
// This template keeps the probe independent of WasmIRProbe's command-line
// dispatcher and its shared import/module helpers. The main program can wire
// those existing helpers without changing this focused probe source.
template<typename AddSystemImportsFn, typename WriteModuleFn>
bool CompileVectorBitMask256Probe(FEXCore::Context::ContextImpl* Impl, FEXCore::Core::InternalThreadState* Thread,
                                  const std::string& Prefix, AddSystemImportsFn&& AddSystemImports,
                                  WriteModuleFn&& WriteModule) {
  using namespace FEXCore::IR;

  constexpr uint64_t GuestEntry = 0x1000;
  constexpr uint64_t ReturnRIP = GuestEntry + 0x10;
  constexpr uint64_t StatePointer = 0x1000;
  constexpr size_t FrameSize = sizeof(FEXCore::Core::CpuStateFrame);
  constexpr uint32_t SourceA = offsetof(FEXCore::Core::CPUState, avx_high);
  constexpr uint32_t SourceB = SourceA + 64;
  constexpr std::array<uint32_t, 4> Outputs {
    offsetof(FEXCore::Core::CPUState, gregs[0]),
    offsetof(FEXCore::Core::CPUState, gregs[1]),
    offsetof(FEXCore::Core::CPUState, gregs[2]),
    offsetof(FEXCore::Core::CPUState, gregs[3]),
  };
  constexpr std::array<OpSize, 4> LaneSizes {OpSize::i8Bit, OpSize::i16Bit, OpSize::i32Bit, OpSize::i64Bit};

  if (StatePointer + FrameSize > 64 * 1024 || SourceB + 64 > sizeof(FEXCore::Core::CPUState)) {
    std::fprintf(stderr, "synthetic i256 bitmask layout does not fit the probe memory/state ranges\n");
    return false;
  }

  IR::OpDispatchBuilder Emitter {Impl, Thread};
  Emitter.ResetWorkingList();
  auto IRHeader = Emitter._IRHeader(Emitter.Invalid(), GuestEntry, 0, 0, 0);
  auto Block = Emitter.CreateCodeNode(true, 0);
  IRHeader.first->Blocks = Emitter.WrapNode(Block);
  Emitter.SetCurrentCodeBlock(Block);

  auto SourceALow = Emitter._AllocateFPR(OpSize::i256Bit, OpSize::i256Bit);
  auto SourceAHigh = Emitter._AllocateFPR(OpSize::i256Bit, OpSize::i256Bit);
  Emitter._LoadContextPair(OpSize::i256Bit, RegClass::FPR, SourceA, SourceALow.Node, SourceAHigh.Node);
  auto SourceBLow = Emitter._AllocateFPR(OpSize::i256Bit, OpSize::i256Bit);
  auto SourceBHigh = Emitter._AllocateFPR(OpSize::i256Bit, OpSize::i256Bit);
  Emitter._LoadContextPair(OpSize::i256Bit, RegClass::FPR, SourceB, SourceBLow.Node, SourceBHigh.Node);

  auto Mask8 = Emitter._VSignBitMask(OpSize::i256Bit, LaneSizes[0], SourceALow.Node);
  Emitter._StoreContext(OpSize::i32Bit, RegClass::GPR, Mask8.Node, Outputs[0]);
  auto Mask16 = Emitter._VSignBitMask(OpSize::i256Bit, LaneSizes[1], SourceALow.Node);
  Emitter._StoreContext(OpSize::i32Bit, RegClass::GPR, Mask16.Node, Outputs[1]);
  auto Mask32 = Emitter._VSignBitMask(OpSize::i256Bit, LaneSizes[2], SourceBLow.Node);
  Emitter._StoreContext(OpSize::i32Bit, RegClass::GPR, Mask32.Node, Outputs[2]);
  auto Mask64 = Emitter._VSignBitMask(OpSize::i256Bit, LaneSizes[3], SourceBLow.Node);
  Emitter._StoreContext(OpSize::i32Bit, RegClass::GPR, Mask64.Node, Outputs[3]);
  Emitter._ExitFunction(OpSize::i64Bit, Emitter.Constant(static_cast<int64_t>(ReturnRIP)), BranchHint::None, Emitter.Invalid(),
                        Emitter.Invalid());

  Thread->PassManager->Run(&Emitter);
  const IRListView IR = Emitter.ViewIR();
  if (!IR.PostRA() || IR.GetHeader()->BlockCount != 1) {
    std::fprintf(stderr, "synthetic i256 bitmask IR did not reach postRA state\n");
    return false;
  }

  size_t BitmaskCount = 0;
  std::array<size_t, LaneSizes.size()> LaneCounts {};
  for (auto [BlockNode, BlockHeader] : IR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : IR.GetCode(BlockNode)) {
      if (Op->Op != IROps::OP_VSIGNBITMASK) {
        continue;
      }
      const auto* Bitmask = IR.GetOp<IROp_VSignBitMask>(CodeNode);
      const auto LaneIt = std::find(LaneSizes.begin(), LaneSizes.end(), Bitmask->LaneSize);
      if (Bitmask->VectorSize != OpSize::i256Bit || LaneIt == LaneSizes.end()) {
        std::fprintf(stderr, "synthetic i256 bitmask probe lost its requested source/lane widths\n");
        return false;
      }
      ++LaneCounts[static_cast<size_t>(LaneIt - LaneSizes.begin())];
      ++BitmaskCount;
    }
  }
  if (BitmaskCount != LaneSizes.size() ||
      !std::all_of(LaneCounts.begin(), LaneCounts.end(), [](size_t Count) { return Count == 1; })) {
    std::fprintf(stderr, "synthetic i256 bitmask probe emitted %zu of %zu requested operations\n", BitmaskCount,
                 LaneSizes.size());
    return false;
  }

  CodeEmitter::ModuleBuilder Builder;
  const auto SystemImports = AddSystemImports(Builder, IR, 1);
  if (!SystemImports) {
    return false;
  }
  const auto Compilation = FEXCore::CPU::CompileWasm64IR(IR, GuestEntry, false, std::nullopt, *SystemImports);
  if (!WriteModule(Builder, Prefix + ".wasm", Compilation)) {
    std::fprintf(stderr, "could not write synthetic i256 bitmask module\n");
    return false;
  }

  std::ofstream Manifest {Prefix + ".json"};
  Manifest << "{\n"
           << "  \"kind\": \"synthetic-vsignbitmask-256\",\n"
           << "  \"normal_x86_frontend_path\": false,\n"
           << "  \"frame_size\": " << FrameSize << ",\n"
           << "  \"state_pointer\": " << StatePointer << ",\n"
           << "  \"return_rip\": \"0x" << std::hex << ReturnRIP << "\",\n"
           << "  \"rip_offset\": " << std::dec << offsetof(FEXCore::Core::CpuStateFrame, State.rip) << ",\n"
           << "  \"dispatch_budget_offset\": " << offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget) << ",\n"
           << "  \"source_a\": " << SourceA << ",\n"
           << "  \"source_b\": " << SourceB << ",\n"
           << "  \"outputs\": [" << Outputs[0] << ", " << Outputs[1] << ", " << Outputs[2] << ", " << Outputs[3] << "],\n"
           << "  \"lane_bytes\": [1, 2, 4, 8]\n"
           << "}\n";
  return Manifest.good();
}
} // namespace FEXCore::CPU::Wasm64::Probe
