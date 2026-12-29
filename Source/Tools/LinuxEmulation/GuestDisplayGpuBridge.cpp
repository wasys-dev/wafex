// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestDisplayGpuBridge.h"

#include "wafex/DisplayBridgeABI.h"
#include "wafex/GpuBridgeABI.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "wafex/GuestGuiBridgeABI.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <linux/fb.h>
#include <linux/input.h>
#include <mutex>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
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

enum class FbPixelTransform : uint8_t {
  Copy = 0,
  SwapRB = 1,
  Rotr8 = 2,
  Bswap32 = 3,
};

struct DisplaySurfaceState {
  TranslatedRegion Region;
  uint32_t Width = 0;
  uint32_t Height = 0;
  uint32_t Format = 0;
  uint32_t StrideBytes = 0;
  bool IsLinuxDevice = false;
  int FbFd = -1;
  int EvdevFds[4] = {-1, -1, -1, -1};
  size_t EvdevFdCount = 0;
  uint8_t* FbMapped = nullptr;
  size_t FbMapBytes = 0;
  uint32_t FbWidth = 0;
  uint32_t FbHeight = 0;
  uint32_t FbStride = 0;
  bool HasFbIoctl = false;
  struct fb_var_screeninfo CachedVarInfo {};
  FbPixelTransform PixelTransform = FbPixelTransform::Copy;
  uint8_t ModKeyMask = 0;
  int32_t CursorX = 0;
  int32_t CursorY = 0;
  FexDispEvent PendingQueue[64] {};
  uint8_t PendingHead = 0;
  uint8_t PendingCount = 0;
};

enum class DisplayBackendMode {
  Auto,
  HostOnly,
  LinuxDevice,
};

DisplayBackendMode GetDisplayBackendMode() noexcept {
  const char* Env = std::getenv("WAFEX_DISPLAY_BACKEND");
  if (!Env || Env[0] == '\0' || std::strcmp(Env, "auto") == 0) {
    return DisplayBackendMode::Auto;
  }
  if (std::strcmp(Env, "fbdev") == 0) {
    return DisplayBackendMode::LinuxDevice;
  }
  if (std::strcmp(Env, "host") == 0) {
    return DisplayBackendMode::HostOnly;
  }
  return DisplayBackendMode::Auto;
}

std::mutex g_bridge_mutex;
std::unordered_map<int32_t, DisplaySurfaceState> g_disp_surfaces;
int32_t g_next_device_handle = 0x10000;
struct GpuBridgeState {
  TranslatedRegion CmdRing;
  TranslatedRegion Staging;
  bool IsLinuxDevice = false;
  int DrmFd = -1;
  uint32_t ReadOffset = 0;
  uint32_t CompletedSeq = 0;
};
std::unordered_map<int32_t, GpuBridgeState> g_gpu_contexts;

int32_t AllocateDeviceHandle() noexcept {
  constexpr int32_t MinDeviceHandle = 0x10000;
  constexpr int32_t MaxDeviceHandle = std::numeric_limits<int32_t>::max();
  int32_t Candidate = (g_next_device_handle >= MinDeviceHandle) ? g_next_device_handle : MinDeviceHandle;
  while (g_disp_surfaces.find(Candidate) != g_disp_surfaces.end() ||
         g_gpu_contexts.find(Candidate) != g_gpu_contexts.end()) {
    Candidate = (Candidate == MaxDeviceHandle) ? MinDeviceHandle : (Candidate + 1);
    if (Candidate == g_next_device_handle) {
      return -EMFILE;
    }
  }
  g_next_device_handle = (Candidate == MaxDeviceHandle) ? MinDeviceHandle : (Candidate + 1);
  return Candidate;
}

int32_t SaturatingAddI32(int32_t A, int32_t B) noexcept {
  const int64_t Sum = static_cast<int64_t>(A) + static_cast<int64_t>(B);
  if (Sum > std::numeric_limits<int32_t>::max()) {
    return std::numeric_limits<int32_t>::max();
  }
  if (Sum < std::numeric_limits<int32_t>::min()) {
    return std::numeric_limits<int32_t>::min();
  }
  return static_cast<int32_t>(Sum);
}

int32_t SaturatingSubI32(int32_t A, int32_t B) noexcept {
  const int64_t Diff = static_cast<int64_t>(A) - static_cast<int64_t>(B);
  if (Diff > std::numeric_limits<int32_t>::max()) {
    return std::numeric_limits<int32_t>::max();
  }
  if (Diff < std::numeric_limits<int32_t>::min()) {
    return std::numeric_limits<int32_t>::min();
  }
  return static_cast<int32_t>(Diff);
}

enum class GpuBackendMode {
  Auto,
  HostOnly,
  LinuxDevice,
};

