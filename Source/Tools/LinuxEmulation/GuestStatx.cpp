// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestStatx.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/GuestPath.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/FileManagement.h"

#include <cerrno>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <linux/limits.h>
#include <sys/stat.h>

namespace FEX::HLE {
namespace {
struct GuestStatxTimestamp {
  int64_t Seconds;
  uint32_t Nanoseconds;
  int32_t Reserved;
};

// Linux x86-64 statx ABI. Keep this independent from the host libc struct so
// host headers cannot change the guest record layout.
struct GuestStatx {
  uint32_t Mask;
  uint32_t BlockSize;
  uint64_t Attributes;
  uint32_t LinkCount;
  uint32_t UID;
  uint32_t GID;
  uint16_t Mode;
  uint16_t Reserved0[1];
  uint64_t Inode;
  uint64_t Size;
  uint64_t Blocks;
  uint64_t AttributesMask;
  GuestStatxTimestamp AccessTime;
  GuestStatxTimestamp BirthTime;
  GuestStatxTimestamp ChangeTime;
  GuestStatxTimestamp ModifyTime;
  uint32_t RDeviceMajor;
  uint32_t RDeviceMinor;
  uint32_t DeviceMajor;
  uint32_t DeviceMinor;
  uint64_t MountID;
  uint32_t DirectIOMemoryAlignment;
  uint32_t DirectIOOffsetAlignment;
  uint64_t SubvolumeID;
  uint32_t AtomicWriteUnitMinimum;
  uint32_t AtomicWriteUnitMaximum;
  uint32_t AtomicWriteSegmentsMaximum;
  uint32_t Reserved1;
  uint64_t Reserved[9];
};

static_assert(sizeof(GuestStatxTimestamp) == 16);
static_assert(sizeof(GuestStatx) == 256);
static_assert(offsetof(GuestStatx, Attributes) == 0x08);
static_assert(offsetof(GuestStatx, Inode) == 0x20);
static_assert(offsetof(GuestStatx, AccessTime) == 0x40);
static_assert(offsetof(GuestStatx, RDeviceMajor) == 0x80);
static_assert(offsetof(GuestStatx, MountID) == 0x90);
static_assert(offsetof(GuestStatx, SubvolumeID) == 0xa0);
static_assert(offsetof(GuestStatx, AtomicWriteUnitMinimum) == 0xa8);
static_assert(offsetof(GuestStatx, Reserved) == 0xb8);
static_assert(sizeof(void*) == sizeof(uint64_t), "Wasm x86-64 statx ABI requires 64-bit pointers");
static_assert(std::endian::native == std::endian::little, "Wasm x86-64 statx ABI is little-endian");
static_assert(sizeof(struct statx) == sizeof(GuestStatx));
static_assert(offsetof(struct statx, stx_mask) == 0x00);
static_assert(offsetof(struct statx, stx_attributes) == 0x08);
static_assert(offsetof(struct statx, stx_ino) == 0x20);
static_assert(offsetof(struct statx, stx_atime) == 0x40);
static_assert(offsetof(struct statx, stx_rdev_major) == 0x80);
static_assert(offsetof(struct statx, stx_mnt_id) == 0x90);
static_assert(offsetof(struct statx, stx_subvol) == 0xa0);

uint64_t ErrorResult(int Error) noexcept {
  return static_cast<uint64_t>(-Error);
}

uint64_t CopyStatxToGuest(uint64_t GuestOutput, const struct statx& Host) noexcept {
  if (GuestOutput == 0 || GuestOutput > UINTPTR_MAX - sizeof(GuestStatx)) {
    return ErrorResult(EFAULT);
  }
  GuestStatx Guest;
  std::memcpy(&Guest, &Host, sizeof(Guest));
  const int CopyError = Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<uintptr_t>(GuestOutput)), &Guest, sizeof(Guest));
  return CopyError == 0 ? 0 : ErrorResult(CopyError);
}
} // namespace

uint64_t WafexStatx(FEXCore::Core::CpuStateFrame* Frame, FileManager* Manager, int DirFD, uint64_t GuestPath, int Flags, uint32_t Mask,
                      uint64_t GuestOutput) {
  if (Frame == nullptr || Manager == nullptr || (GuestPath == 0 && (Flags & AT_EMPTY_PATH) == 0)) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if ((Flags & AT_EMPTY_PATH) != 0) {
    bool EmptyPath = (GuestPath == 0);
    if (!EmptyPath) {
      char FirstByte = '\0';
      if (Wasm64CopyFromUser(&FirstByte, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestPath)), 1) != 0) {
        return ErrorResult(EFAULT);
      }
      EmptyPath = (FirstByte == '\0');
    }
    if (EmptyPath) {
      struct statx HostStatx {};
      errno = 0;
      if (::statx(DirFD, "", Flags, Mask, &HostStatx) == -1) {
        const int Error = errno;
        return ErrorResult(Error != 0 ? Error : EIO);
      }
      return CopyStatxToGuest(GuestOutput, HostStatx);
    }
  }

  char HostPath[PATH_MAX];
  const int PathError = WafexCopyGuestPath(Frame, GuestPath, HostPath, sizeof(HostPath));
  if (PathError != 0) {
    return ErrorResult(PathError);
  }

  struct statx HostStatx {};
  errno = 0;
  const uint64_t Result = Manager->Statx(DirFD, HostPath, Flags, Mask, &HostStatx);
  if (Result == static_cast<uint64_t>(-1)) {
    const int Error = errno;
    return ErrorResult(Error != 0 ? Error : EIO);
  }

  return CopyStatxToGuest(GuestOutput, HostStatx);
}
} // namespace FEX::HLE
