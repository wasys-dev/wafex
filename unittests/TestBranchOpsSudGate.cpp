// SPDX-License-Identifier: MIT
// Host unit test executing the exact Wasm instruction sequence emitted by
// EmitFastSyscallSudGate (shared with BranchOps.cpp x86-64 inline fast
// syscall paths) against live WasmFastSyscallContext structs.
#include "Interface/Core/JIT/FastSyscallGate.h"

#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using FEXCore::CPU::WasmFastSyscallContext;
using FEXCore::CPU::Wasm64::EmitFastSyscallSudGate;

namespace {

void RequireTrue(bool Cond, const char* Msg) {
  if (!Cond) {
    std::fprintf(stderr, "FAIL: %s\n", Msg);
    std::abort();
  }
}

static_assert(offsetof(WasmFastSyscallContext, SudEnabledPtr) == 0);
static_assert(offsetof(WasmFastSyscallContext, FdModeTable) == 24);
static_assert(offsetof(WasmFastSyscallContext, FastFlags) == 80);

struct InterpreterBuilder {
  static constexpr uint32_t kFastCtxLocal = 0;
  static constexpr uint32_t kScratchLocal = 1;

  uint64_t Locals[2] {};
  std::vector<uint64_t> Stack;
  bool Missed {false};
  int Loads64 {0};
  int Loads32 {0};

  void LocalGet(uint32_t Idx) {
    RequireTrue(Idx < 2, "Idx < 2");
    Stack.push_back(Locals[Idx]);
  }
  void LocalTee(uint32_t Idx) {
    RequireTrue(Idx < 2 && !Stack.empty(), "LocalTee");
    Locals[Idx] = Stack.back();
  }
  void I64Eqz() {
    RequireTrue(!Stack.empty(), "Stack non-empty");
    Stack.back() = (Stack.back() == 0) ? 1 : 0;
  }
  bool I64Load(uint32_t Offset) {
    RequireTrue(!Stack.empty(), "Stack non-empty");
    const uint64_t Base = Stack.back();
    Stack.pop_back();
    if (Missed) {
      Stack.push_back(0);
      return true;
    }
    RequireTrue(Base != 0, "null i64.load in EmitFastSyscallSudGate");
    uint64_t Val = 0;
    std::memcpy(&Val, reinterpret_cast<const void*>(static_cast<uintptr_t>(Base + Offset)), sizeof(Val));
    Stack.push_back(Val);
    ++Loads64;
    return true;
  }
  bool I32Load(uint32_t Offset) {
    RequireTrue(!Stack.empty(), "Stack non-empty");
    const uint64_t Base = Stack.back();
    Stack.pop_back();
    if (Missed) {
      Stack.push_back(0);
      return true;
    }
    RequireTrue(Base != 0, "null i32.load in EmitFastSyscallSudGate");
    uint32_t Val = 0;
    std::memcpy(&Val, reinterpret_cast<const void*>(static_cast<uintptr_t>(Base + Offset)), sizeof(Val));
    Stack.push_back(Val);
    ++Loads32;
    return true;
  }
  void BranchIf(const char* /*Msg*/) {
    RequireTrue(!Stack.empty(), "Stack non-empty");
    const uint64_t Cond = Stack.back();
    Stack.pop_back();
    if (Cond != 0) {
      Missed = true;
    }
  }
};

bool RunSudGate(const WasmFastSyscallContext* Ctx, int* OutLoads64 = nullptr, int* OutLoads32 = nullptr) {
  InterpreterBuilder B {};
  B.Locals[InterpreterBuilder::kFastCtxLocal] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Ctx));
  B.Locals[InterpreterBuilder::kScratchLocal] = 0xDEADBEEFDEADBEEFULL;
  EmitFastSyscallSudGate(
      B,
      InterpreterBuilder::kFastCtxLocal,
      InterpreterBuilder::kScratchLocal,
      [](bool Ok, const char* /*Msg*/) { RequireTrue(Ok, "RequireCheck"); },
      [&](const char* Msg) { B.BranchIf(Msg); });
  RequireTrue(B.Stack.empty(), "Stack empty after gate");
  if (OutLoads64) *OutLoads64 = B.Loads64;
  if (OutLoads32) *OutLoads32 = B.Loads32;
  return !B.Missed; // true => inline fast syscall allowed; false => must fall back
}

} // namespace

int main() {
  std::atomic<uint32_t> SudFlag {0};
  std::atomic<uint32_t> FdTable[1] {};

  // 1. Null SudEnabledPtr must miss without attempting i32.load(0).
  {
    WasmFastSyscallContext Ctx {};
    Ctx.SudEnabledPtr = nullptr;
    Ctx.FdModeTable = FdTable;
    Ctx.FastFlags = WasmFastSyscallContext::FlagSingleThreadedNoCustomSig |
                    WasmFastSyscallContext::FlagSingleThreadedNoSharedMap;
    int L64 = 0, L32 = 0;
    RequireTrue(!RunSudGate(&Ctx, &L64, &L32), "Expected SUD miss");
    RequireTrue(L64 == 1 && L32 == 0, "Expected 1 load64 and 0 load32");
  }

  // 2. Active SUD (*SudEnabledPtr == 1) MUST miss even when FastFlags are all set.
  {
    SudFlag.store(1, std::memory_order_release);
    WasmFastSyscallContext Ctx {};
    Ctx.SudEnabledPtr = &SudFlag;
    Ctx.FdModeTable = FdTable;
    Ctx.FastFlags = WasmFastSyscallContext::FlagSingleThreadedNoCustomSig |
                    WasmFastSyscallContext::FlagSingleThreadedNoSharedMap;
    int L64 = 0, L32 = 0;
    RequireTrue(!RunSudGate(&Ctx, &L64, &L32), "Expected SUD miss");
    RequireTrue(L64 == 1 && L32 == 1, "Expected 1 load64 and 1 load32");
  }

  // 3. Disabled SUD (*SudEnabledPtr == 0) allows inline fast syscall.
  {
    SudFlag.store(0, std::memory_order_release);
    WasmFastSyscallContext Ctx {};
    Ctx.SudEnabledPtr = &SudFlag;
    Ctx.FdModeTable = FdTable;
    Ctx.FastFlags = WasmFastSyscallContext::FlagSingleThreadedNoCustomSig;
    int L64 = 0, L32 = 0;
    RequireTrue(RunSudGate(&Ctx, &L64, &L32), "Expected SUD allow");
    RequireTrue(L64 == 1 && L32 == 1, "Expected 1 load64 and 1 load32");
  }

  // 4. Dynamic toggle 0 -> 1 -> 0 takes effect immediately without rebuilding Ctx.
  {
    WasmFastSyscallContext Ctx {};
    Ctx.SudEnabledPtr = &SudFlag;
    Ctx.FastFlags = WasmFastSyscallContext::FlagSingleThreadedNoCustomSig;
    SudFlag.store(0, std::memory_order_release);
    RequireTrue(RunSudGate(&Ctx), "Expected SUD allow on toggle");
    SudFlag.store(1, std::memory_order_release);
    RequireTrue(!RunSudGate(&Ctx), "Expected SUD miss on toggle");
    SudFlag.store(0, std::memory_order_release);
    RequireTrue(RunSudGate(&Ctx), "Expected SUD allow on toggle");
  }

  std::printf("BRANCH_OPS_SUD_GATE_TEST_PASS cases=4\n");
  return 0;
}
