// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSharedMemoryControl.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <asm/shmbuf.h>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <bit>
#include <linux/shm.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little);

static_assert(sizeof(struct ipc64_perm) == 48);
static_assert(offsetof(struct ipc64_perm, key) == 0);
static_assert(offsetof(struct ipc64_perm, uid) == 4);
static_assert(offsetof(struct ipc64_perm, gid) == 8);
static_assert(offsetof(struct ipc64_perm, cuid) == 12);
static_assert(offsetof(struct ipc64_perm, cgid) == 16);
static_assert(offsetof(struct ipc64_perm, mode) == 20);
static_assert(offsetof(struct ipc64_perm, seq) == 24);
static_assert(offsetof(struct ipc64_perm, __unused1) == 32);
static_assert(offsetof(struct ipc64_perm, __unused2) == 40);

// The 64-bit generic x86 UAPI layout is also used by the wasm64 Linux target.
static_assert(sizeof(struct shmid64_ds) == 112);
static_assert(offsetof(struct shmid64_ds, shm_perm) == 0);
static_assert(offsetof(struct shmid64_ds, shm_segsz) == 48);
static_assert(offsetof(struct shmid64_ds, shm_atime) == 56);
static_assert(offsetof(struct shmid64_ds, shm_dtime) == 64);
static_assert(offsetof(struct shmid64_ds, shm_ctime) == 72);
static_assert(offsetof(struct shmid64_ds, shm_cpid) == 80);
static_assert(offsetof(struct shmid64_ds, shm_lpid) == 84);
static_assert(offsetof(struct shmid64_ds, shm_nattch) == 88);
static_assert(offsetof(struct shmid64_ds, __unused4) == 96);
static_assert(offsetof(struct shmid64_ds, __unused5) == 104);

static_assert(sizeof(struct shminfo64) == 72);
static_assert(offsetof(struct shminfo64, shmmax) == 0);
static_assert(offsetof(struct shminfo64, shmmin) == 8);
static_assert(offsetof(struct shminfo64, shmmni) == 16);
static_assert(offsetof(struct shminfo64, shmseg) == 24);
static_assert(offsetof(struct shminfo64, shmall) == 32);
static_assert(offsetof(struct shminfo64, __unused1) == 40);
static_assert(offsetof(struct shminfo64, __unused4) == 64);

static_assert(sizeof(struct shm_info) == 48);
static_assert(offsetof(struct shm_info, used_ids) == 0);
static_assert(offsetof(struct shm_info, shm_tot) == 8);
static_assert(offsetof(struct shm_info, shm_rss) == 16);
static_assert(offsetof(struct shm_info, shm_swp) == 24);
static_assert(offsetof(struct shm_info, swap_attempts) == 32);
static_assert(offsetof(struct shm_info, swap_successes) == 40);

struct IpcPerm32Wire {
  std::uint32_t key;
  std::uint16_t uid;
  std::uint16_t gid;
  std::uint16_t cuid;
  std::uint16_t cgid;
  std::uint16_t mode;
  std::uint16_t seq;
};

struct IpcPerm64Wire {
  std::uint32_t key;
  std::uint32_t uid;
  std::uint32_t gid;
  std::uint32_t cuid;
  std::uint32_t cgid;
  std::uint16_t mode;
  std::uint16_t pad1;
  std::uint16_t seq;
  std::uint16_t pad2;
  std::uint32_t unused[2];
};

struct ShmidDS32Wire {
  IpcPerm32Wire shm_perm;
  std::int32_t shm_segsz;
  std::int32_t shm_atime;
  std::int32_t shm_dtime;
  std::int32_t shm_ctime;
  std::uint16_t shm_cpid;
  std::uint16_t shm_lpid;
  std::uint16_t shm_nattch;
  std::uint16_t shm_unused;
  std::uint32_t shm_unused2;
  std::uint32_t shm_unused3;
};

struct ShmidDS64Wire {
  IpcPerm64Wire shm_perm;
  std::uint32_t shm_segsz;
  std::uint32_t shm_atime;
  std::uint32_t shm_atime_high;
  std::uint32_t shm_dtime;
  std::uint32_t shm_dtime_high;
  std::uint32_t shm_ctime;
  std::uint32_t shm_ctime_high;
  std::int32_t shm_cpid;
  std::int32_t shm_lpid;
  std::uint32_t shm_nattch;
  std::uint32_t shm_unused4;
  std::uint32_t shm_unused5;
};

