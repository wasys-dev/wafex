// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/CodeValidation.h"

#include "Interface/Core/Helpers/InstructionFetch.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <csignal>
#include <cstdint>
#include <limits>

namespace {
constexpr std::uint32_t MaximumCodeValidationLength = 16;

void RequireActiveFrame(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->Thread->CurrentFrame != Frame) {
    __builtin_trap();
  }
}

void ClearFault(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  Frame->SynchronousFaultData = {};
  Frame->WasmMemoryFaultAddress = 0;
}

void RecordInstructionFetchFault(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address) noexcept {
  Frame->SynchronousFaultData = {};
  auto& Fault = Frame->SynchronousFaultData;
  Fault.FaultToTopAndGeneratedException = true;
  Fault.Signal = SIGSEGV;
  Fault.TrapNo = FEXCore::X86State::X86_TRAPNO_PF;
  Fault.si_code = SEGV_MAPERR;
  // User-mode instruction fetch: U/S=1 and I/D=1. SignalFault later
  // classifies mapped non-executable VMAs and adds the protection bit.
  Fault.err_code = static_cast<std::uint16_t>(FEXCore::X86State::X86_PF_USER | FEXCore::X86State::X86_PF_INSTR);
  Frame->WasmMemoryFaultAddress = Address;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexValidateCodeBytes(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::uint64_t ExpectedLow, std::uint64_t ExpectedHigh, std::uint32_t Length) {
  RequireActiveFrame(Frame);
  if (Length == 0 || Length > MaximumCodeValidationLength) {
    __builtin_trap();
  }

  ClearFault(Frame);
  if (static_cast<std::uint64_t>(Length - 1) > std::numeric_limits<std::uint64_t>::max() - Address) {
    RecordInstructionFetchFault(Frame, Address);
    return 0;
  }
  std::array<std::uint8_t, MaximumCodeValidationLength> CurrentBytes {};
  std::uint64_t FaultAddress = Address;
  if (!FEXCore::CPU::Wasm64ReadGuestInstructionBytes(Frame->Thread, Address, CurrentBytes.data(), Length, &FaultAddress)) {
    RecordInstructionFetchFault(Frame, FaultAddress);
    return 0;
  }

  for (std::uint32_t Index = 0; Index < Length; ++Index) {
    const std::uint64_t Expected = Index < 8 ? ExpectedLow : ExpectedHigh;
    const std::uint32_t Shift = (Index & 7) * 8;
    if (CurrentBytes[Index] != static_cast<std::uint8_t>(Expected >> Shift)) {
      return 1;
    }
  }
  return 0;
}
