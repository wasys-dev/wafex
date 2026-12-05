// SPDX-License-Identifier: MIT
#include "FEXWasm/GuestDisplayGpuBridge.h"

#include "FEXWasm/DisplayBridgeABI.h"
#include "FEXWasm/GpuBridgeABI.h"
#include "FEXWasm/GuestAddressSpace.h"
#include "FEXWasm/GuestGuiBridgeABI.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace FEX::HLE {
namespace {

uint64_t NegErrno(int Err) noexcept {
  return static_cast<uint64_t>(-static_cast<int64_t>(Err));
}

bool GuestRangeFits(uint64_t GuestAddr, size_t Bytes) noexcept {
  return GuestAddr != 0 && GuestAddr <= UINTPTR_MAX && Bytes <= UINTPTR_MAX - GuestAddr;
}

bool CopyFromGuest(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddr, void* Dst, size_t Bytes) noexcept {
  if (Bytes == 0) {
    return true;
  }
  if (!GuestRangeFits(GuestAddr, Bytes)) {
    return false;
  }
#if defined(ARCHITECTURE_wasm64)
  auto* AddressSpace = Frame ? Frame->WasmAddressSpace : nullptr;
  if (AddressSpace != nullptr) {
    FEXCore::CPU::WasmGuestMemoryGuard Guard {};
    if (AddressSpace->PermissionsEnabledLocked(Guard)) {
      size_t Done = 0;
      auto* Out = static_cast<uint8_t*>(Dst);
      while (Done < Bytes) {
        const auto Res = AddressSpace->TranslateReadLocked(GuestAddr + Done, Bytes - Done, Guard);
        if (Res.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Res.Length == 0) {
          return false;
        }
        const size_t Chunk = std::min<size_t>(Bytes - Done, static_cast<size_t>(Res.Length));
        std::memcpy(Out + Done, reinterpret_cast<const void*>(static_cast<uintptr_t>(Res.HostAddress)), Chunk);
        Done += Chunk;
      }
      return true;
    }
  }
#else
  (void)Frame;
#endif
  std::memcpy(Dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(GuestAddr)), Bytes);
  return true;
}

bool CopyToGuest(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddr, const void* Src, size_t Bytes) noexcept {
  if (Bytes == 0) {
    return true;
  }
  if (!GuestRangeFits(GuestAddr, Bytes)) {
    return false;
  }
#if defined(ARCHITECTURE_wasm64)
  auto* AddressSpace = Frame ? Frame->WasmAddressSpace : nullptr;
  if (AddressSpace != nullptr) {
    FEXCore::CPU::WasmGuestMemoryGuard Guard {};
    if (AddressSpace->PermissionsEnabledLocked(Guard)) {
      size_t Done = 0;
      const auto* In = static_cast<const uint8_t*>(Src);
      while (Done < Bytes) {
        const auto Res = AddressSpace->TranslateWriteLocked(GuestAddr + Done, Bytes - Done, Guard);
        if (Res.Kind != FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None || Res.Length == 0) {
          return false;
        }
        const size_t Chunk = std::min<size_t>(Bytes - Done, static_cast<size_t>(Res.Length));
        std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(Res.HostAddress)), In + Done, Chunk);
        Done += Chunk;
      }
      return true;
    }
  }
#else
  (void)Frame;
#endif
  std::memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestAddr)), Src, Bytes);
  return true;
}

struct TranslatedRegion {
  uint64_t GuestAddr = 0;
  size_t Bytes = 0;
  uint64_t HostPtr = 0;
  bool UsesShadow = false;
  std::vector<uint8_t> Shadow;
};

bool BindGuestRegion(FEXCore::Core::CpuStateFrame* Frame, uint64_t GuestAddr, size_t Bytes, bool Writable,
                     TranslatedRegion& Out) noexcept {
  Out = {};
  Out.GuestAddr = GuestAddr;
  Out.Bytes = Bytes;
  if (Bytes == 0) {
    Out.HostPtr = GuestAddr;
    return true;
  }
  if (!GuestRangeFits(GuestAddr, Bytes)) {
    return false;
  }
#if defined(ARCHITECTURE_wasm64)
  auto* AddressSpace = Frame ? Frame->WasmAddressSpace : nullptr;
  if (AddressSpace != nullptr) {
    FEXCore::CPU::WasmGuestMemoryGuard Guard {};
    if (AddressSpace->PermissionsEnabledLocked(Guard)) {
      const auto Res = Writable ? AddressSpace->TranslateWriteLocked(GuestAddr, Bytes, Guard)
                                : AddressSpace->TranslateReadLocked(GuestAddr, Bytes, Guard);
      if (Res.Kind == FEXCore::CPU::WasmGuestAddressSpace::CheckKind::None && Res.Length == Bytes) {
        Out.HostPtr = Res.HostAddress;
        return true;
      }
      // Non-contiguous across pages: back with a host shadow buffer.
      Out.UsesShadow = true;
      Out.Shadow.resize(Bytes);
      if (!CopyFromGuest(Frame, GuestAddr, Out.Shadow.data(), Bytes)) {
        return false;
      }
      Out.HostPtr = reinterpret_cast<uint64_t>(Out.Shadow.data());
      return true;
    }
  }
#else
  (void)Frame;
  (void)Writable;
#endif
  Out.HostPtr = GuestAddr;
  return true;
}

