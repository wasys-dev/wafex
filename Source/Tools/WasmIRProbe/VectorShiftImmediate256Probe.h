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
#include <optional>
#include <string>
#include <utility>

namespace FEXCore::CPU::Wasm64::Probe {
enum class VectorShiftProbeKind : uint8_t {
  Left,
  LogicalRight,
  ArithmeticRight,
};

struct VectorShiftProbeCase {
  VectorShiftProbeKind Kind;
  FEXCore::IR::OpSize LaneSize;
  uint8_t Shift;
  const char* Name;
};

inline constexpr std::array<VectorShiftProbeCase, 12> VectorShiftImmediate256Cases {{
  {VectorShiftProbeKind::Left, FEXCore::IR::OpSize::i8Bit, 8, "shl-i8-boundary"},
  {VectorShiftProbeKind::Left, FEXCore::IR::OpSize::i16Bit, 1, "shl-i16-one"},
  {VectorShiftProbeKind::Left, FEXCore::IR::OpSize::i32Bit, 1, "shl-i32-one"},
  {VectorShiftProbeKind::Left, FEXCore::IR::OpSize::i64Bit, 1, "shl-i64-one"},
  {VectorShiftProbeKind::LogicalRight, FEXCore::IR::OpSize::i8Bit, 255, "ushr-i8-overwidth"},
  {VectorShiftProbeKind::LogicalRight, FEXCore::IR::OpSize::i16Bit, 16, "ushr-i16-boundary"},
  {VectorShiftProbeKind::LogicalRight, FEXCore::IR::OpSize::i32Bit, 1, "ushr-i32-one"},
  {VectorShiftProbeKind::LogicalRight, FEXCore::IR::OpSize::i64Bit, 255, "ushr-i64-overwidth"},
  {VectorShiftProbeKind::ArithmeticRight, FEXCore::IR::OpSize::i8Bit, 1, "sshr-i8-one"},
  {VectorShiftProbeKind::ArithmeticRight, FEXCore::IR::OpSize::i16Bit, 16, "sshr-i16-boundary"},
  {VectorShiftProbeKind::ArithmeticRight, FEXCore::IR::OpSize::i32Bit, 32, "sshr-i32-boundary"},
  {VectorShiftProbeKind::ArithmeticRight, FEXCore::IR::OpSize::i64Bit, 255, "sshr-i64-overwidth"},
}};

template<typename AddSystemImportsFn, typename WriteModuleFn>
bool CompileVectorShiftImmediate256Probe(FEXCore::Context::ContextImpl* Impl, FEXCore::Core::InternalThreadState* Thread,
                                         const std::string& Prefix, AddSystemImportsFn&& AddSystemImports,
                                         WriteModuleFn&& WriteModule) {
  using namespace FEXCore::IR;

  constexpr uint64_t GuestEntry = 0x1000;
  constexpr uint64_t ReturnRIP = GuestEntry + 0x10;
  constexpr uint64_t StatePointer = 0x1000;
  constexpr size_t FrameSize = sizeof(FEXCore::Core::CpuStateFrame);
  constexpr uint32_t SourceOffset = offsetof(FEXCore::Core::CPUState, mm[0]);
  constexpr uint32_t OutputBase = offsetof(FEXCore::Core::CPUState, avx_high);
  constexpr size_t OutputLaneCount = VectorShiftImmediate256Cases.size() * 2;
  constexpr std::array<uint32_t, OutputLaneCount> OutputOffsets = [] {
    std::array<uint32_t, OutputLaneCount> Offsets {};
    for (size_t Index = 0; Index < Offsets.size(); ++Index) {
      Offsets[Index] = OutputBase + static_cast<uint32_t>(Index * sizeof(uint64_t));
    }
    return Offsets;
  }();

  if (StatePointer + FrameSize > 64 * 1024 || SourceOffset + 64 > sizeof(FEXCore::Core::CPUState) ||
      OutputBase + OutputLaneCount * sizeof(uint64_t) > OutputBase + sizeof(FEXCore::Core::CPUState::avx_high)) {
    std::fprintf(stderr, "synthetic i256 shift layout does not fit the probe memory/state ranges\n");
    return false;
  }

  IR::OpDispatchBuilder Emitter {Impl, Thread};
  Emitter.ResetWorkingList();
  auto IRHeader = Emitter._IRHeader(Emitter.Invalid(), GuestEntry, 0, 0, 0);
  auto Block = Emitter.CreateCodeNode(true, 0);
  IRHeader.first->Blocks = Emitter.WrapNode(Block);
  Emitter.SetCurrentCodeBlock(Block);

  // Snapshot each input vector before writing any result. The probe outputs
  // reuse the CPUState mm area, so all loads must precede those stores.
  std::array<IR::Ref, VectorShiftImmediate256Cases.size()> Inputs {};
  for (IR::Ref& Input : Inputs) {
    auto Low = Emitter._AllocateFPR(OpSize::i256Bit, OpSize::i256Bit);
    auto High = Emitter._AllocateFPR(OpSize::i256Bit, OpSize::i256Bit);
    Emitter._LoadContextPair(OpSize::i256Bit, RegClass::FPR, SourceOffset, Low.Node, High.Node);
    Input = Low.Node;
  }

  for (size_t Index = 0; Index < VectorShiftImmediate256Cases.size(); ++Index) {
    const auto& Test = VectorShiftImmediate256Cases[Index];
    IR::Ref Result;
    switch (Test.Kind) {
    case VectorShiftProbeKind::Left: Result = Emitter._VShlI(OpSize::i256Bit, Test.LaneSize, Inputs[Index], Test.Shift); break;
    case VectorShiftProbeKind::LogicalRight:
      Result = Emitter._VUShrI(OpSize::i256Bit, Test.LaneSize, Inputs[Index], Test.Shift);
      break;
    case VectorShiftProbeKind::ArithmeticRight:
      Result = Emitter._VSShrI(OpSize::i256Bit, Test.LaneSize, Inputs[Index], Test.Shift);
      break;
    }

    const uint32_t LaneCount = 256 / OpSizeAsBits(Test.LaneSize);
    const auto LowLane = Emitter._VExtractToGPR(OpSize::i256Bit, Test.LaneSize, Result, 0);
    const auto HighLane = Emitter._VExtractToGPR(OpSize::i256Bit, Test.LaneSize, Result, LaneCount - 1);
    Emitter._StoreContext(OpSize::i64Bit, RegClass::GPR, LowLane.Node, OutputOffsets[Index * 2]);
    Emitter._StoreContext(OpSize::i64Bit, RegClass::GPR, HighLane.Node, OutputOffsets[Index * 2 + 1]);
  }
  Emitter._ExitFunction(OpSize::i64Bit, Emitter.Constant(static_cast<int64_t>(ReturnRIP)), BranchHint::None, Emitter.Invalid(),
                        Emitter.Invalid());

  Thread->PassManager->Run(&Emitter);
  const IRListView IR = Emitter.ViewIR();
  if (!IR.PostRA() || IR.GetHeader()->BlockCount != 1) {
    std::fprintf(stderr, "synthetic i256 shift IR did not reach postRA state\n");
    return false;
  }

  std::array<size_t, VectorShiftImmediate256Cases.size()> Observed {};
  size_t ShiftCount = 0;
  for (auto [BlockNode, BlockHeader] : IR.GetBlocks()) {
    (void)BlockHeader;
    for (auto [CodeNode, Op] : IR.GetCode(BlockNode)) {
      if (Op->Op != IROps::OP_VSHLI && Op->Op != IROps::OP_VUSHRI && Op->Op != IROps::OP_VSSHRI) {
        continue;
      }

      VectorShiftProbeKind Kind;
      uint8_t Shift;
      if (Op->Op == IROps::OP_VSHLI) {
        Kind = VectorShiftProbeKind::Left;
        Shift = IR.GetOp<IROp_VShlI>(CodeNode)->BitShift;
      } else if (Op->Op == IROps::OP_VUSHRI) {
        Kind = VectorShiftProbeKind::LogicalRight;
        Shift = IR.GetOp<IROp_VUShrI>(CodeNode)->BitShift;
      } else {
        Kind = VectorShiftProbeKind::ArithmeticRight;
        Shift = IR.GetOp<IROp_VSShrI>(CodeNode)->BitShift;
      }

      if (Op->Size != OpSize::i256Bit) {
        std::fprintf(stderr, "synthetic shift probe observed a non-i256 shift operation\n");
        return false;
      }
      const auto Case = std::find_if(VectorShiftImmediate256Cases.begin(), VectorShiftImmediate256Cases.end(), [&](const auto& Test) {
        return Test.Kind == Kind && Test.LaneSize == Op->ElementSize && Test.Shift == Shift;
      });
      if (Case == VectorShiftImmediate256Cases.end()) {
        std::fprintf(stderr, "synthetic shift probe observed an unexpected kind/lane/count tuple\n");
        return false;
      }
      ++Observed[static_cast<size_t>(Case - VectorShiftImmediate256Cases.begin())];
      ++ShiftCount;
    }
  }
  if (ShiftCount != VectorShiftImmediate256Cases.size() ||
      !std::all_of(Observed.begin(), Observed.end(), [](size_t Count) { return Count == 1; })) {
    std::fprintf(stderr, "synthetic i256 shift probe emitted %zu of %zu requested operations\n", ShiftCount,
                 VectorShiftImmediate256Cases.size());
    return false;
  }

  CodeEmitter::ModuleBuilder Builder;
  const auto SystemImports = AddSystemImports(Builder, IR, 1);
  if (!SystemImports) {
    return false;
  }
  const auto Compilation = FEXCore::CPU::CompileWasm64IR(IR, GuestEntry, false, std::nullopt, *SystemImports);
  if (!WriteModule(Builder, Prefix + ".wasm", Compilation)) {
    std::fprintf(stderr, "could not write synthetic i256 shift module\n");
    return false;
  }

  std::ofstream Manifest {Prefix + ".json"};
  Manifest << "{\n"
           << "  \"kind\": \"synthetic-vector-shift-immediate-256\",\n"
           << "  \"normal_x86_frontend_path\": false,\n"
           << "  \"frame_size\": " << FrameSize << ",\n"
           << "  \"state_pointer\": " << StatePointer << ",\n"
           << "  \"return_rip\": \"0x" << std::hex << ReturnRIP << "\",\n"
           << "  \"rip_offset\": " << std::dec << offsetof(FEXCore::Core::CpuStateFrame, State.rip) << ",\n"
           << "  \"dispatch_budget_offset\": " << offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget) << ",\n"
           << "  \"source_offset\": " << SourceOffset << ",\n"
           << "  \"cases\": [\n";
  for (size_t Index = 0; Index < VectorShiftImmediate256Cases.size(); ++Index) {
    const auto& Test = VectorShiftImmediate256Cases[Index];
    const char* Kind = Test.Kind == VectorShiftProbeKind::Left ? "left" :
                       Test.Kind == VectorShiftProbeKind::LogicalRight ? "logical-right" : "arithmetic-right";
    Manifest << "    {\"kind\": \"" << Kind << "\", \"name\": \"" << Test.Name << "\", \"lane_bytes\": "
             << static_cast<uint32_t>(static_cast<uint8_t>(Test.LaneSize)) << ", \"shift\": " << static_cast<uint32_t>(Test.Shift)
             << ", \"low_output\": " << OutputOffsets[Index * 2] << ", \"high_output\": " << OutputOffsets[Index * 2 + 1] << "}"
             << (Index + 1 == VectorShiftImmediate256Cases.size() ? "\n" : ",\n");
  }
  Manifest << "  ]\n}\n";
  return Manifest.good();
}
} // namespace FEXCore::CPU::Wasm64::Probe
