// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SignalXStateReturn.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <ArchHelpers/UContext.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {
constexpr std::size_t LegacyFXStateSize = sizeof(FEXCore::x86_64::_libc_fpstate);
constexpr std::size_t XStateHeaderSize = sizeof(FEXCore::x86_64::xstate_header);
constexpr std::size_t YMMStateSize = sizeof(FEXCore::x86_64::ymmh_state);
constexpr std::size_t MinimumXStateSize = LegacyFXStateSize + XStateHeaderSize;
constexpr std::size_t MinimumYMMXStateSize = LegacyFXStateSize + XStateHeaderSize + YMMStateSize;
constexpr uint64_t FPFeature = FEXCore::x86_64::fpx_sw_bytes::FEATURE_FP;
constexpr uint64_t SSEFeature = FEXCore::x86_64::fpx_sw_bytes::FEATURE_SSE;
constexpr uint64_t YMMFeature = FEXCore::x86_64::fpx_sw_bytes::FEATURE_YMM;
constexpr uint32_t DefaultMXCSR = 0x1F80;

static_assert(LegacyFXStateSize == 512);
static_assert(XStateHeaderSize == 64);
static_assert(YMMStateSize == 256);
static_assert(offsetof(FEXCore::x86_64::xstate, magic2) == MinimumYMMXStateSize);
static_assert(offsetof(FEXCore::x86_64::xstate_header, reserved1) == sizeof(uint64_t));

constexpr std::size_t LegacyFPUStatePrefix32 = 112;
constexpr std::size_t LegacyFXStateSize32 = sizeof(FEXCore::x86::_libc_fpstate) - LegacyFPUStatePrefix32;
constexpr std::size_t LegacyStateSize32 = sizeof(FEXCore::x86::_libc_fpstate);
constexpr std::size_t XStateHeaderSize32 = sizeof(FEXCore::x86::xstate_header);
constexpr std::size_t YMMStateSize32 = sizeof(FEXCore::x86::ymmh_state);
constexpr std::size_t MinimumXStateSize32 = LegacyFXStateSize32 + XStateHeaderSize32;
constexpr std::size_t MinimumYMMXStateSize32 = MinimumXStateSize32 + YMMStateSize32;
constexpr uint64_t GuestAddressLimit32 = uint64_t {1} << 32;
constexpr uint64_t FPFeature32 = FEXCore::x86::fpx_sw_bytes::FEATURE_FP;
constexpr uint64_t SSEFeature32 = FEXCore::x86::fpx_sw_bytes::FEATURE_SSE;
constexpr uint64_t YMMFeature32 = FEXCore::x86::fpx_sw_bytes::FEATURE_YMM;

static_assert(LegacyFPUStatePrefix32 == 112);
static_assert(LegacyFXStateSize32 == 512);
static_assert(LegacyStateSize32 == 624);
static_assert(offsetof(FEXCore::x86::_libc_fpstate, sw_reserved) == LegacyStateSize32 - sizeof(FEXCore::x86::fpx_sw_bytes));
static_assert(offsetof(FEXCore::x86::xstate, xstate_hdr) == 624);
static_assert(offsetof(FEXCore::x86::xstate, ymmh) == 688);
static_assert(offsetof(FEXCore::x86::xstate, magic2) == 944);
static_assert(sizeof(FEXCore::x86::xstate) == 952);
static_assert(MinimumYMMXStateSize32 == 832);
static_assert(offsetof(FEXCore::x86::xstate_header, reserved1) == sizeof(uint64_t));

