// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestThreadSegments.h"

#include "LinuxSyscalls/ThreadManager.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <cstdint>

namespace FEX::HLE {
namespace {
  constexpr std::uint16_t User32CodeSelector = 0x23;
  constexpr std::uint16_t UserDataSelector = 0x2b;
  constexpr std::uint16_t User64CodeSelector = 0x33;

  void InitializeFlatDescriptor(FEXCore::Core::CPUState::gdt_segment& Descriptor, std::uint8_t Type, bool LongMode, bool Default32Bit) {
    Descriptor = {};
    FEXCore::Core::CPUState::SetGDTBase(&Descriptor, 0);
    FEXCore::Core::CPUState::SetGDTLimit(&Descriptor, 0xF'FFFFU);
    Descriptor.Type = Type;
    Descriptor.S = 1;
    Descriptor.DPL = 3;
    Descriptor.P = 1;
    Descriptor.L = LongMode;
    Descriptor.D = Default32Bit;
    Descriptor.G = 1;
  }

  std::uint32_t SegmentBase(FEXCore::Core::CPUState& State, std::uint16_t Selector) {
    return FEXCore::Core::CPUState::CalculateGDTBase(*FEXCore::Core::CPUState::GetSegmentFromIndex(State, Selector));
  }

  const FEXCore::Core::CPUState::gdt_segment* GetOwnedDescriptor(FEXCore::Core::CpuStateFrame* Frame, ThreadStateObject* Thread,
                                                                  std::uint16_t Selector) {
    if ((Selector & 0xfffc) == 0) {
      return nullptr;
    }

    const size_t Index = Selector >> 3;
    if ((Selector & 4) == 0) {
      if (Index >= 32 ||
          Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_GDT] != &Thread->gdt[0]) {
        return nullptr;
      }
      return &Thread->gdt[Index];
    }

    if (Thread->ldt_entries == nullptr || Thread->ldt_entry_count == 0 || Index >= Thread->ldt_entry_count ||
        Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] != Thread->ldt_entries) {
      return nullptr;
    }
    return &Thread->ldt_entries[Index];
  }

  bool IsValidLongModeStackSelector(FEXCore::Core::CpuStateFrame* Frame, ThreadStateObject* Thread, std::uint16_t Selector) {
    const auto* Descriptor = GetOwnedDescriptor(Frame, Thread, Selector);
    if (Descriptor == nullptr) {
      return false;
    }

    // Match Linux force_valid_ss(): user DPL, code/data descriptor, present,
    // and writable data (normal or expand-down). L, D, and G do not affect
    // this long-mode SS validity check.
    return Descriptor->S == 1 && Descriptor->DPL == 3 && Descriptor->P == 1 && (Descriptor->Type & 0xA) == 0x2;
  }
} // namespace

void FEXWasmInitializeThreadSegments(FEXCore::Core::CpuStateFrame* Frame, ThreadStateObject* Thread, bool HasInheritedThread, bool Is64BitMode) {
  LOGMAN_THROW_A_FMT(Frame != nullptr && Thread != nullptr, "Guest segment initialization requires a frame and owning thread");

  if (HasInheritedThread) {
    // ThreadManager has copied this allocation for the new owner. The CPUState
    // initially points the LDT slot at its bootstrap GDT, so bind only the
    // valid copied LDT and leave all inherited descriptors and caches intact.
    if (Thread->ldt_entries != nullptr && Thread->ldt_entry_count != 0) {
      Frame->State.segment_arrays[FEXCore::Core::CPUState::SEGMENT_ARRAY_INDEX_LDT] = Thread->ldt_entries;
    }
    return;
  }

  auto& GDT = Thread->gdt;
  // Linux x86 user GDT layout: user32 code, flat user data, user64 code.
  // Type includes the accessed bit because these descriptors are already
  // loaded into the initial architectural segment state.
  InitializeFlatDescriptor(GDT[4], 0xB, false, true);
  InitializeFlatDescriptor(GDT[5], 0x3, false, true);
  InitializeFlatDescriptor(GDT[6], 0xB, true, false);

  auto& State = Frame->State;
  State.cs_idx = Is64BitMode ? User64CodeSelector : User32CodeSelector;
  State.ss_idx = UserDataSelector;
  State.ds_idx = Is64BitMode ? 0 : UserDataSelector;
  State.es_idx = Is64BitMode ? 0 : UserDataSelector;

  State.cs_cached = SegmentBase(State, State.cs_idx);
  State.ss_cached = SegmentBase(State, State.ss_idx);
  State.ds_cached = SegmentBase(State, State.ds_idx);
  State.es_cached = SegmentBase(State, State.es_idx);
  // FS/GS selectors and cached bases are deliberately retained from the
  // initial CPUState so TLS setup remains owned by its existing path.
}

void FEXWasmSetSignalEntrySegments(FEXCore::Core::CpuStateFrame* Frame, ThreadStateObject* Thread, bool Is64BitMode) {
  LOGMAN_THROW_A_FMT(Frame != nullptr && Thread != nullptr, "Guest signal segment setup requires a frame and owning thread");

  auto& State = Frame->State;
  if (Is64BitMode) {
    // Linux starts x86-64 handlers in the 64-bit user code segment and keeps
    // a valid interrupted SS, replacing invalid values with __USER_DS.
    State.cs_idx = User64CodeSelector;
    if (!IsValidLongModeStackSelector(Frame, Thread, State.ss_idx)) {
      State.ss_idx = UserDataSelector;
    }
    State.cs_cached = SegmentBase(State, State.cs_idx);
    State.ss_cached = SegmentBase(State, State.ss_idx);
    return;
  }

  // ia32_setup_frame/ia32_setup_rt_frame install the 32-bit user CS and flat
  // data selector for SS, DS, and ES. Keep the independent FS/GS TLS state.
  State.cs_idx = User32CodeSelector;
  State.ss_idx = UserDataSelector;
  State.ds_idx = UserDataSelector;
  State.es_idx = UserDataSelector;
  State.cs_cached = SegmentBase(State, State.cs_idx);
  State.ss_cached = SegmentBase(State, State.ss_idx);
  State.ds_cached = SegmentBase(State, State.ds_idx);
  State.es_cached = SegmentBase(State, State.es_idx);
}

bool FEXWasmIsCompat32CodeSelector(std::uint16_t CodeSelector) noexcept {
  // Match GDT index 4 (TI=0, index=4 -> 0x20..0x23) and exclude LDT (TI=1).
  return (CodeSelector & 0xfffcU) == (User32CodeSelector & 0xfffcU);
}

bool FEXWasmIs64BitCodeSegment(const FEXCore::Core::CpuStateFrame* Frame, bool ProcessIs64Bit) noexcept {
  if (!ProcessIs64Bit || Frame == nullptr) {
    return ProcessIs64Bit;
  }
  return !FEXWasmIsCompat32CodeSelector(Frame->State.cs_idx);
}
} // namespace FEX::HLE
