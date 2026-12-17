// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SignalFrame32.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <ArchHelpers/UContext.h>
#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {
constexpr uint64_t GuestAddressLimit = uint64_t {1} << 32;
constexpr std::size_t LegacyFPUStatePrefixSize = 112;
static_assert(sizeof(FEXCore::x86::_libc_fpstate) == 624);
static_assert(offsetof(FEXCore::x86::xstate, xstate_hdr) == 624);
static_assert(offsetof(FEXCore::x86::xstate, ymmh) == 688);
static_assert(offsetof(FEXCore::x86::xstate, magic2) == 944);
static_assert(sizeof(FEXCore::x86::xstate) == 952);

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

extern "C" FEX_DEFAULT_VISIBILITY int
WafexCommitSignalFrame32(FEXCore::Core::CpuStateFrame* Frame, const FEX::HLE::WasmSignalFrame32Layout* Layout, const void* SignalFrame,
                           std::size_t SignalFrameSize, const void* FPState, std::size_t FPStateSize) noexcept {
  if (Frame == nullptr || Layout == nullptr || SignalFrame == nullptr || FPState == nullptr || Layout->FrameStart == 0 ||
      Layout->OriginalGuestSP > UINT32_MAX ||
      Layout->FrameStart > UINT32_MAX || Layout->FrameEnd < Layout->FrameStart || Layout->FrameEnd > Layout->OriginalGuestSP ||
      Layout->FrameEnd > GuestAddressLimit || Layout->FrameStart < Layout->GuestStackLowerBound || Layout->FPStateLocation > UINT32_MAX ||
      Layout->HostStackLocation > UINT32_MAX || Layout->HostStackLocation > UINT64_MAX - sizeof(uint64_t) ||
      Layout->HostStackLocation + sizeof(uint64_t) != Layout->FrameEnd || FPStateSize > GuestAddressLimit - Layout->FPStateLocation) {
    return EFAULT;
  }

  const uint64_t FrameSize64 = Layout->FrameEnd - Layout->FrameStart;
  if (FrameSize64 > FEX::HLE::WasmSignalFrame32ScratchSize || FrameSize64 > SIZE_MAX) {
    return EOVERFLOW;
  }
  const auto FrameSize = static_cast<std::size_t>(FrameSize64);

  std::size_t SignalFrameOffset {};
  std::size_t FPStateOffset {};
  std::size_t HostStackOffset {};
  if (!GetOffset(Layout->FrameStart, SignalFrameSize, Layout->FrameStart, FrameSize, SignalFrameOffset) ||
      !GetOffset(Layout->FPStateLocation, FPStateSize, Layout->FrameStart, FrameSize, FPStateOffset) ||
      !GetOffset(Layout->HostStackLocation, sizeof(uint64_t), Layout->FrameStart, FrameSize, HostStackOffset) ||
      Layout->FrameStart + SignalFrameSize > Layout->FPStateLocation || Layout->FPStateLocation + FPStateSize > Layout->HostStackLocation) {
    return EFAULT;
  }

  alignas(64) std::array<std::byte, FEX::HLE::WasmSignalFrame32ScratchSize> Scratch {};
  std::memcpy(Scratch.data() + SignalFrameOffset, SignalFrame, SignalFrameSize);
  std::memcpy(Scratch.data() + FPStateOffset, FPState, FPStateSize);
  if (FPStateSize == sizeof(FEXCore::x86::xstate)) {
    FEXCore::x86::xstate XState {};
    std::memcpy(&XState, Scratch.data() + FPStateOffset, sizeof(XState));

    constexpr uint64_t XFeatures = FEXCore::x86::fpx_sw_bytes::FEATURE_FP |
                                   FEXCore::x86::fpx_sw_bytes::FEATURE_SSE |
                                   FEXCore::x86::fpx_sw_bytes::FEATURE_YMM;
    auto& SoftwareBytes = XState.fpstate.sw_reserved;
    SoftwareBytes.magic1 = FEXCore::x86::fpx_sw_bytes::FP_XSTATE_MAGIC_1;
    SoftwareBytes.extended_size = offsetof(FEXCore::x86::xstate, magic2) + sizeof(uint32_t);
    SoftwareBytes.xfeatures = XFeatures;
    SoftwareBytes.xstate_size = offsetof(FEXCore::x86::xstate, magic2) - LegacyFPUStatePrefixSize;
    std::memset(SoftwareBytes.padding, 0, sizeof(SoftwareBytes.padding));

    XState.xstate_hdr.xfeatures = XFeatures;
    std::memset(XState.xstate_hdr.reserved1, 0, sizeof(XState.xstate_hdr.reserved1));
    std::memset(XState.xstate_hdr.reserved2, 0, sizeof(XState.xstate_hdr.reserved2));
    XState.magic2.pad = FEXCore::x86::fpx_sw_bytes::FP_XSTATE_MAGIC_2;
    XState.magic2.magic = 0;

    std::memcpy(Scratch.data() + FPStateOffset, &XState, sizeof(XState));
  }
  constexpr uint64_t EmptyHostStackSlot = 0;
  std::memcpy(Scratch.data() + HostStackOffset, &EmptyHostStackSlot, sizeof(EmptyHostStackSlot));

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(Layout->FrameStart)), Scratch.data(), FrameSize);
}