GpuBackendMode GetGpuBackendMode() noexcept {
  const char* Env = std::getenv("WAFEX_GPU_BACKEND");
  if (!Env || Env[0] == '\0' || std::strcmp(Env, "auto") == 0) {
    return GpuBackendMode::Auto;
  }
  if (std::strcmp(Env, "drm") == 0) {
    return GpuBackendMode::LinuxDevice;
  }
  if (std::strcmp(Env, "host") == 0) {
    return GpuBackendMode::HostOnly;
  }
  return GpuBackendMode::Auto;
}

struct alignas(4) LinuxDrmRingPacketHeader {
  uint32_t Magic;
  uint32_t Version;
  int32_t CtxId;
  uint32_t Flags;
  uint32_t PayloadBytes;
  uint32_t Seq;
};

int32_t CreateLinuxGpuContext(GpuBridgeState&& State) noexcept {
  const char* DrmPath = std::getenv("WAFEX_DRM_RENDER_PATH");
  if (!DrmPath || DrmPath[0] == '\0') {
    DrmPath = "/dev/dri/renderD128";
  }
  const int Fd = ::open(DrmPath, O_RDWR | O_CLOEXEC);
  if (Fd < 0) {
    return -errno;
  }
  const int32_t Handle = AllocateDeviceHandle();
  if (Handle < 0) {
    ::close(Fd);
    return Handle;
  }
  State.IsLinuxDevice = true;
  State.DrmFd = Fd;
  g_gpu_contexts.emplace(Handle, std::move(State));
  return Handle;
}

int32_t WriteAllIov(int Fd, struct iovec* Iov, int IovCnt) noexcept {
  int Idx = 0;
  while (Idx < IovCnt) {
    const ssize_t Written = ::writev(Fd, Iov + Idx, IovCnt - Idx);
    if (Written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return -errno;
    }
    if (Written == 0) {
      return -EIO;
    }
    size_t Remaining = static_cast<size_t>(Written);
    while (Idx < IovCnt && Remaining > 0) {
      if (Remaining >= Iov[Idx].iov_len) {
        Remaining -= Iov[Idx].iov_len;
        ++Idx;
      } else {
        Iov[Idx].iov_base = static_cast<uint8_t*>(Iov[Idx].iov_base) + Remaining;
        Iov[Idx].iov_len -= Remaining;
        Remaining = 0;
      }
    }
  }
  return 0;
}

int32_t PwriteAll(int Fd, const uint8_t* Buf, size_t Len, off_t Off) noexcept {
  size_t Done = 0;
  while (Done < Len) {
    const ssize_t Written = ::pwrite(Fd, Buf + Done, Len - Done, Off + static_cast<off_t>(Done));
    if (Written < 0) {
      if (errno == EINTR) {
        continue;
      }
      return -errno;
    }
    if (Written == 0) {
      return -EIO;
    }
    Done += static_cast<size_t>(Written);
  }
  return 0;
}

int32_t SubmitLinuxGpuCommands(int32_t Ctx, GpuBridgeState& State, uint32_t WriteOffset, uint32_t Flags) noexcept {
  auto* RingBase = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(State.CmdRing.HostPtr));
  if (!RingBase || State.CmdRing.Bytes < sizeof(FexGpuCmdRingHeader)) {
    return -EFAULT;
  }
  auto* Hdr = reinterpret_cast<FexGpuCmdRingHeader*>(RingBase);
  const uint32_t DataCap = static_cast<uint32_t>(State.CmdRing.Bytes - sizeof(FexGpuCmdRingHeader));
  if (DataCap == 0) {
    return -EINVAL;
  }
  const uint32_t ReadOff = State.ReadOffset % DataCap;
  const uint32_t WriteOff = WriteOffset % DataCap;
  const uint32_t PayloadBytes = (WriteOff >= ReadOff) ? (WriteOff - ReadOff) : (DataCap - ReadOff + WriteOff);

  const uint32_t NextSeq = State.CompletedSeq + 1u;
  LinuxDrmRingPacketHeader Pkt{0x57464750u, 1u, Ctx, Flags, PayloadBytes, NextSeq};
  const uint8_t* Data = RingBase + sizeof(FexGpuCmdRingHeader);
  struct iovec Iov[3];
  int IovCnt = 0;
  Iov[IovCnt].iov_base = &Pkt;
  Iov[IovCnt].iov_len = sizeof(Pkt);
  ++IovCnt;
  if (PayloadBytes > 0) {
    const uint32_t First = std::min(PayloadBytes, DataCap - ReadOff);
    Iov[IovCnt].iov_base = const_cast<uint8_t*>(Data + ReadOff);
    Iov[IovCnt].iov_len = First;
    ++IovCnt;
    if (PayloadBytes > First) {
      Iov[IovCnt].iov_base = const_cast<uint8_t*>(Data);
      Iov[IovCnt].iov_len = PayloadBytes - First;
      ++IovCnt;
    }
  }
  const int32_t WriteRc = WriteAllIov(State.DrmFd, Iov, IovCnt);
  if (WriteRc < 0) {
    return WriteRc;
  }
  State.ReadOffset = WriteOff;
  State.CompletedSeq = NextSeq;
  Hdr->read_offset = WriteOff;
  Hdr->submit_seq = NextSeq;
  return 0;
}