std::mutex g_bridge_mutex;
std::unordered_map<int32_t, TranslatedRegion> g_disp_surfaces;
struct GpuBridgeState {
  TranslatedRegion CmdRing;
  TranslatedRegion Staging;
};
std::unordered_map<int32_t, GpuBridgeState> g_gpu_contexts;

#if !defined(__wasm__)
GuiBridgeHostDispatch g_host_dispatch {};
#endif

int32_t CallDispCreate(uint32_t w, uint32_t h, uint32_t fmt, uint64_t shm, uint32_t stride) noexcept {
#if defined(__wasm__)
  return fex_disp_surface_create(w, h, fmt, shm, stride);
#else
  if (g_host_dispatch.disp_surface_create) {
    return g_host_dispatch.disp_surface_create(w, h, fmt, shm, stride, g_host_dispatch.userdata);
  }
  return -ENOSYS;
#endif
}

int32_t CallDispDestroy(int32_t handle) noexcept {
#if defined(__wasm__)
  return fex_disp_surface_destroy(handle);
#else
  if (g_host_dispatch.disp_surface_destroy) {
    return g_host_dispatch.disp_surface_destroy(handle, g_host_dispatch.userdata);
  }
  return -ENOSYS;
#endif
}

int32_t CallDispPresent(int32_t handle, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t flags) noexcept {
#if defined(__wasm__)
  return fex_disp_surface_present(handle, x, y, w, h, flags);
#else
  if (g_host_dispatch.disp_surface_present) {
    return g_host_dispatch.disp_surface_present(handle, x, y, w, h, flags, g_host_dispatch.userdata);
  }
  return -ENOSYS;
#endif
}

int32_t CallDispPollEvents(int32_t handle, uint64_t ring, uint32_t max_events) noexcept {
#if defined(__wasm__)
  return fex_disp_poll_events(handle, ring, max_events);
#else
  if (g_host_dispatch.disp_poll_events) {
    return g_host_dispatch.disp_poll_events(handle, ring, max_events, g_host_dispatch.userdata);
  }
  return -ENOSYS;
#endif
}

int32_t CallGpuCreate(int32_t disp, uint64_t ring, uint32_t ring_bytes, uint64_t stg, uint32_t stg_bytes) noexcept {
#if defined(__wasm__)
  return fex_gpu_context_create(disp, ring, ring_bytes, stg, stg_bytes);
#else
  if (g_host_dispatch.gpu_context_create) {
    return g_host_dispatch.gpu_context_create(disp, ring, ring_bytes, stg, stg_bytes, g_host_dispatch.userdata);
  }
  return -ENOSYS;
#endif
}

int32_t CallGpuDestroy(int32_t ctx) noexcept {
#if defined(__wasm__)
  return fex_gpu_context_destroy(ctx);
#else
  if (g_host_dispatch.gpu_context_destroy) {
    return g_host_dispatch.gpu_context_destroy(ctx, g_host_dispatch.userdata);
  }
  return -ENOSYS;
#endif
}

int32_t CallGpuSubmit(int32_t ctx, uint32_t write_offset, uint32_t flags) noexcept {
#if defined(__wasm__)
  return fex_gpu_submit(ctx, write_offset, flags);
#else
  if (g_host_dispatch.gpu_submit) {
    return g_host_dispatch.gpu_submit(ctx, write_offset, flags, g_host_dispatch.userdata);
  }
  return -ENOSYS;
#endif
}

} // namespace

#if !defined(__wasm__)
void SetGuiBridgeHostDispatch(const GuiBridgeHostDispatch* Dispatch) noexcept {
  std::lock_guard<std::mutex> Lock(g_bridge_mutex);
  if (Dispatch) {
    g_host_dispatch = *Dispatch;
  } else {
    g_host_dispatch = {};
  }
}
#endif

