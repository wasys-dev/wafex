// SPDX-License-Identifier: MIT

#include "WasmThunks.h"

#include "Interface/Thunk/CallbackABI.h"
#include "Interface/Thunk/CallbackPacket.h"
#include "Interface/Core/FrameProfile.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"
#include "Tools/LinuxEmulation/ThunkArguments.h"
#include "Interface/Context/Context.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/LogManager.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm thunk ABI requires 64-bit pointers");

namespace {
using FEXCore::Core::CpuStateFrame;

[[noreturn]] void InvalidCallbackPacketContext(const char* Reason) {
  ERROR_AND_DIE_FMT("Invalid Wasm callback packet context: {}", Reason);
}

class GuestStackPointerGuard final {
public:
  explicit GuestStackPointerGuard(CpuStateFrame* Frame)
    : Frame {Frame}
    , OriginalStackPointer {Frame->State.gregs[FEXCore::X86State::REG_RSP]} {}

  ~GuestStackPointerGuard() {
    Restore();
  }

  void Set(uint64_t StackPointer) {
    Frame->State.gregs[FEXCore::X86State::REG_RSP] = StackPointer;
  }

  void Restore() {
    if (Frame != nullptr) {
      Frame->State.gregs[FEXCore::X86State::REG_RSP] = OriginalStackPointer;
      Frame = nullptr;
    }
  }

  uint64_t Original() const {
    return OriginalStackPointer;
  }

private:
  CpuStateFrame* Frame;
  uint64_t OriginalStackPointer;
};

template<typename Invoke>
bool TransferGuestCallbackPacket(CpuStateFrame* Frame, bool Is64BitGuest, void* HostPacket,
                                 std::size_t Size, std::size_t Alignment, Invoke InvokeCallback) {
  if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
    return false;
  }

  const uint64_t RedZone = Is64BitGuest ? 128 : 0;
  GuestStackPointerGuard StackPointer {Frame};
  const uint64_t OriginalRSP = StackPointer.Original();

  if (!std::has_single_bit(Alignment)) {
    InvalidCallbackPacketContext("packet alignment is not a power of two");
  }
  const uint64_t PacketAlignment = std::max<uint64_t>(16, static_cast<uint64_t>(Alignment));

  if (!Is64BitGuest && OriginalRSP > std::numeric_limits<uint32_t>::max()) {
    WafexRecordThunkWriteFault(OriginalRSP);
    return false;
  }

  if (OriginalRSP < RedZone || static_cast<uint64_t>(Size) > OriginalRSP - RedZone) {
    WafexRecordThunkWriteFault(0);
    return false;
  }

  const uint64_t UnalignedPacket = OriginalRSP - RedZone - static_cast<uint64_t>(Size);
  const uint64_t GuestPacket = UnalignedPacket & ~(PacketAlignment - 1);
  if (GuestPacket > std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(Size)) {
    WafexRecordThunkWriteFault(GuestPacket);
    return false;
  }
  const uint64_t PacketEnd = GuestPacket + static_cast<uint64_t>(Size);
  if (Is64BitGuest && PacketEnd > OriginalRSP - RedZone) {
    InvalidCallbackPacketContext("aligned packet overlaps the guest red zone");
  }
  if (!Is64BitGuest && (GuestPacket > std::numeric_limits<uint32_t>::max() || PacketEnd > (uint64_t {1} << 32))) {
    WafexRecordThunkWriteFault(GuestPacket > std::numeric_limits<uint32_t>::max() ? GuestPacket : (uint64_t {1} << 32));
    return false;
  }

  if (!Wasm64WriteThunkResult(GuestPacket, HostPacket, Size)) {
    return false;
  }

  StackPointer.Set(GuestPacket);
  InvokeCallback(GuestPacket);
  StackPointer.Restore();

  if (Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
    return false;
  }
  return Wasm64ReadThunkArguments(HostPacket, GuestPacket, Size);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY bool Wasm64InvokeGuestCallbackPacket(const FEXCore::CPU::CallbackInstanceInfo* GuestCall,
                                                                        void* HostPacket, std::size_t Size, std::size_t Alignment) {
  CpuStateFrame* Frame = FEXCore::CPU::GetCurrentWasmGuestFrame();
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->Thread->CTX == nullptr) {
    InvalidCallbackPacketContext("missing active guest frame");
  }
  if (GuestCall == nullptr || GuestCall->CallCallback == nullptr || HostPacket == nullptr || Size == 0) {
    InvalidCallbackPacketContext("invalid callback descriptor or packet");
  }