struct Shminfo32Wire {
  std::uint32_t shmmax;
  std::uint32_t shmmin;
  std::uint32_t shmmni;
  std::uint32_t shmseg;
  std::uint32_t shmall;
};

struct Shminfo64Wire {
  std::uint32_t shmmax;
  std::uint32_t shmmin;
  std::uint32_t shmmni;
  std::uint32_t shmseg;
  std::uint32_t shmall;
  std::uint32_t unused[4];
};

struct ShmInfo32Wire {
  std::int32_t used_ids;
  std::uint32_t shm_tot;
  std::uint32_t shm_rss;
  std::uint32_t shm_swp;
  std::uint32_t swap_attempts;
  std::uint32_t swap_successes;
};

// x86 compat SysV IPC wire layouts consumed by the x32 shmctl adapter.
static_assert(sizeof(IpcPerm32Wire) == 16);
static_assert(offsetof(IpcPerm32Wire, key) == 0);
static_assert(offsetof(IpcPerm32Wire, uid) == 4);
static_assert(offsetof(IpcPerm32Wire, gid) == 6);
static_assert(offsetof(IpcPerm32Wire, cuid) == 8);
static_assert(offsetof(IpcPerm32Wire, cgid) == 10);
static_assert(offsetof(IpcPerm32Wire, mode) == 12);
static_assert(offsetof(IpcPerm32Wire, seq) == 14);
static_assert(sizeof(ShmidDS32Wire) == 48);
static_assert(offsetof(ShmidDS32Wire, shm_perm) == 0);
static_assert(offsetof(ShmidDS32Wire, shm_segsz) == 16);
static_assert(offsetof(ShmidDS32Wire, shm_atime) == 20);
static_assert(offsetof(ShmidDS32Wire, shm_dtime) == 24);
static_assert(offsetof(ShmidDS32Wire, shm_ctime) == 28);
static_assert(offsetof(ShmidDS32Wire, shm_cpid) == 32);
static_assert(offsetof(ShmidDS32Wire, shm_lpid) == 34);
static_assert(offsetof(ShmidDS32Wire, shm_nattch) == 36);
static_assert(offsetof(ShmidDS32Wire, shm_unused) == 38);
static_assert(offsetof(ShmidDS32Wire, shm_unused2) == 40);
static_assert(offsetof(ShmidDS32Wire, shm_unused3) == 44);
static_assert(sizeof(IpcPerm64Wire) == 36);
static_assert(offsetof(IpcPerm64Wire, key) == 0);
static_assert(offsetof(IpcPerm64Wire, uid) == 4);
static_assert(offsetof(IpcPerm64Wire, gid) == 8);
static_assert(offsetof(IpcPerm64Wire, cuid) == 12);
static_assert(offsetof(IpcPerm64Wire, cgid) == 16);
static_assert(offsetof(IpcPerm64Wire, mode) == 20);
static_assert(offsetof(IpcPerm64Wire, pad1) == 22);
static_assert(offsetof(IpcPerm64Wire, seq) == 24);
static_assert(offsetof(IpcPerm64Wire, pad2) == 26);
static_assert(offsetof(IpcPerm64Wire, unused) == 28);
static_assert(sizeof(ShmidDS64Wire) == 84);
static_assert(offsetof(ShmidDS64Wire, shm_perm) == 0);
static_assert(offsetof(ShmidDS64Wire, shm_segsz) == 36);
static_assert(offsetof(ShmidDS64Wire, shm_atime) == 40);
static_assert(offsetof(ShmidDS64Wire, shm_atime_high) == 44);
static_assert(offsetof(ShmidDS64Wire, shm_dtime) == 48);
static_assert(offsetof(ShmidDS64Wire, shm_dtime_high) == 52);
static_assert(offsetof(ShmidDS64Wire, shm_ctime) == 56);
static_assert(offsetof(ShmidDS64Wire, shm_ctime_high) == 60);
static_assert(offsetof(ShmidDS64Wire, shm_cpid) == 64);
static_assert(offsetof(ShmidDS64Wire, shm_lpid) == 68);
static_assert(offsetof(ShmidDS64Wire, shm_nattch) == 72);
static_assert(offsetof(ShmidDS64Wire, shm_unused4) == 76);
static_assert(offsetof(ShmidDS64Wire, shm_unused5) == 80);
static_assert(sizeof(Shminfo32Wire) == 20);
static_assert(sizeof(Shminfo64Wire) == 36);
static_assert(sizeof(ShmInfo32Wire) == 24);

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::uint64_t SyscallError() noexcept {
  const int Error = errno;
  return ErrorResult(Error != 0 ? Error : EIO);
}