int ApplyXStateInitState(FEXCore::Context::Context* Context, FEXCore::Core::InternalThreadState* Thread,
                         bool X87Init, bool XMMInit, bool MXCSRInit, bool YMMInit) {
  if (!X87Init && !XMMInit && !MXCSRInit && !YMMInit) {
    return 0;
  }

  auto& State = Thread->CurrentFrame->State;
  if (X87Init) {
    State.FCW = 0x037F;
    State.AbridgedFTW = 0;
    for (std::size_t Flag = FEXCore::X86State::X87FLAG_BASE; Flag <= FEXCore::X86State::X87FLAG_B_LOC; ++Flag) {
      State.flags[Flag] = 0;
    }
    for (auto& Register : State.mm) {
      Register[0] = 0;
      Register[1] = 0;
    }
  }

  if (MXCSRInit) {
    State.mxcsr = DefaultMXCSR;
  }
  if (XMMInit || YMMInit) {
    std::array<__uint128_t, FEXCore::Core::CPUState::NUM_XMMS> Low {};
    std::array<__uint128_t, FEXCore::Core::CPUState::NUM_XMMS> High {};
    Context->ReconstructXMMRegisters(Thread, Low.data(), High.data());
    if (XMMInit) {
      Low.fill(0);
    }
    if (YMMInit) {
      High.fill(0);
    }
    Context->SetXMMRegistersFromState(Thread, Low.data(), High.data());
  }
  return 0;
}

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY int
WafexRestoreSignalYMM64(FEXCore::Context::Context* Context, FEXCore::Core::InternalThreadState* Thread,
                          uint64_t GuestFPStateAddress) noexcept {
  if (Context == nullptr || Thread == nullptr || Thread->CurrentFrame == nullptr || GuestFPStateAddress > UINTPTR_MAX) {
    return EINVAL;
  }
  if (GuestFPStateAddress == 0 || GuestFPStateAddress > UINTPTR_MAX - LegacyFXStateSize) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Thread->CurrentFrame};

  // The legacy FXSAVE area contains sw_reserved. Read only that area first:
  // Linux accepts an FX-only frame even when the caller supplied no XSAVE tail.
  std::array<std::byte, LegacyFXStateSize> GuestState {};
  if (Wasm64CopyFromUser(GuestState.data(), reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestFPStateAddress)),
                          GuestState.size()) != 0) {
    return EFAULT;
  }

  FEXCore::x86_64::_libc_fpstate LegacyState {};
  std::memcpy(&LegacyState, GuestState.data(), sizeof(LegacyState));
  const auto& SoftwareBytes = LegacyState.sw_reserved;

  const bool CandidateExtended =
    SoftwareBytes.magic1 == FEXCore::x86_64::fpx_sw_bytes::FP_XSTATE_MAGIC_1 &&
    SoftwareBytes.xstate_size >= MinimumXStateSize && SoftwareBytes.xstate_size <= MinimumYMMXStateSize &&
    SoftwareBytes.xstate_size <= SoftwareBytes.extended_size;
  if (!CandidateExtended) {
    // Linux falls back to FX-only state for invalid XSAVE metadata. That state
    // has no YMM high halves, so they enter the architectural init state. Its
    // legacy XMM and MXCSR contents remain the state restored by the caller.
    return ApplyXStateInitState(Context, Thread, false, false, false, true);
  }

  if (GuestFPStateAddress > UINT64_MAX - SoftwareBytes.xstate_size) {
    return EFAULT;
  }
  const uint64_t MagicAddress = GuestFPStateAddress + SoftwareBytes.xstate_size;
  if (MagicAddress > UINTPTR_MAX - sizeof(uint32_t)) {
    return EFAULT;
  }

  uint32_t Magic2 {};
  if (Wasm64CopyFromUser(&Magic2, reinterpret_cast<const void*>(static_cast<uintptr_t>(MagicAddress)), sizeof(Magic2)) != 0) {
    return EFAULT;
  }
  if (Magic2 != FEXCore::x86_64::fpx_sw_bytes::FP_XSTATE_MAGIC_2) {
    // A readable but invalid trailer also selects Linux's FX-only fallback.
    return ApplyXStateInitState(Context, Thread, false, false, false, true);
  }

  if (GuestFPStateAddress > UINT64_MAX - LegacyFXStateSize) {
    return EFAULT;
  }
  const uint64_t HeaderAddress = GuestFPStateAddress + LegacyFXStateSize;
  if (HeaderAddress > UINTPTR_MAX - sizeof(FEXCore::x86_64::xstate_header)) {
    return EFAULT;
  }
  FEXCore::x86_64::xstate_header Header {};
  if (Wasm64CopyFromUser(&Header, reinterpret_cast<const void*>(static_cast<uintptr_t>(HeaderAddress)), sizeof(Header)) != 0) {
    return EFAULT;
  }
  if (Header.reserved1[0] != 0) {
    return EINVAL;
  }

  const bool FPStatePresent = (SoftwareBytes.xfeatures & FPFeature) != 0 && (Header.xfeatures & FPFeature) != 0;
  const bool SSERequestedByGuest = (SoftwareBytes.xfeatures & SSEFeature) != 0;
  const bool SSEStatePresent = SSERequestedByGuest && (Header.xfeatures & SSEFeature) != 0;
  const bool YMMStatePresent = SoftwareBytes.xstate_size >= MinimumYMMXStateSize &&
                               (SoftwareBytes.xfeatures & YMMFeature) != 0 && (Header.xfeatures & YMMFeature) != 0;
  // The legacy FXSAVE MXCSR value is restored even when only XSTATE_BV.SSE is
  // clear. Linux initializes MXCSR only when the software feature mask itself
  // excludes SSE; XMM init-state is governed by both masks independently.
  return ApplyXStateInitState(Context, Thread, !FPStatePresent, !SSEStatePresent, !SSERequestedByGuest, !YMMStatePresent);
}

