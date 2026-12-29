// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SignalFrame64.h"
#include "Tools/LinuxEmulation/SignalFrameValidation.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <ArchHelpers/UContext.h>
#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <signal.h>

namespace {
constexpr std::size_t SignalFrameScratchSize = 4096;

constexpr std::size_t MaxAlignmentPadding =
  (alignof(uint64_t) - 1) + (alignof(FEXCore::x86_64::xstate) - 1) + (alignof(siginfo_t) - 1) + (alignof(FEXCore::x86_64::ucontext_t) - 1);
constexpr std::size_t MaxSignalFrameSize =
  128 + 2 * sizeof(uint64_t) + sizeof(FEXCore::x86_64::xstate) + sizeof(siginfo_t) + sizeof(FEXCore::x86_64::ucontext_t) + MaxAlignmentPadding;
static_assert(MaxSignalFrameSize <= SignalFrameScratchSize, "The x86-64 signal frame layout no longer fits the fixed Wasm scratch buffer");
static_assert(sizeof(FEXCore::x86_64::xstate) == 840);
static_assert(offsetof(FEXCore::x86_64::xstate, magic2) == 832);

bool GetOffset(uint64_t Address, std::size_t Size, uint64_t FrameStart, std::size_t FrameSize, std::size_t& Offset) noexcept {
  if (Address < FrameStart) {
    return false;
  }

  const uint64_t Offset64 = Address - FrameStart;
  if (Offset64 > FrameSize || Size > FrameSize - static_cast<std::size_t>(Offset64)) {
    return false;
  }

  Offset = static_cast<std::size_t>(Offset64);
  return true;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY int WafexCommitSignalFrame64(
  FEXCore::Core::CpuStateFrame* Frame, const FEX::HLE::WasmSignalFrame64Layout* Layout, const void* UContext, std::size_t UContextSize,
  const void* SigInfo, std::size_t SigInfoSize, const void* FPState, std::size_t FPStateSize) noexcept {
  if (Frame == nullptr || Layout == nullptr || UContext == nullptr || SigInfo == nullptr || FPState == nullptr ||
      Layout->FrameStart == 0 || Layout->OriginalGuestSP < 128 || Layout->FrameStart < Layout->GuestStackLowerBound ||
      Layout->FrameEnd < Layout->FrameStart ||
      Layout->FrameEnd > Layout->OriginalGuestSP - 128 || Layout->RestorerLocation != Layout->FrameStart ||
      Layout->HostStackLocation > UINT64_MAX - sizeof(uint64_t) || Layout->HostStackLocation + sizeof(uint64_t) != Layout->FrameEnd) {
    return EFAULT;
  }

  const uint64_t FrameSize64 = Layout->FrameEnd - Layout->FrameStart;
  if (FrameSize64 > SignalFrameScratchSize || FrameSize64 > SIZE_MAX || Layout->FrameStart > UINTPTR_MAX) {
    return EOVERFLOW;
  }
  const auto FrameSize = static_cast<std::size_t>(FrameSize64);

  std::size_t RestorerOffset {};
  std::size_t UContextOffset {};
  std::size_t SigInfoOffset {};
  std::size_t FPStateOffset {};
  std::size_t HostStackOffset {};
  if (!GetOffset(Layout->RestorerLocation, sizeof(uint64_t), Layout->FrameStart, FrameSize, RestorerOffset) ||
      !GetOffset(Layout->UContextLocation, UContextSize, Layout->FrameStart, FrameSize, UContextOffset) ||
      !GetOffset(Layout->SigInfoLocation, SigInfoSize, Layout->FrameStart, FrameSize, SigInfoOffset) ||
      !GetOffset(Layout->FPStateLocation, FPStateSize, Layout->FrameStart, FrameSize, FPStateOffset) ||
      !GetOffset(Layout->HostStackLocation, sizeof(uint64_t), Layout->FrameStart, FrameSize, HostStackOffset) ||
      !FEX::HLE::ValidateSignalFrame64RegionsDisjoint(RestorerOffset, UContextOffset, UContextSize,
                                                      SigInfoOffset, SigInfoSize, FPStateOffset, FPStateSize,
                                                      HostStackOffset)) {
    return EFAULT;
  }

  alignas(64) std::array<std::byte, SignalFrameScratchSize> Scratch {};
  std::memcpy(Scratch.data() + RestorerOffset, &Layout->RestorerValue, sizeof(Layout->RestorerValue));
  std::memcpy(Scratch.data() + UContextOffset, UContext, UContextSize);
  std::memcpy(Scratch.data() + SigInfoOffset, SigInfo, SigInfoSize);
  std::memcpy(Scratch.data() + FPStateOffset, FPState, FPStateSize);
  if (FPStateSize == sizeof(FEXCore::x86_64::xstate)) {
    FEXCore::x86_64::xstate XState {};
    std::memcpy(&XState, Scratch.data() + FPStateOffset, sizeof(XState));

    constexpr uint64_t XFeatures = FEXCore::x86_64::fpx_sw_bytes::FEATURE_FP |
                                   FEXCore::x86_64::fpx_sw_bytes::FEATURE_SSE |
                                   FEXCore::x86_64::fpx_sw_bytes::FEATURE_YMM;
    auto& SoftwareBytes = XState.fpstate.sw_reserved;
    SoftwareBytes.magic1 = FEXCore::x86_64::fpx_sw_bytes::FP_XSTATE_MAGIC_1;
    SoftwareBytes.extended_size = offsetof(FEXCore::x86_64::xstate, magic2) + sizeof(uint32_t);
    SoftwareBytes.xfeatures = XFeatures;
    SoftwareBytes.xstate_size = offsetof(FEXCore::x86_64::xstate, magic2);
    std::memset(SoftwareBytes.padding, 0, sizeof(SoftwareBytes.padding));

    XState.xstate_hdr.xfeatures = XFeatures;
    std::memset(XState.xstate_hdr.reserved1, 0, sizeof(XState.xstate_hdr.reserved1));
    std::memset(XState.xstate_hdr.reserved2, 0, sizeof(XState.xstate_hdr.reserved2));
    XState.magic2.pad = FEXCore::x86_64::fpx_sw_bytes::FP_XSTATE_MAGIC_2;
    XState.magic2.magic = 0;

    std::memcpy(Scratch.data() + FPStateOffset, &XState, sizeof(XState));
  }
  constexpr uint64_t EmptyHostStackSlot = 0;
  std::memcpy(Scratch.data() + HostStackOffset, &EmptyHostStackSlot, sizeof(EmptyHostStackSlot));

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(Layout->FrameStart)), Scratch.data(), FrameSize);
}