bool IsError(std::uint64_t Result) noexcept {
  return static_cast<std::int64_t>(Result) < 0;
}

const void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address));
}

void* GuestWritablePointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address));
}

bool GuestRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

std::uint64_t RawShmctl(std::int32_t ShmID, std::int32_t Command, const void* Buffer) noexcept {
  // The x86-64 syscall entry supplies IPC_64 itself. Preserve the command
  // exactly and pass only a host-owned pointer (or null), never GuestBuffer.
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_shmctl, ShmID, Command, static_cast<long>(reinterpret_cast<std::uintptr_t>(Buffer)));
  return Result == -1 ? SyscallError() : static_cast<std::uint64_t>(Result);
}

std::uint64_t SharedMemoryControl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ShmID, std::int32_t Command,
                                  std::uint64_t GuestBuffer) {
  // ksys_shmctl performs these checks before command dispatch or buffer access.
  if (ShmID < 0 || Command < 0) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  switch (Command) {
  case IPC_STAT:
  case SHM_STAT:
  case SHM_STAT_ANY: {
    struct shmid64_ds Information {};
    const std::uint64_t Result = RawShmctl(ShmID, Command, &Information);
    if (IsError(Result)) {
      return Result;
    }
    if (!GuestRangeFits(GuestBuffer, sizeof(Information)) ||
        Wasm64CopyToUser(GuestWritablePointer(GuestBuffer), &Information, sizeof(Information)) != 0) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }
  case IPC_INFO: {
    struct shminfo64 Information {};
    const std::uint64_t Result = RawShmctl(ShmID, Command, &Information);
    if (IsError(Result)) {
      return Result;
    }
    if (!GuestRangeFits(GuestBuffer, sizeof(Information)) ||
        Wasm64CopyToUser(GuestWritablePointer(GuestBuffer), &Information, sizeof(Information)) != 0) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }
  case SHM_INFO: {
    struct shm_info Information {};
    const std::uint64_t Result = RawShmctl(ShmID, Command, &Information);
    if (IsError(Result)) {
      return Result;
    }
    if (!GuestRangeFits(GuestBuffer, sizeof(Information)) ||
        Wasm64CopyToUser(GuestWritablePointer(GuestBuffer), &Information, sizeof(Information)) != 0) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }
  case IPC_SET: {
    struct shmid64_ds GuestInformation {};
    if (!GuestRangeFits(GuestBuffer, sizeof(GuestInformation)) ||
        Wasm64CopyFromUser(&GuestInformation, GuestPointer(GuestBuffer), sizeof(GuestInformation)) != 0) {
      return ErrorResult(EFAULT);
    }

    // Linux copies the full ABI object before ID/permission checks, but
    // shmctl_down consumes only these three permission fields.
    struct shmid64_ds HostInformation {};
    HostInformation.shm_perm.uid = GuestInformation.shm_perm.uid;
    HostInformation.shm_perm.gid = GuestInformation.shm_perm.gid;
    HostInformation.shm_perm.mode = GuestInformation.shm_perm.mode;
    return RawShmctl(ShmID, Command, &HostInformation);
  }
  case IPC_RMID:
  case SHM_LOCK:
  case SHM_UNLOCK:
  default:
    // These commands have no user buffer. Unknown commands are also delegated
    // so the kernel returns its EINVAL after the standard negative checks.
    return RawShmctl(ShmID, Command, nullptr);
  }
}