bool TryHandleGuiBridgeSyscall(FEXCore::Core::CpuStateFrame* Frame) noexcept {
  if (!Frame) {
    return false;
  }
  const uint64_t Nr = Frame->State.gregs[FEXCore::X86State::REG_RAX];
  if (Nr < FEX_SYS_DISP_SURFACE_CREATE || Nr > FEX_SYS_GPU_SUBMIT) {
    return false;
  }

  const uint64_t Arg0 = Frame->State.gregs[FEXCore::X86State::REG_RDI];
  const uint64_t Arg1 = Frame->State.gregs[FEXCore::X86State::REG_RSI];
  const uint64_t Arg2 = Frame->State.gregs[FEXCore::X86State::REG_RDX];
  const uint64_t Arg3 = Frame->State.gregs[FEXCore::X86State::REG_R10];
  const uint64_t Arg4 = Frame->State.gregs[FEXCore::X86State::REG_R8];
  const uint64_t Arg5 = Frame->State.gregs[FEXCore::X86State::REG_R9];

  int64_t Result = -ENOSYS;
  if (Nr == FEX_SYS_DISP_SURFACE_CREATE) {
    if (Arg0 > UINT32_MAX || Arg1 > UINT32_MAX || Arg4 > UINT32_MAX) {
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EINVAL);
      return true;
    }
    const uint32_t Width = static_cast<uint32_t>(Arg0);
    const uint32_t Height = static_cast<uint32_t>(Arg1);
    const uint32_t StrideBytes = static_cast<uint32_t>(Arg4);
    const uint64_t ByteLen = static_cast<uint64_t>(StrideBytes) * Height;
    if (Width == 0 || Height == 0 || static_cast<uint64_t>(StrideBytes) < static_cast<uint64_t>(Width) * 4ull ||
        ByteLen > (64ull * 1024ull * 1024ull)) {
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EINVAL);
      return true;
    }
    if (Arg3 == 0) {
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EFAULT);
      return true;
    }
  } else if (Nr == FEX_SYS_DISP_POLL_EVENTS) {
    if (Arg1 == 0) {
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EFAULT);
      return true;
    }
  } else if (Nr == FEX_SYS_GPU_CONTEXT_CREATE) {
    if (Arg2 > UINT32_MAX || Arg4 > UINT32_MAX) {
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EINVAL);
      return true;
    }
    const uint32_t CmdRingBytes = static_cast<uint32_t>(Arg2);
    const uint32_t StagingBytes = static_cast<uint32_t>(Arg4);
    if (CmdRingBytes < sizeof(FexGpuCmdRingHeader)) {
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EINVAL);
      return true;
    }
    if (Arg1 == 0 || (StagingBytes != 0 && Arg3 == 0)) {
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EFAULT);
      return true;
    }
  }

  std::lock_guard<std::mutex> Lock(g_bridge_mutex);

  switch (Nr) {
    case FEX_SYS_DISP_SURFACE_CREATE: {
      const uint32_t Width = static_cast<uint32_t>(Arg0);
      const uint32_t Height = static_cast<uint32_t>(Arg1);
      const uint32_t Format = static_cast<uint32_t>(Arg2);
      const uint64_t ShmGuestPtr = Arg3;
      const uint32_t StrideBytes = static_cast<uint32_t>(Arg4);
      const uint64_t ByteLen = static_cast<uint64_t>(StrideBytes) * Height;
      TranslatedRegion Region;
      if (!BindGuestRegion(Frame, ShmGuestPtr, static_cast<size_t>(ByteLen), false, Region)) {
        Result = -EFAULT;
        break;
      }
      const int32_t Handle = CallDispCreate(Width, Height, Format, Region.HostPtr, StrideBytes);
      if (Handle >= 1) {
        g_disp_surfaces[Handle] = std::move(Region);
      }
      Result = Handle;
      break;
    }
    case FEX_SYS_DISP_SURFACE_DESTROY: {
      const int32_t Handle = static_cast<int32_t>(Arg0);
      Result = CallDispDestroy(Handle);
      g_disp_surfaces.erase(Handle);
      break;
    }
    case FEX_SYS_DISP_SURFACE_PRESENT: {
      const int32_t Handle = static_cast<int32_t>(Arg0);
      auto It = g_disp_surfaces.find(Handle);
      if (It != g_disp_surfaces.end() && It->second.UsesShadow) {
        if (!CopyFromGuest(Frame, It->second.GuestAddr, It->second.Shadow.data(), It->second.Bytes)) {
          Result = -EFAULT;
          break;
        }
      }
      Result = CallDispPresent(Handle, static_cast<uint32_t>(Arg1), static_cast<uint32_t>(Arg2),
                               static_cast<uint32_t>(Arg3), static_cast<uint32_t>(Arg4),
                               static_cast<uint32_t>(Arg5));
      break;
    }
    case FEX_SYS_DISP_POLL_EVENTS: {
      const int32_t Handle = static_cast<int32_t>(Arg0);
      const uint64_t RingGuestPtr = Arg1;
      const uint32_t MaxEvents = static_cast<uint32_t>(Arg2);
      TranslatedRegion RingRegion;
      if (!BindGuestRegion(Frame, RingGuestPtr, sizeof(FexDispEventRing), true, RingRegion)) {
        Result = -EFAULT;
        break;
      }
      const int32_t Count = CallDispPollEvents(Handle, RingRegion.HostPtr, MaxEvents);
      if (Count >= 0 && RingRegion.UsesShadow) {
        if (!CopyToGuest(Frame, RingGuestPtr, RingRegion.Shadow.data(), RingRegion.Bytes)) {
          Result = -EFAULT;
          break;
        }
      }
      Result = Count;
      break;
    }
    case FEX_SYS_GPU_CONTEXT_CREATE: {
      const int32_t DispHandle = static_cast<int32_t>(Arg0);
      const uint64_t CmdRingGuestPtr = Arg1;
      const uint32_t CmdRingBytes = static_cast<uint32_t>(Arg2);
      const uint64_t StagingGuestPtr = Arg3;
      const uint32_t StagingBytes = static_cast<uint32_t>(Arg4);
      GpuBridgeState State;
      if (!BindGuestRegion(Frame, CmdRingGuestPtr, CmdRingBytes, true, State.CmdRing) ||
          !BindGuestRegion(Frame, StagingGuestPtr, StagingBytes, false, State.Staging)) {
        Result = -EFAULT;
        break;
      }
      const int32_t Ctx = CallGpuCreate(DispHandle, State.CmdRing.HostPtr, CmdRingBytes,
                                        State.Staging.HostPtr, StagingBytes);
      if (Ctx >= 1) {
        g_gpu_contexts[Ctx] = std::move(State);
      }
      Result = Ctx;
      break;
    }
    case FEX_SYS_GPU_CONTEXT_DESTROY: {
      const int32_t Ctx = static_cast<int32_t>(Arg0);
      Result = CallGpuDestroy(Ctx);
      g_gpu_contexts.erase(Ctx);
      break;
    }
    case FEX_SYS_GPU_SUBMIT: {
      if (Arg1 > UINT32_MAX) {
        Result = -EINVAL;
        break;
      }
      const int32_t Ctx = static_cast<int32_t>(Arg0);
      const uint32_t WriteOffset = static_cast<uint32_t>(Arg1);
      const uint32_t Flags = static_cast<uint32_t>(Arg2);
      auto It = g_gpu_contexts.find(Ctx);
      if (It != g_gpu_contexts.end()) {
        if (WriteOffset > It->second.CmdRing.Bytes) {
          Result = -EINVAL;
          break;
        }
        if (It->second.CmdRing.UsesShadow &&
            !CopyFromGuest(Frame, It->second.CmdRing.GuestAddr, It->second.CmdRing.Shadow.data(),
                           It->second.CmdRing.Bytes)) {
          Result = -EFAULT;
          break;
        }
        if (It->second.Staging.UsesShadow &&
            !CopyFromGuest(Frame, It->second.Staging.GuestAddr, It->second.Staging.Shadow.data(),
                           It->second.Staging.Bytes)) {
          Result = -EFAULT;
          break;
        }
      }
      Result = CallGpuSubmit(Ctx, WriteOffset, Flags);
      if (Result >= 0 && It != g_gpu_contexts.end() && It->second.CmdRing.UsesShadow) {
        if (!CopyToGuest(Frame, It->second.CmdRing.GuestAddr, It->second.CmdRing.Shadow.data(),
                         sizeof(FexGpuCmdRingHeader))) {
          Result = -EFAULT;
        }
      }
      break;
    }
    default:
      break;
  }

  Frame->State.gregs[FEXCore::X86State::REG_RAX] =
    Result < 0 ? NegErrno(static_cast<int>(-Result)) : static_cast<uint64_t>(Result);
  return true;
}

} // namespace FEX::HLE