extern "C" FEX_DEFAULT_VISIBILITY int
WafexRestoreSignalYMM32(FEXCore::Context::Context* Context, FEXCore::Core::InternalThreadState* Thread,
                          uint64_t GuestFPStateAddress) noexcept {
  if (Context == nullptr || Thread == nullptr || Thread->CurrentFrame == nullptr) {
    return EINVAL;
  }
  if (GuestFPStateAddress == 0 || GuestFPStateAddress >= GuestAddressLimit32 ||
      GuestFPStateAddress > GuestAddressLimit32 - LegacyStateSize32) {
    return EFAULT;
  }

  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Thread->CurrentFrame};

  // The i386 signal fpstate begins with a 112-byte legacy FPU prefix. Linux's
  // xstate_size is relative to the following 512-byte FX area, while the
  // signal-frame pointer and marker address include that prefix.
  std::array<std::byte, LegacyStateSize32> GuestState {};
  if (Wasm64CopyFromUser(GuestState.data(), reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestFPStateAddress)),
                          GuestState.size()) != 0) {
    return EFAULT;
  }

  FEXCore::x86::_libc_fpstate LegacyState {};
  std::memcpy(&LegacyState, GuestState.data(), sizeof(LegacyState));
  const auto& SoftwareBytes = LegacyState.sw_reserved;

  const bool CandidateExtended =
    SoftwareBytes.magic1 == FEXCore::x86::fpx_sw_bytes::FP_XSTATE_MAGIC_1 &&
    SoftwareBytes.xstate_size >= MinimumXStateSize32 && SoftwareBytes.xstate_size <= MinimumYMMXStateSize32 &&
    SoftwareBytes.xstate_size <= SoftwareBytes.extended_size;
  if (!CandidateExtended) {
    return ApplyXStateInitState(Context, Thread, false, false, false, true);
  }

  constexpr uint64_t MarkerOffset = LegacyFPUStatePrefix32;
  if (GuestFPStateAddress > UINT64_MAX - MarkerOffset ||
      GuestFPStateAddress + MarkerOffset > UINT64_MAX - SoftwareBytes.xstate_size) {
    return EFAULT;
  }
  const uint64_t MagicAddress = GuestFPStateAddress + MarkerOffset + SoftwareBytes.xstate_size;
  if (MagicAddress > GuestAddressLimit32 - sizeof(uint32_t)) {
    return EFAULT;
  }

  uint32_t Magic2 {};
  if (Wasm64CopyFromUser(&Magic2, reinterpret_cast<const void*>(static_cast<uintptr_t>(MagicAddress)), sizeof(Magic2)) != 0) {
    return EFAULT;
  }
  if (Magic2 != FEXCore::x86::fpx_sw_bytes::FP_XSTATE_MAGIC_2) {
    return ApplyXStateInitState(Context, Thread, false, false, false, true);
  }

  constexpr uint64_t HeaderOffset = LegacyStateSize32;
  if (GuestFPStateAddress > GuestAddressLimit32 - HeaderOffset - XStateHeaderSize32) {
    return EFAULT;
  }
  const uint64_t HeaderAddress = GuestFPStateAddress + HeaderOffset;
  FEXCore::x86::xstate_header Header {};
  if (Wasm64CopyFromUser(&Header, reinterpret_cast<const void*>(static_cast<uintptr_t>(HeaderAddress)), sizeof(Header)) != 0) {
    return EFAULT;
  }
  if (Header.reserved1[0] != 0) {
    // UAPI calls this reserved1[0]; in the x86 XSAVE header it is xcomp_bv.
    // The pinned x86 sigreturn validator rejects compacted-format frames.
    return EINVAL;
  }

  const bool FPStatePresent = (SoftwareBytes.xfeatures & FPFeature32) != 0 && (Header.xfeatures & FPFeature32) != 0;
  const bool SSERequestedByGuest = (SoftwareBytes.xfeatures & SSEFeature32) != 0;
  const bool SSEStatePresent = SSERequestedByGuest && (Header.xfeatures & SSEFeature32) != 0;
  const bool YMMStatePresent = SoftwareBytes.xstate_size >= MinimumYMMXStateSize32 &&
                               (SoftwareBytes.xfeatures & YMMFeature32) != 0 && (Header.xfeatures & YMMFeature32) != 0;
  // The i386 compatibility restore filters the header with the software mask
  // and then performs a full-mask XRSTOR. If either mask excludes SSE, XRSTOR
  // initializes the SSE component, including MXCSR.
  return ApplyXStateInitState(Context, Thread, !FPStatePresent, !SSEStatePresent, !SSEStatePresent, !YMMStatePresent);
}
