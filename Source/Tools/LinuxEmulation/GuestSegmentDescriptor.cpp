// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSegmentDescriptor.h"

#include "Interface/Core/X86Tables/X86Tables.h"
#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/LogManager.h>

#include <bit>
#include <cstdint>
#include <cstring>
#include <signal.h>
#include <type_traits>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm segment descriptors require a 64-bit host pointer");
static_assert(sizeof(FEXCore::Core::CPUState::gdt_segment) == sizeof(std::uint64_t));
static_assert(std::is_trivially_copyable_v<FEXCore::Core::CPUState::gdt_segment>);
static_assert(std::endian::native == std::endian::little, "x86 segment descriptors are little-endian");

namespace {
constexpr std::uint16_t SelectorMask = 0xfffc;
constexpr auto GeneralProtectionTrap = FEXCore::X86State::X86_TRAPNO_GP;
constexpr auto SegmentNotPresentTrap = FEXCore::X86State::X86_TRAPNO_NP;
constexpr auto StackSegmentFaultTrap = FEXCore::X86State::X86_TRAPNO_SS;
constexpr std::uint32_t MaximumLDTDescriptorCount = 8192;
constexpr std::uint64_t DescriptorCodeDataBit = 1ULL << 44;
constexpr std::uint64_t DescriptorPresentBit = 1ULL << 47;

bool IsSupportedSegmentRegister(std::uint32_t SegmentReg) noexcept {
  using FEXCore::X86Tables::DecodeFlags::FLAG_CS_PREFIX;
  using FEXCore::X86Tables::DecodeFlags::FLAG_DS_PREFIX;
  using FEXCore::X86Tables::DecodeFlags::FLAG_ES_PREFIX;
  using FEXCore::X86Tables::DecodeFlags::FLAG_FS_PREFIX;
  using FEXCore::X86Tables::DecodeFlags::FLAG_GS_PREFIX;
  using FEXCore::X86Tables::DecodeFlags::FLAG_SS_PREFIX;
  return SegmentReg == FLAG_ES_PREFIX || SegmentReg == FLAG_CS_PREFIX || SegmentReg == FLAG_SS_PREFIX || SegmentReg == FLAG_DS_PREFIX ||
         SegmentReg == FLAG_FS_PREFIX || SegmentReg == FLAG_GS_PREFIX;
}

void RecordGeneralProtectionFault(FEXCore::Core::CpuStateFrame* Frame, std::uint16_t Selector) noexcept {
  Frame->SynchronousFaultData = {};
  auto& Fault = Frame->SynchronousFaultData;
  Fault.FaultToTopAndGeneratedException = true;
  Fault.Signal = SIGSEGV;
  Fault.TrapNo = static_cast<std::uint8_t>(GeneralProtectionTrap);
  Fault.si_code = SI_KERNEL;
  Fault.err_code = Selector & SelectorMask;
  Frame->WasmMemoryFaultAddress = 0;
}

void RecordSegmentNotPresentFault(FEXCore::Core::CpuStateFrame* Frame, std::uint16_t Selector, bool IsStackSegment) noexcept {
  Frame->SynchronousFaultData = {};
  auto& Fault = Frame->SynchronousFaultData;
  Fault.FaultToTopAndGeneratedException = true;
  Fault.Signal = SIGBUS;
  Fault.TrapNo = static_cast<std::uint8_t>(IsStackSegment ? StackSegmentFaultTrap : SegmentNotPresentTrap);
  Fault.si_code = SI_KERNEL;
  Fault.err_code = Selector & SelectorMask;
  Frame->WasmMemoryFaultAddress = 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexLoadSegmentDescriptor(FEXCore::Core::CpuStateFrame* Frame,
                                                                               std::uint64_t SelectorValue,
                                                                               std::uint32_t SegmentReg) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("Wasm segment-descriptor import received a null frame");
  }

  const auto Selector = static_cast<std::uint16_t>(SelectorValue);
  if (!IsSupportedSegmentRegister(SegmentReg)) {
    RecordGeneralProtectionFault(Frame, Selector);
    return 0;
  }

  // A null selector clears an ordinary data segment without reading descriptor 0.
  // CS and SS cannot be loaded from a null selector.
  if ((Selector & SelectorMask) == 0) {
    if (SegmentReg == FEXCore::X86Tables::DecodeFlags::FLAG_CS_PREFIX ||
        SegmentReg == FEXCore::X86Tables::DecodeFlags::FLAG_SS_PREFIX) {
      RecordGeneralProtectionFault(Frame, Selector);
    }
    return 0;
  }

  const std::uint32_t TableIndex = (Selector >> 2) & 1;
  const std::uint32_t DescriptorIndex = Selector >> 3;
  const auto* Table = Frame->State.segment_arrays[TableIndex];
  if (TableIndex == FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT) {
    if (DescriptorIndex >= 32) {
      RecordGeneralProtectionFault(Frame, Selector);
      return 0;
    }
  } else {
    auto* const ThreadObject = Frame->Thread == nullptr ? nullptr : FEX::HLE::ThreadManager::GetStateObjectFromCPUState(Frame);
    if (ThreadObject == nullptr || ThreadObject->ldt_entries == nullptr || ThreadObject->ldt_entry_count == 0 ||
        ThreadObject->ldt_entry_count > MaximumLDTDescriptorCount || DescriptorIndex >= ThreadObject->ldt_entry_count ||
        Table != ThreadObject->ldt_entries) {
      RecordGeneralProtectionFault(Frame, Selector);
      return 0;
    }
    // CPUState's initial LDT slot aliases the GDT as a bootstrap fallback.
    // Only the owning thread's real LDT allocation may be read as an LDT.
    Table = ThreadObject->ldt_entries;
  }

  if (Table == nullptr) {
    RecordGeneralProtectionFault(Frame, Selector);
    return 0;
  }

  // These are FEX-owned host descriptor tables stored inside CpuState, not
  // guest virtual addresses. Only this bounded read may access them.
  std::uint64_t RawDescriptor {};
  std::memcpy(&RawDescriptor, &Table[DescriptorIndex], sizeof(RawDescriptor));
  if ((RawDescriptor & DescriptorCodeDataBit) == 0) {
    // MOV into a segment register cannot load a system descriptor. In
    // particular, Linux's all-zero cleared entry faults as #GP, not #NP.
    RecordGeneralProtectionFault(Frame, Selector);
    return 0;
  }
  if ((RawDescriptor & DescriptorPresentBit) == 0) {
    RecordSegmentNotPresentFault(Frame, Selector, SegmentReg == FEXCore::X86Tables::DecodeFlags::FLAG_SS_PREFIX);
    return 0;
  }
  return RawDescriptor;
}