  const auto* Context = static_cast<FEXCore::Context::ContextImpl*>(Frame->Thread->CTX);
  return TransferGuestCallbackPacket(Frame, Context->Config.Is64BitMode, HostPacket, Size, Alignment, [GuestCall](uint64_t GuestPacket) {
    GuestCall->CallCallback(GuestCall->GuestUnpacker, GuestCall->GuestTarget, reinterpret_cast<void*>(static_cast<uintptr_t>(GuestPacket)));
  });
}

extern "C" FEX_DEFAULT_VISIBILITY bool Wasm64InvokeGuestCallbackPacket64(
  uint64_t Unpacker, uint64_t Target, void* HostPacket, std::size_t Size, std::size_t Alignment) {
  if (Unpacker == 0 || Target == 0 || HostPacket == nullptr || Size == 0 || !std::has_single_bit(Alignment)) {
    return false;
  }
  CpuStateFrame* Frame = FEXCore::CPU::GetCurrentWasmGuestFrame();
  if (Frame == nullptr || Frame->Thread == nullptr || Frame->Thread->CTX == nullptr || Frame->Thread->CurrentFrame != Frame) {
    return false;
  }
  auto* Context = static_cast<FEXCore::Context::ContextImpl*>(Frame->Thread->CTX);
  if (!Context->Config.Is64BitMode) {
    return false;
  }

  return TransferGuestCallbackPacket(Frame, true, HostPacket, Size, Alignment, [Frame, Context, Unpacker, Target](uint64_t GuestPacket) {
    Frame->State.gregs[FEXCore::X86State::REG_RDI] = Target;
    Frame->State.gregs[FEXCore::X86State::REG_RSI] = GuestPacket;
    Context->HandleCallback(Frame->Thread, Unpacker);
  });
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexThunk(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Args, std::uint64_t Hash0,
                                                    std::uint64_t Hash1, std::uint64_t Hash2, std::uint64_t Hash3) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("Wasm thunk called without a CPU state frame");
  }

  FEXCore::CPU::WasmGuestMemorySuspendJitReadScope SuspendJitRead;
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  FEXCore::Core::InternalThreadState* Thread = Frame->Thread;
  if (Thread == nullptr) {
    ERROR_AND_DIE_FMT("Wasm thunk called without an internal thread state");
  }
  if (Thread->CTX == nullptr) {
    ERROR_AND_DIE_FMT("Wasm thunk called without a context");
  }

  auto* Context = static_cast<FEXCore::Context::ContextImpl*>(Thread->CTX);
  FEXCore::ThunkHandler* Handler = Context->ThunkHandler;
  if (Handler == nullptr) {
    ERROR_AND_DIE_FMT("Wasm thunk called without a thunk handler");
  }

  Frame->SynchronousFaultData = {};
  Frame->WasmMemoryFaultAddress = 0;
  const bool ProfEnabled = FEXCore::CPU::WafexFrameProfileEnabled();
  const uint64_t ThunkStartNs = ProfEnabled ? FEXCore::CPU::WafexMonotonicNs() : 0;
  try {
    if (!FEXCore::CPU::WasmThunkDetail::LookupAndInvoke(*Handler, Args, Hash0, Hash1, Hash2, Hash3)) {
      std::fprintf(stderr, "[wafex-thunk] lookup failed hash=%016llx%016llx%016llx%016llx\n",
                   static_cast<unsigned long long>(Hash0),
                   static_cast<unsigned long long>(Hash1),
                   static_cast<unsigned long long>(Hash2),
                   static_cast<unsigned long long>(Hash3));
      std::fflush(stderr);
      ERROR_AND_DIE_FMT("Wasm thunk lookup failed");
    }
  } catch (const Wasm64CallbackPacketFault&) {
    if (!Frame->SynchronousFaultData.FaultToTopAndGeneratedException) {
      ERROR_AND_DIE_FMT("Wasm callback packet fault marker had no materialized guest fault");
    }
  }
  if (ProfEnabled) {
    auto& Prof = FEXCore::CPU::WafexGetThreadFrameProfile();
    Prof.ThunkNs += FEXCore::CPU::WafexMonotonicNs() - ThunkStartNs;
    ++Prof.ThunkCount;
  }
}