void DestroyLinuxGpuContext(GpuBridgeState& State) noexcept {
  if (State.DrmFd >= 0) {
    ::close(State.DrmFd);
    State.DrmFd = -1;
  }
}

FbPixelTransform SelectFbPixelTransform(const struct fb_var_screeninfo& VInfo, uint32_t Format) noexcept {
  if (VInfo.red.offset == 16 && VInfo.blue.offset == 0) {
    if (Format == FEX_DISP_FORMAT_ABGR8888) {
      return FbPixelTransform::SwapRB;
    }
    if (Format == FEX_DISP_FORMAT_RGBA8888) {
      return FbPixelTransform::Rotr8;
    }
    return FbPixelTransform::Copy;
  }
  if (VInfo.red.offset == 0 && VInfo.blue.offset == 16) {
    if (Format == FEX_DISP_FORMAT_ARGB8888) {
      return FbPixelTransform::SwapRB;
    }
    if (Format == FEX_DISP_FORMAT_RGBA8888) {
      return FbPixelTransform::Bswap32;
    }
    return FbPixelTransform::Copy;
  }
  return FbPixelTransform::Copy;
}

inline void CopyPixelsRow(uint8_t* Dst, const uint8_t* Src, size_t Bytes, FbPixelTransform Transform) noexcept {
  if (Transform == FbPixelTransform::Copy) {
    std::memcpy(Dst, Src, Bytes);
    return;
  }
  size_t i = 0;
  if (Transform == FbPixelTransform::SwapRB) {
    for (; i + 4 <= Bytes; i += 4) {
      uint32_t Px = 0;
      std::memcpy(&Px, Src + i, 4);
      Px = ((Px & 0x00ff0000u) >> 16) | (Px & 0xff00ff00u) | ((Px & 0x000000ffu) << 16);
      std::memcpy(Dst + i, &Px, 4);
    }
  } else if (Transform == FbPixelTransform::Rotr8) {
    for (; i + 4 <= Bytes; i += 4) {
      uint32_t Px = 0;
      std::memcpy(&Px, Src + i, 4);
      Px = (Px >> 8) | (Px << 24);
      std::memcpy(Dst + i, &Px, 4);
    }
  } else {
    for (; i + 4 <= Bytes; i += 4) {
      uint32_t Px = 0;
      std::memcpy(&Px, Src + i, 4);
      Px = ((Px & 0x000000ffu) << 24) | ((Px & 0x0000ff00u) << 8) |
           ((Px & 0x00ff0000u) >> 8) | ((Px & 0xff000000u) >> 24);
      std::memcpy(Dst + i, &Px, 4);
    }
  }
  for (; i < Bytes; ++i) {
    Dst[i] = Src[i];
  }
}

void DestroyLinuxDisplaySurface(DisplaySurfaceState& Surface) noexcept {
  if (Surface.FbMapped != nullptr && Surface.FbMapped != MAP_FAILED && Surface.FbMapBytes > 0) {
    ::munmap(Surface.FbMapped, Surface.FbMapBytes);
    Surface.FbMapped = nullptr;
  }
  if (Surface.FbFd >= 0) {
    ::close(Surface.FbFd);
    Surface.FbFd = -1;
  }
  for (size_t i = 0; i < Surface.EvdevFdCount; ++i) {
    if (Surface.EvdevFds[i] >= 0) {
      ::close(Surface.EvdevFds[i]);
      Surface.EvdevFds[i] = -1;
    }
  }
  Surface.EvdevFdCount = 0;
  Surface.PendingHead = 0;
  Surface.PendingCount = 0;
  Surface.ModKeyMask = 0;
}