std::uint64_t SharedMemoryControl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ShmID,
                                   std::int32_t GuestCommand, std::uint32_t GuestBuffer, bool Direct = false) {
  if (ShmID < 0 || GuestCommand < 0) {
    return ErrorResult(EINVAL);
  }
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // The old ipc multiplexer encodes IPC_64 in cmd. The direct syscall fixes
  // the structure version separately and passes cmd unchanged.
  constexpr std::int32_t IPC64CommandBit = 0x100;
  const std::int32_t Version = Direct ? IPC64CommandBit : GuestCommand & IPC64CommandBit;
  const std::int32_t Command = Direct ? GuestCommand : GuestCommand & ~IPC64CommandBit;
  const void* GuestReadPointer = GuestPointer(GuestBuffer);
  void* GuestWritePointer = GuestWritablePointer(GuestBuffer);

  switch (Command) {
  case IPC_STAT:
  case SHM_STAT:
  case SHM_STAT_ANY: {
    struct shmid64_ds Information {};
    const std::uint64_t Result = RawShmctl(ShmID, Command, &Information);
    if (IsError(Result)) {
      return Result;
    }
    if (Version == 0) {
      ShmidDS32Wire GuestInformation {};
      GuestInformation.shm_perm = {
        static_cast<std::uint32_t>(Information.shm_perm.key),
        static_cast<std::uint16_t>(Information.shm_perm.uid),
        static_cast<std::uint16_t>(Information.shm_perm.gid),
        static_cast<std::uint16_t>(Information.shm_perm.cuid),
        static_cast<std::uint16_t>(Information.shm_perm.cgid),
        static_cast<std::uint16_t>(Information.shm_perm.mode),
        static_cast<std::uint16_t>(Information.shm_perm.seq),
      };
      GuestInformation.shm_segsz = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Information.shm_segsz));
      GuestInformation.shm_atime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Information.shm_atime));
      GuestInformation.shm_dtime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Information.shm_dtime));
      GuestInformation.shm_ctime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Information.shm_ctime));
      GuestInformation.shm_cpid = static_cast<std::uint16_t>(Information.shm_cpid);
      GuestInformation.shm_lpid = static_cast<std::uint16_t>(Information.shm_lpid);
      GuestInformation.shm_nattch = static_cast<std::uint16_t>(Information.shm_nattch);
      if (!GuestRangeFits(GuestBuffer, sizeof(GuestInformation)) ||
          Wasm64CopyToUser(GuestWritePointer, &GuestInformation, sizeof(GuestInformation)) != 0) {
        return ErrorResult(EFAULT);
      }
    } else {
      ShmidDS64Wire GuestInformation {};
      GuestInformation.shm_perm = {
        static_cast<std::uint32_t>(Information.shm_perm.key),
        Information.shm_perm.uid,
        Information.shm_perm.gid,
        Information.shm_perm.cuid,
        Information.shm_perm.cgid,
        static_cast<std::uint16_t>(Information.shm_perm.mode),
        0,
        static_cast<std::uint16_t>(Information.shm_perm.seq),
        0,
        {0, 0},
      };
      GuestInformation.shm_segsz = static_cast<std::uint32_t>(Information.shm_segsz);
      GuestInformation.shm_atime = static_cast<std::uint32_t>(Information.shm_atime);
      GuestInformation.shm_atime_high = static_cast<std::uint32_t>(Information.shm_atime >> 32);
      GuestInformation.shm_dtime = static_cast<std::uint32_t>(Information.shm_dtime);
      GuestInformation.shm_dtime_high = static_cast<std::uint32_t>(Information.shm_dtime >> 32);
      GuestInformation.shm_ctime = static_cast<std::uint32_t>(Information.shm_ctime);
      GuestInformation.shm_ctime_high = static_cast<std::uint32_t>(Information.shm_ctime >> 32);
      GuestInformation.shm_cpid = Information.shm_cpid;
      GuestInformation.shm_lpid = Information.shm_lpid;
      GuestInformation.shm_nattch = static_cast<std::uint32_t>(Information.shm_nattch);
      if (!GuestRangeFits(GuestBuffer, sizeof(GuestInformation)) ||
          Wasm64CopyToUser(GuestWritePointer, &GuestInformation, sizeof(GuestInformation)) != 0) {
        return ErrorResult(EFAULT);
      }
    }
    return Result;
  }
  case IPC_INFO: {
    struct shminfo64 Information {};
    const std::uint64_t Result = RawShmctl(ShmID, Command, &Information);
    if (IsError(Result)) {
      return Result;
    }
    if (Version == 0) {
      const Shminfo32Wire GuestInformation {
        static_cast<std::uint32_t>(Information.shmmax),
        static_cast<std::uint32_t>(Information.shmmin),
        static_cast<std::uint32_t>(Information.shmmni),
        static_cast<std::uint32_t>(Information.shmseg),
        static_cast<std::uint32_t>(Information.shmall),
      };
      if (!GuestRangeFits(GuestBuffer, sizeof(GuestInformation)) ||
          Wasm64CopyToUser(GuestWritePointer, &GuestInformation, sizeof(GuestInformation)) != 0) {
        return ErrorResult(EFAULT);
      }
    } else {
      const Shminfo64Wire GuestInformation {
        static_cast<std::uint32_t>(Information.shmmax),
        static_cast<std::uint32_t>(Information.shmmin),
        static_cast<std::uint32_t>(Information.shmmni),
        static_cast<std::uint32_t>(Information.shmseg),
        static_cast<std::uint32_t>(Information.shmall),
        {0, 0, 0, 0},
      };
      if (!GuestRangeFits(GuestBuffer, sizeof(GuestInformation)) ||
          Wasm64CopyToUser(GuestWritePointer, &GuestInformation, sizeof(GuestInformation)) != 0) {
        return ErrorResult(EFAULT);
      }
    }
    return Result;
  }
  case SHM_INFO: {
    struct shm_info Information {};
    const std::uint64_t Result = RawShmctl(ShmID, Command, &Information);
    if (IsError(Result)) {
      return Result;
    }
    const ShmInfo32Wire GuestInformation {
      Information.used_ids,
      static_cast<std::uint32_t>(Information.shm_tot),
      static_cast<std::uint32_t>(Information.shm_rss),
      static_cast<std::uint32_t>(Information.shm_swp),
      static_cast<std::uint32_t>(Information.swap_attempts),
      static_cast<std::uint32_t>(Information.swap_successes),
    };
    if (!GuestRangeFits(GuestBuffer, sizeof(GuestInformation)) ||
        Wasm64CopyToUser(GuestWritePointer, &GuestInformation, sizeof(GuestInformation)) != 0) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }
  case IPC_SET: {
    if (Version == 0) {
      IpcPerm32Wire GuestPermissions {};
      if (!GuestRangeFits(GuestBuffer, sizeof(GuestPermissions)) ||
          Wasm64CopyFromUser(&GuestPermissions, GuestReadPointer, sizeof(GuestPermissions)) != 0) {
        return ErrorResult(EFAULT);
      }
      struct shmid64_ds HostInformation {};
      HostInformation.shm_perm.uid = GuestPermissions.uid;
      HostInformation.shm_perm.gid = GuestPermissions.gid;
      HostInformation.shm_perm.mode = GuestPermissions.mode;
      return RawShmctl(ShmID, Command, &HostInformation);
    }

    IpcPerm64Wire GuestPermissions {};
    if (!GuestRangeFits(GuestBuffer, sizeof(GuestPermissions)) ||
        Wasm64CopyFromUser(&GuestPermissions, GuestReadPointer, sizeof(GuestPermissions)) != 0) {
      return ErrorResult(EFAULT);
    }
    struct shmid64_ds HostInformation {};
    HostInformation.shm_perm.uid = GuestPermissions.uid;
    HostInformation.shm_perm.gid = GuestPermissions.gid;
    HostInformation.shm_perm.mode = GuestPermissions.mode;
    return RawShmctl(ShmID, Command, &HostInformation);
  }
  case IPC_RMID:
  case SHM_LOCK:
  case SHM_UNLOCK:
  default:
    return RawShmctl(ShmID, Command, nullptr);
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestShmctl64(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ShmID,
                                                                       std::int32_t Command, std::uint64_t GuestBuffer) {
  return SharedMemoryControl(Frame, ShmID, Command, GuestBuffer);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestShmctl32(FEXCore::Core::CpuStateFrame* Frame, std::int32_t ShmID,
                                                                       std::int32_t GuestCommand, std::uint32_t GuestBuffer) {
  return SharedMemoryControl32(Frame, ShmID, GuestCommand, GuestBuffer);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestShmctlDirect32(FEXCore::Core::CpuStateFrame* Frame,
                                                                             std::int32_t ShmID,
                                                                             std::int32_t Command,
                                                                             std::uint32_t GuestBuffer) {
  // The direct compat shmctl entry fixes IPC_64 separately from cmd and does
  // not parse/remove IPC_64 from the command value.
  return SharedMemoryControl32(Frame, ShmID, Command, GuestBuffer, true);
}