void OpenLinuxEvdevDevices(DisplaySurfaceState& Surface) noexcept {
  const char* EvPath = std::getenv("WAFEX_EVDEV_PATH");
  if (EvPath && EvPath[0] != '\0') {
    const char* Cur = EvPath;
    while (*Cur != '\0' && Surface.EvdevFdCount < 4) {
      const char* Sep = std::strchr(Cur, ':');
      const size_t Len = Sep ? static_cast<size_t>(Sep - Cur) : std::strlen(Cur);
      if (Len > 0) {
        std::string OnePath(Cur, Len);
        const int Fd = ::open(OnePath.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (Fd >= 0) {
          Surface.EvdevFds[Surface.EvdevFdCount++] = Fd;
        }
      }
      if (!Sep) {
        break;
      }
      Cur = Sep + 1;
    }
    return;
  }
  const char* DefaultPaths[] = {"/dev/input/event0", "/dev/input/event1"};
  for (const char* Path : DefaultPaths) {
    if (Surface.EvdevFdCount >= 4) {
      break;
    }
    const int Fd = ::open(Path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (Fd >= 0) {
      Surface.EvdevFds[Surface.EvdevFdCount++] = Fd;
    }
  }
}

int32_t CreateLinuxDisplaySurface(uint32_t Width, uint32_t Height, uint32_t Format, uint32_t StrideBytes,
                                  TranslatedRegion&& Region) noexcept {
  const char* FbPath = std::getenv("WAFEX_FBDEV_PATH");
  if (!FbPath || FbPath[0] == '\0') {
    FbPath = "/dev/fb0";
  }
  const int FbFd = ::open(FbPath, O_RDWR | O_CLOEXEC);
  if (FbFd < 0) {
    return -errno;
  }

  DisplaySurfaceState Surface;
  Surface.Region = std::move(Region);
  Surface.Width = Width;
  Surface.Height = Height;
  Surface.Format = Format;
  Surface.StrideBytes = StrideBytes;
  Surface.IsLinuxDevice = true;
  Surface.FbFd = FbFd;

  struct fb_var_screeninfo VInfo {};
  struct fb_fix_screeninfo FInfo {};
  if (::ioctl(FbFd, FBIOGET_VSCREENINFO, &VInfo) == 0) {
    if (VInfo.xres != Width || VInfo.yres != Height || VInfo.bits_per_pixel != 32) {
      struct fb_var_screeninfo Desired = VInfo;
      Desired.xres = Width;
      Desired.yres = Height;
      Desired.xres_virtual = Width;
      Desired.yres_virtual = Height;
      Desired.bits_per_pixel = 32;
      if (::ioctl(FbFd, FBIOPUT_VSCREENINFO, &Desired) == 0) {
        ::ioctl(FbFd, FBIOGET_VSCREENINFO, &VInfo);
      }
    }
    if (::ioctl(FbFd, FBIOGET_FSCREENINFO, &FInfo) == 0 && FInfo.line_length > 0 && VInfo.yres > 0) {
      Surface.HasFbIoctl = true;
      Surface.FbWidth = VInfo.xres;
      Surface.FbHeight = VInfo.yres;
      Surface.FbStride = FInfo.line_length;
      Surface.FbMapBytes = FInfo.smem_len ? static_cast<size_t>(FInfo.smem_len)
                                          : static_cast<size_t>(Surface.FbStride) * Surface.FbHeight;
      Surface.CachedVarInfo = VInfo;
      Surface.CachedVarInfo.xoffset = 0;
      Surface.CachedVarInfo.yoffset = 0;
      Surface.PixelTransform = SelectFbPixelTransform(VInfo, Format);
    }
  }
  if (!Surface.HasFbIoctl) {
    Surface.FbWidth = Width;
    Surface.FbHeight = Height;
    Surface.FbStride = StrideBytes;
    Surface.FbMapBytes = static_cast<size_t>(StrideBytes) * Height;
  }

  void* Mapped = ::mmap(nullptr, Surface.FbMapBytes, PROT_READ | PROT_WRITE, MAP_SHARED, FbFd, 0);
  if (Mapped != MAP_FAILED) {
    Surface.FbMapped = static_cast<uint8_t*>(Mapped);
  }

  OpenLinuxEvdevDevices(Surface);

  const int32_t Handle = AllocateDeviceHandle();
  if (Handle < 0) {
    DestroyLinuxDisplaySurface(Surface);
    return Handle;
  }
  g_disp_surfaces.emplace(Handle, std::move(Surface));
  return Handle;
}

int32_t PresentLinuxDisplaySurface(DisplaySurfaceState& Surface, uint32_t X, uint32_t Y, uint32_t W, uint32_t H,
                                   uint32_t Flags) noexcept {
  const uint8_t* SrcBase = reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(Surface.Region.HostPtr));
  if (!SrcBase) {
    return -EFAULT;
  }

  const bool Full = (Flags & FEX_DISP_PRESENT_FULL) != 0 || W == 0 || H == 0;
  const uint32_t StartX = Full ? 0 : std::min(X, Surface.Width);
  const uint32_t StartY = Full ? 0 : std::min(Y, Surface.Height);
  const uint32_t CopyW = std::min(Full ? Surface.Width : W,
                                  std::min(Surface.Width, Surface.FbWidth) - std::min(StartX, std::min(Surface.Width, Surface.FbWidth)));
  const uint32_t CopyH = std::min(Full ? Surface.Height : H,
                                  std::min(Surface.Height, Surface.FbHeight) - std::min(StartY, std::min(Surface.Height, Surface.FbHeight)));
  const size_t RowBytes = static_cast<size_t>(CopyW) * 4u;

  if (RowBytes > 0 && CopyH > 0) {
    if (Surface.FbMapped != nullptr) {
      if (StartX == 0 && CopyW == Surface.Width && Surface.StrideBytes == Surface.FbStride &&
          static_cast<size_t>(StartY + CopyH) * Surface.FbStride <= Surface.FbMapBytes &&
          static_cast<size_t>(StartY + CopyH) * Surface.StrideBytes <= Surface.Region.Bytes) {
        const size_t Off = static_cast<size_t>(StartY) * Surface.FbStride;
        CopyPixelsRow(Surface.FbMapped + Off, SrcBase + Off, static_cast<size_t>(CopyH) * Surface.FbStride,
                      Surface.PixelTransform);
      } else {
        for (uint32_t Row = 0; Row < CopyH; ++Row) {
          const size_t SrcOff = static_cast<size_t>(StartY + Row) * Surface.StrideBytes + static_cast<size_t>(StartX) * 4u;
          const size_t DstOff = static_cast<size_t>(StartY + Row) * Surface.FbStride + static_cast<size_t>(StartX) * 4u;
          if (DstOff + RowBytes <= Surface.FbMapBytes && SrcOff + RowBytes <= Surface.Region.Bytes) {
            CopyPixelsRow(Surface.FbMapped + DstOff, SrcBase + SrcOff, RowBytes, Surface.PixelTransform);
          }
        }
      }
    } else {
      std::vector<uint8_t> RowBuf;
      const bool NeedsTransform = Surface.PixelTransform != FbPixelTransform::Copy;
      if (NeedsTransform) {
        RowBuf.resize(RowBytes);
      }
      for (uint32_t Row = 0; Row < CopyH; ++Row) {
        const size_t SrcOff = static_cast<size_t>(StartY + Row) * Surface.StrideBytes + static_cast<size_t>(StartX) * 4u;
        const size_t DstOff = static_cast<size_t>(StartY + Row) * Surface.FbStride + static_cast<size_t>(StartX) * 4u;
        if (SrcOff + RowBytes <= Surface.Region.Bytes) {
          const uint8_t* WritePtr = SrcBase + SrcOff;
          if (NeedsTransform) {
            CopyPixelsRow(RowBuf.data(), WritePtr, RowBytes, Surface.PixelTransform);
            WritePtr = RowBuf.data();
          }
          const int32_t WriteRc = PwriteAll(Surface.FbFd, WritePtr, RowBytes, static_cast<off_t>(DstOff));
          if (WriteRc < 0) {
            return WriteRc;
          }
        }
      }
    }
  }

  if (Surface.HasFbIoctl) {
    ::ioctl(Surface.FbFd, FBIOPAN_DISPLAY, &Surface.CachedVarInfo);
  }
  return 0;
}

void UpdateModifierMask(uint8_t& Mask, uint16_t Code, int32_t Value) noexcept {
  uint8_t Bit = 0;
  switch (Code) {
    case KEY_LEFTSHIFT:
      Bit = 1u << 0;
      break;
    case KEY_RIGHTSHIFT:
      Bit = 1u << 1;
      break;
    case KEY_LEFTCTRL:
      Bit = 1u << 2;
      break;
    case KEY_RIGHTCTRL:
      Bit = 1u << 3;
      break;
    case KEY_LEFTALT:
      Bit = 1u << 4;
      break;
    case KEY_RIGHTALT:
      Bit = 1u << 5;
      break;
    case KEY_LEFTMETA:
      Bit = 1u << 6;
      break;
    case KEY_RIGHTMETA:
      Bit = 1u << 7;
      break;
    default:
      return;
  }
  if (Value != 0) {
    Mask |= Bit;
  } else {
    Mask &= static_cast<uint8_t>(~Bit);
  }
}

uint32_t ComputeDispModifiers(uint8_t Mask) noexcept {
  uint32_t Mods = FEX_DISP_MOD_NONE;
  if (Mask & ((1u << 0) | (1u << 1))) {
    Mods |= FEX_DISP_MOD_SHIFT;
  }
  if (Mask & ((1u << 2) | (1u << 3))) {
    Mods |= FEX_DISP_MOD_CTRL;
  }
  if (Mask & ((1u << 4) | (1u << 5))) {
    Mods |= FEX_DISP_MOD_ALT;
  }
  if (Mask & ((1u << 6) | (1u << 7))) {
    Mods |= FEX_DISP_MOD_META;
  }
  return Mods;
}

int32_t PollLinuxDisplayEvents(DisplaySurfaceState& Surface, FexDispEventRing* Ring, uint32_t MaxEvents) noexcept {
  if (!Ring) {
    return -EFAULT;
  }
  if (Surface.EvdevFdCount == 0 || MaxEvents == 0) {
    return 0;
  }

  const uint32_t RawCap = __atomic_load_n(&Ring->capacity, __ATOMIC_RELAXED);
  const uint32_t Cap = (RawCap == 0u || RawCap > FEX_DISP_EVENT_RING_CAPACITY)
                           ? FEX_DISP_EVENT_RING_CAPACITY
                           : RawCap;
  const uint32_t Avail = fex_disp_event_ring_available(Ring);
  const uint32_t RingFree = (Avail < Cap) ? (Cap - Avail) : 0u;
  const uint32_t Limit = std::min(MaxEvents, RingFree);
  if (Limit == 0) {
    return 0;
  }

  int32_t Pushed = 0;
  while (Surface.PendingCount > 0 && static_cast<uint32_t>(Pushed) < Limit) {
    if (!fex_disp_event_ring_push(Ring, &Surface.PendingQueue[Surface.PendingHead])) {
      return Pushed;
    }
    Surface.PendingHead = static_cast<uint8_t>((Surface.PendingHead + 1u) & 63u);
    --Surface.PendingCount;
    ++Pushed;
  }
  if (static_cast<uint32_t>(Pushed) >= Limit) {
    return Pushed;
  }

  bool RingFull = false;
  auto EmitEvent = [&](const FexDispEvent& Ev) {
    if (!RingFull && static_cast<uint32_t>(Pushed) < Limit) {
      if (fex_disp_event_ring_push(Ring, &Ev)) {
        ++Pushed;
        return;
      }
      RingFull = true;
    }
    if (Surface.PendingCount < 64u) {
      const uint8_t Tail = static_cast<uint8_t>((Surface.PendingHead + Surface.PendingCount) & 63u);
      Surface.PendingQueue[Tail] = Ev;
      ++Surface.PendingCount;
    }
  };

  struct input_event Batch[64] {};
  for (size_t FdIdx = 0;
       FdIdx < Surface.EvdevFdCount && static_cast<uint32_t>(Pushed) < Limit && !RingFull && Surface.PendingCount == 0;
       ++FdIdx) {
    const int EvFd = Surface.EvdevFds[FdIdx];
    if (EvFd < 0) {
      continue;
    }
    bool HasPendingMotion = false;
    FexDispEvent PendingMotion {};
    auto FlushPendingMotion = [&]() {
      if (!HasPendingMotion) {
        return;
      }
      HasPendingMotion = false;
      EmitEvent(PendingMotion);
    };

    while (static_cast<uint32_t>(Pushed) < Limit && !RingFull && Surface.PendingCount == 0) {
      ssize_t N = 0;
      do {
        N = ::read(EvFd, Batch, sizeof(Batch));
      } while (N < 0 && errno == EINTR);
      if (N < static_cast<ssize_t>(sizeof(struct input_event))) {
        break;
      }

      const size_t Count = static_cast<size_t>(N) / sizeof(struct input_event);
      for (size_t i = 0; i < Count; ++i) {
        const struct input_event& Ev = Batch[i];
        const uint32_t TimestampMs = static_cast<uint32_t>(
          static_cast<uint64_t>(Ev.input_event_sec) * 1000ull +
          static_cast<uint64_t>(Ev.input_event_usec) / 1000ull);

        if (Ev.type == EV_SYN) {
          if (Ev.code == SYN_REPORT) {
            FlushPendingMotion();
          }
          continue;
        }

        if (Ev.type == EV_REL && (Ev.code == REL_X || Ev.code == REL_Y)) {
          if (!HasPendingMotion) {
            HasPendingMotion = true;
            PendingMotion = {};
            PendingMotion.type = FEX_DISP_EVENT_MOUSE_MOTION;
          }
          if (Ev.code == REL_X) {
            Surface.CursorX = SaturatingAddI32(Surface.CursorX, Ev.value);
            PendingMotion.dx = SaturatingAddI32(PendingMotion.dx, Ev.value);
          } else {
            Surface.CursorY = SaturatingAddI32(Surface.CursorY, Ev.value);
            PendingMotion.dy = SaturatingAddI32(PendingMotion.dy, Ev.value);
          }
          PendingMotion.timestamp_ms = TimestampMs;
          PendingMotion.modifiers = ComputeDispModifiers(Surface.ModKeyMask);
          PendingMotion.x = Surface.CursorX;
          PendingMotion.y = Surface.CursorY;
          continue;
        }

        if (Ev.type == EV_ABS && (Ev.code == ABS_X || Ev.code == ABS_Y)) {
          if (!HasPendingMotion) {
            HasPendingMotion = true;
            PendingMotion = {};
            PendingMotion.type = FEX_DISP_EVENT_MOUSE_MOTION;
          }
          if (Ev.code == ABS_X) {
            PendingMotion.dx = SaturatingAddI32(PendingMotion.dx, SaturatingSubI32(Ev.value, Surface.CursorX));
            Surface.CursorX = Ev.value;
          } else {
            PendingMotion.dy = SaturatingAddI32(PendingMotion.dy, SaturatingSubI32(Ev.value, Surface.CursorY));
            Surface.CursorY = Ev.value;
          }
          PendingMotion.timestamp_ms = TimestampMs;
          PendingMotion.modifiers = ComputeDispModifiers(Surface.ModKeyMask);
          PendingMotion.x = Surface.CursorX;
          PendingMotion.y = Surface.CursorY;
          continue;
        }

        FlushPendingMotion();

        FexDispEvent Out {};
        Out.timestamp_ms = TimestampMs;

        if (Ev.type == EV_KEY) {
          if (Ev.code == BTN_LEFT || Ev.code == BTN_RIGHT || Ev.code == BTN_MIDDLE
#ifdef BTN_SIDE
              || Ev.code == BTN_SIDE
#endif
#ifdef BTN_EXTRA
              || Ev.code == BTN_EXTRA
#endif
          ) {
            Out.type = Ev.value ? FEX_DISP_EVENT_MOUSE_BUTTON_DOWN : FEX_DISP_EVENT_MOUSE_BUTTON_UP;
            if (Ev.code == BTN_LEFT) {
              Out.key_or_button = 1;
            } else if (Ev.code == BTN_RIGHT) {
              Out.key_or_button = 2;
            } else if (Ev.code == BTN_MIDDLE) {
              Out.key_or_button = 3;
            }
#ifdef BTN_SIDE
            else if (Ev.code == BTN_SIDE) {
              Out.key_or_button = 4;
            }
#endif
            else {
              Out.key_or_button = 5;
            }
          } else {
            UpdateModifierMask(Surface.ModKeyMask, Ev.code, Ev.value);
            Out.type = Ev.value ? FEX_DISP_EVENT_KEY_DOWN : FEX_DISP_EVENT_KEY_UP;
            Out.key_or_button = static_cast<int32_t>(Ev.code);
          }
          Out.modifiers = ComputeDispModifiers(Surface.ModKeyMask);
          Out.x = Surface.CursorX;
          Out.y = Surface.CursorY;
        } else if (Ev.type == EV_REL) {
          if (Ev.code == REL_WHEEL) {
            Out.type = FEX_DISP_EVENT_MOUSE_WHEEL;
            Out.modifiers = ComputeDispModifiers(Surface.ModKeyMask);
            Out.x = Surface.CursorX;
            Out.y = Surface.CursorY;
            Out.dy = Ev.value;
          }
#ifdef REL_HWHEEL
          else if (Ev.code == REL_HWHEEL) {
            Out.type = FEX_DISP_EVENT_MOUSE_WHEEL;
            Out.modifiers = ComputeDispModifiers(Surface.ModKeyMask);
            Out.x = Surface.CursorX;
            Out.y = Surface.CursorY;
            Out.dx = Ev.value;
          }
#endif
          else {
            continue;
          }
        } else {
          continue;
        }

        EmitEvent(Out);
      }

      if (N < static_cast<ssize_t>(sizeof(Batch))) {
        break;
      }
    }
    FlushPendingMotion();
  }
  return Pushed;
}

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
    if (Arg0 > UINT32_MAX || Arg1 > UINT32_MAX || Arg2 > UINT32_MAX || Arg4 > UINT32_MAX) {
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
  } else if (Arg0 > UINT32_MAX) {
    Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EINVAL);
    return true;
  } else if (Nr == FEX_SYS_DISP_POLL_EVENTS) {
    if (Arg2 > UINT32_MAX) {
      Frame->State.gregs[FEXCore::X86State::REG_RAX] = NegErrno(EINVAL);
      return true;
    }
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
      const DisplayBackendMode Mode = GetDisplayBackendMode();
      int32_t Handle = -ENOSYS;
      if (Mode != DisplayBackendMode::LinuxDevice) {
        Handle = CallDispCreate(Width, Height, Format, Region.HostPtr, StrideBytes);
        if (Handle >= 1) {
          DisplaySurfaceState Surface;
          Surface.Region = std::move(Region);
          Surface.Width = Width;
          Surface.Height = Height;
          Surface.Format = Format;
          Surface.StrideBytes = StrideBytes;
          g_disp_surfaces.emplace(Handle, std::move(Surface));
          Result = Handle;
          break;
        }
      }
      if (Mode == DisplayBackendMode::LinuxDevice ||
          (Mode == DisplayBackendMode::Auto && Handle == -ENOSYS)) {
        Result = CreateLinuxDisplaySurface(Width, Height, Format, StrideBytes, std::move(Region));
      } else {
        Result = Handle;
      }
      break;
    }
    case FEX_SYS_DISP_SURFACE_DESTROY: {
      const int32_t Handle = static_cast<int32_t>(Arg0);
      auto It = g_disp_surfaces.find(Handle);
      if (It != g_disp_surfaces.end() && It->second.IsLinuxDevice) {
        DestroyLinuxDisplaySurface(It->second);
        g_disp_surfaces.erase(It);
        Result = 0;
      } else {
        Result = CallDispDestroy(Handle);
        if (It != g_disp_surfaces.end()) {
          g_disp_surfaces.erase(It);
        }
      }
      break;
    }
    case FEX_SYS_DISP_SURFACE_PRESENT: {
      const int32_t Handle = static_cast<int32_t>(Arg0);
      auto It = g_disp_surfaces.find(Handle);
      if (It != g_disp_surfaces.end() && It->second.Region.UsesShadow) {
        if (!CopyFromGuest(Frame, It->second.Region.GuestAddr, It->second.Region.Shadow.data(),
                           It->second.Region.Bytes)) {
          Result = -EFAULT;
          break;
        }
      }
      if (It != g_disp_surfaces.end() && It->second.IsLinuxDevice) {
        Result = PresentLinuxDisplaySurface(It->second, static_cast<uint32_t>(Arg1), static_cast<uint32_t>(Arg2),
                                            static_cast<uint32_t>(Arg3), static_cast<uint32_t>(Arg4),
                                            static_cast<uint32_t>(Arg5));
      } else {
        Result = CallDispPresent(Handle, static_cast<uint32_t>(Arg1), static_cast<uint32_t>(Arg2),
                                 static_cast<uint32_t>(Arg3), static_cast<uint32_t>(Arg4),
                                 static_cast<uint32_t>(Arg5));
      }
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
      auto It = g_disp_surfaces.find(Handle);
      int32_t Count = 0;
      if (It != g_disp_surfaces.end() && It->second.IsLinuxDevice) {
        auto* Ring = reinterpret_cast<FexDispEventRing*>(static_cast<uintptr_t>(RingRegion.HostPtr));
        Count = PollLinuxDisplayEvents(It->second, Ring, MaxEvents);
      } else {
        Count = CallDispPollEvents(Handle, RingRegion.HostPtr, MaxEvents);
      }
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
      const GpuBackendMode Mode = GetGpuBackendMode();
      int32_t Ctx = -ENOSYS;
      if (Mode != GpuBackendMode::LinuxDevice) {
        Ctx = CallGpuCreate(DispHandle, State.CmdRing.HostPtr, CmdRingBytes,
                            State.Staging.HostPtr, StagingBytes);
        if (Ctx >= 1) {
          g_gpu_contexts[Ctx] = std::move(State);
          Result = Ctx;
          break;
        }
      }
      if (Mode == GpuBackendMode::LinuxDevice ||
          (Mode == GpuBackendMode::Auto && Ctx == -ENOSYS)) {
        Result = CreateLinuxGpuContext(std::move(State));
      } else {
        Result = Ctx;
      }
      break;
    }
    case FEX_SYS_GPU_CONTEXT_DESTROY: {
      const int32_t Ctx = static_cast<int32_t>(Arg0);
      auto It = g_gpu_contexts.find(Ctx);
      if (It != g_gpu_contexts.end() && It->second.IsLinuxDevice) {
        DestroyLinuxGpuContext(It->second);
        g_gpu_contexts.erase(It);
        Result = 0;
      } else {
        Result = CallGpuDestroy(Ctx);
        if (It != g_gpu_contexts.end()) {
          g_gpu_contexts.erase(It);
        }
      }
      break;
    }
    case FEX_SYS_GPU_SUBMIT: {
      if (Arg1 > UINT32_MAX || Arg2 > UINT32_MAX) {
        Result = -EINVAL;
        break;
      }
      const int32_t Ctx = static_cast<int32_t>(Arg0);
      const uint32_t WriteOffset = static_cast<uint32_t>(Arg1);
      const uint32_t Flags = static_cast<uint32_t>(Arg2);
      auto It = g_gpu_contexts.find(Ctx);
      if (It != g_gpu_contexts.end()) {
        constexpr size_t RingHdrBytes = sizeof(FexGpuCmdRingHeader);
        if (It->second.CmdRing.Bytes <= RingHdrBytes ||
            WriteOffset >= It->second.CmdRing.Bytes - RingHdrBytes) {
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
      if (It != g_gpu_contexts.end() && It->second.IsLinuxDevice) {
        Result = SubmitLinuxGpuCommands(Ctx, It->second, WriteOffset, Flags);
      } else {
        Result = CallGpuSubmit(Ctx, WriteOffset, Flags);
      }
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

  Frame->State.gregs[FEXCore::X86State::REG_RAX] = static_cast<uint64_t>(Result);
  return true;
}

} // namespace FEX::HLE
