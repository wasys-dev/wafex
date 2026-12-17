// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestSemaphoreControl.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <asm/sembuf.h>

namespace {
struct X86_64Ipc64Permission {
  std::uint32_t Key;
  std::uint32_t UID;
  std::uint32_t GID;
  std::uint32_t CreatorUID;
  std::uint32_t CreatorGID;
  std::uint16_t Mode;
  std::uint16_t Pad1;
  std::uint16_t Sequence;
  std::uint16_t Pad2;
  std::uint64_t Unused1;
  std::uint64_t Unused2;
};

struct X86_64Semid64DS {
  X86_64Ipc64Permission Permission;
  std::int64_t OperationTime;
  std::uint64_t Unused1;
  std::int64_t ChangeTime;
  std::uint64_t Unused2;
  std::uint64_t SemaphoreCount;
  std::uint64_t Unused3;
  std::uint64_t Unused4;
};

struct X86_64SemInfo {
  std::int32_t SemaphoreMap;
  std::int32_t SemaphoreSetCount;
  std::int32_t SemaphoreCount;
  std::int32_t UndoStructureCount;
  std::int32_t SemaphoresPerSet;
  std::int32_t OperationsPerCall;
  std::int32_t UndoEntriesPerProcess;
  std::int32_t SemaphoreSetCountInUse;
  std::int32_t MaximumSemaphoreValue;
  std::int32_t MaximumAdjustment;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(std::endian::native == std::endian::little);

static_assert(sizeof(X86_64Ipc64Permission) == 48);
static_assert(offsetof(X86_64Ipc64Permission, Key) == 0);
static_assert(offsetof(X86_64Ipc64Permission, UID) == 4);
static_assert(offsetof(X86_64Ipc64Permission, GID) == 8);
static_assert(offsetof(X86_64Ipc64Permission, CreatorUID) == 12);
static_assert(offsetof(X86_64Ipc64Permission, CreatorGID) == 16);
static_assert(offsetof(X86_64Ipc64Permission, Mode) == 20);
static_assert(offsetof(X86_64Ipc64Permission, Pad1) == 22);
static_assert(offsetof(X86_64Ipc64Permission, Sequence) == 24);
static_assert(offsetof(X86_64Ipc64Permission, Pad2) == 26);
static_assert(offsetof(X86_64Ipc64Permission, Unused1) == 32);
static_assert(offsetof(X86_64Ipc64Permission, Unused2) == 40);

static_assert(sizeof(X86_64Semid64DS) == 104);
static_assert(offsetof(X86_64Semid64DS, Permission) == 0);
static_assert(offsetof(X86_64Semid64DS, OperationTime) == 48);
static_assert(offsetof(X86_64Semid64DS, Unused1) == 56);
static_assert(offsetof(X86_64Semid64DS, ChangeTime) == 64);
static_assert(offsetof(X86_64Semid64DS, Unused2) == 72);
static_assert(offsetof(X86_64Semid64DS, SemaphoreCount) == 80);
static_assert(offsetof(X86_64Semid64DS, Unused3) == 88);
static_assert(offsetof(X86_64Semid64DS, Unused4) == 96);

static_assert(sizeof(X86_64SemInfo) == 40);
static_assert(offsetof(X86_64SemInfo, SemaphoreMap) == 0);
static_assert(offsetof(X86_64SemInfo, SemaphoreSetCount) == 4);
static_assert(offsetof(X86_64SemInfo, SemaphoreCount) == 8);
static_assert(offsetof(X86_64SemInfo, UndoStructureCount) == 12);
static_assert(offsetof(X86_64SemInfo, SemaphoresPerSet) == 16);
static_assert(offsetof(X86_64SemInfo, OperationsPerCall) == 20);
static_assert(offsetof(X86_64SemInfo, UndoEntriesPerProcess) == 24);
static_assert(offsetof(X86_64SemInfo, SemaphoreSetCountInUse) == 28);
static_assert(offsetof(X86_64SemInfo, MaximumSemaphoreValue) == 32);
static_assert(offsetof(X86_64SemInfo, MaximumAdjustment) == 36);

static_assert(sizeof(struct seminfo) == sizeof(X86_64SemInfo));
static_assert(offsetof(struct seminfo, semmap) == offsetof(X86_64SemInfo, SemaphoreMap));
static_assert(offsetof(struct seminfo, semmni) == offsetof(X86_64SemInfo, SemaphoreSetCount));
static_assert(offsetof(struct seminfo, semmns) == offsetof(X86_64SemInfo, SemaphoreCount));
static_assert(offsetof(struct seminfo, semmnu) == offsetof(X86_64SemInfo, UndoStructureCount));
static_assert(offsetof(struct seminfo, semmsl) == offsetof(X86_64SemInfo, SemaphoresPerSet));
static_assert(offsetof(struct seminfo, semopm) == offsetof(X86_64SemInfo, OperationsPerCall));
static_assert(offsetof(struct seminfo, semume) == offsetof(X86_64SemInfo, UndoEntriesPerProcess));
static_assert(offsetof(struct seminfo, semusz) == offsetof(X86_64SemInfo, SemaphoreSetCountInUse));
static_assert(offsetof(struct seminfo, semvmx) == offsetof(X86_64SemInfo, MaximumSemaphoreValue));
static_assert(offsetof(struct seminfo, semaem) == offsetof(X86_64SemInfo, MaximumAdjustment));

static_assert(offsetof(struct ipc64_perm, uid) == offsetof(X86_64Ipc64Permission, UID));
static_assert(offsetof(struct ipc64_perm, gid) == offsetof(X86_64Ipc64Permission, GID));
static_assert(offsetof(struct ipc64_perm, mode) == offsetof(X86_64Ipc64Permission, Mode));
static_assert(sizeof(struct ipc64_perm) == sizeof(X86_64Ipc64Permission));

#if defined(ARCHITECTURE_wasm64)
// The syscall host is Linux Wasm64's generic 64-bit IPC ABI, not x86-64's
// padded IPC timestamp ABI represented above.
static_assert(sizeof(struct semid64_ds) == 88);
static_assert(offsetof(struct semid64_ds, sem_otime) == 48);
static_assert(offsetof(struct semid64_ds, sem_ctime) == 56);
static_assert(offsetof(struct semid64_ds, sem_nsems) == 64);
#elif defined(__x86_64__)
static_assert(sizeof(struct semid64_ds) == 104);
static_assert(offsetof(struct semid64_ds, sem_otime) == 48);
static_assert(offsetof(struct semid64_ds, __unused1) == 56);
static_assert(offsetof(struct semid64_ds, sem_ctime) == 64);
static_assert(offsetof(struct semid64_ds, __unused2) == 72);
static_assert(offsetof(struct semid64_ds, sem_nsems) == 80);
#endif

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

std::int64_t RunRawSemctl(std::int32_t SemaphoreID, std::int32_t SemaphoreNumber, std::int32_t Command,
                          std::uint64_t Argument) noexcept {
  // x86-64 has IPC_64 == 0; semctl's syscall entry supplies IPC_64 as the
  // version argument. The command is matched exactly, so leave it unchanged.
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_semctl, SemaphoreID, SemaphoreNumber, Command, static_cast<long>(Argument));
  if (Result == -1) {
    const int Error = errno;
    return -(Error != 0 ? Error : EIO);
  }
  return static_cast<std::int64_t>(Result);
}

void ConvertGuestPermissions(const X86_64Ipc64Permission& Guest, struct ipc64_perm* Host) noexcept {
  Host->uid = Guest.UID;
  Host->gid = Guest.GID;
  Host->mode = Guest.Mode;
}

X86_64Semid64DS ConvertHostSemid(const struct semid64_ds& Host) noexcept {
  X86_64Semid64DS Guest {};
  Guest.Permission.Key = static_cast<std::uint32_t>(Host.sem_perm.key);
  Guest.Permission.UID = Host.sem_perm.uid;
  Guest.Permission.GID = Host.sem_perm.gid;
  Guest.Permission.CreatorUID = Host.sem_perm.cuid;
  Guest.Permission.CreatorGID = Host.sem_perm.cgid;
  Guest.Permission.Mode = static_cast<std::uint16_t>(Host.sem_perm.mode);
  Guest.Permission.Sequence = Host.sem_perm.seq;
  Guest.OperationTime = Host.sem_otime;
  Guest.ChangeTime = Host.sem_ctime;
  Guest.SemaphoreCount = Host.sem_nsems;
  return Guest;
}

const void* GuestPointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address));
}

bool GuestRangeFits(std::uint64_t Address, std::size_t Size) noexcept {
  return Address != 0 && Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address;
}

std::uint64_t RunSemaphoreArrayOperation(std::int32_t SemaphoreID, std::int32_t SemaphoreNumber, std::int32_t HostCommand,
                                         std::int32_t NormalizedCommand, std::uint64_t GuestArgument);

std::uint64_t GuestSemctl(FEXCore::Core::CpuStateFrame* Frame, std::int32_t SemaphoreID, std::int32_t SemaphoreNumber,
                          std::int32_t Command, std::uint64_t Argument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // ksys_semctl rejects negative ids before examining the command or arg.
  if (SemaphoreID < 0) {
    return ErrorResult(EINVAL);
  }

  switch (Command) {
  case IPC_STAT:
  case SEM_STAT:
  case SEM_STAT_ANY: {
    struct semid64_ds HostInformation {};
    const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, Command,
                                              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&HostInformation)));
    if (Result < 0) {
      return static_cast<std::uint64_t>(Result);
    }
    const X86_64Semid64DS GuestInformation = ConvertHostSemid(HostInformation);
    if (!GuestRangeFits(Argument, sizeof(GuestInformation)) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Argument)), &GuestInformation,
                          sizeof(GuestInformation)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case IPC_INFO:
  case SEM_INFO: {
    struct seminfo Information {};
    const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, Command,
                                              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&Information)));
    if (Result < 0) {
      return static_cast<std::uint64_t>(Result);
    }
    if (!GuestRangeFits(Argument, sizeof(Information)) ||
        Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(Argument)), &Information, sizeof(Information)) != 0) {
      return ErrorResult(EFAULT);
    }
    return static_cast<std::uint64_t>(Result);
  }
  case IPC_SET: {
    X86_64Semid64DS GuestInformation {};
    if (!GuestRangeFits(Argument, sizeof(GuestInformation)) ||
        Wasm64CopyFromUser(&GuestInformation, GuestPointer(Argument), sizeof(GuestInformation)) != 0) {
      return ErrorResult(EFAULT);
    }
    struct semid64_ds HostInformation {};
    ConvertGuestPermissions(GuestInformation.Permission, &HostInformation.sem_perm);
    const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, Command,
                                              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&HostInformation)));
    return static_cast<std::uint64_t>(Result);
  }
  case SETVAL: {
    const std::int32_t Value = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Argument));
    const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, Command, static_cast<std::uint64_t>(static_cast<std::int64_t>(Value)));
    return static_cast<std::uint64_t>(Result);
  }
  case IPC_RMID:
  case GETVAL:
  case GETPID:
  case GETNCNT:
  case GETZCNT: {
    const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, Command, 0);
    return static_cast<std::uint64_t>(Result);
  }
  case GETALL:
  case SETALL:
    return RunSemaphoreArrayOperation(SemaphoreID, SemaphoreNumber, Command, Command, Argument);
  default: {
    // Unknown commands are sent with a null arg; the kernel returns EINVAL
    // without dereferencing arg.
    const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, Command, 0);
    return static_cast<std::uint64_t>(Result);
  }
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSemctl64(FEXCore::Core::CpuStateFrame* Frame,
                                                                        std::int32_t SemaphoreID, std::int32_t SemaphoreNumber,
                                                                        std::int32_t Command, std::uint64_t Argument) {
  return GuestSemctl(Frame, SemaphoreID, SemaphoreNumber, Command, Argument);
}

namespace {
constexpr std::int32_t GuestIPC64 = 0x100;

struct X86CompatIpcPermission {
  std::uint32_t Key;
  std::uint16_t UID;
  std::uint16_t GID;
  std::uint16_t CreatorUID;
  std::uint16_t CreatorGID;
  std::uint16_t Mode;
  std::uint16_t Sequence;
};

struct X86CompatIpc64Permission {
  std::uint32_t Key;
  std::uint32_t UID;
  std::uint32_t GID;
  std::uint32_t CreatorUID;
  std::uint32_t CreatorGID;
  std::uint16_t Mode;
  std::uint16_t Pad1;
  std::uint16_t Sequence;
  std::uint16_t Pad2;
  std::uint32_t Unused[2];
};

struct X86CompatSemidDS {
  X86CompatIpcPermission Permission;
  std::int32_t OperationTime;
  std::int32_t ChangeTime;
  std::uint32_t Unused[4];
  std::uint16_t SemaphoreCount;
  std::uint16_t Pad;
};

struct X86CompatSemid64DS {
  X86CompatIpc64Permission Permission;
  std::uint32_t OperationTime;
  std::uint32_t OperationTimeHigh;
  std::uint32_t ChangeTime;
  std::uint32_t ChangeTimeHigh;
  std::uint32_t SemaphoreCount;
  std::uint32_t Unused[2];
};

struct X86CompatSeminfo {
  std::int32_t SemMap;
  std::int32_t Semmni;
  std::int32_t Semmns;
  std::int32_t Semmnu;
  std::int32_t Semmsl;
  std::int32_t Semopm;
  std::int32_t Semume;
  std::int32_t Semusz;
  std::int32_t Semvmx;
  std::int32_t Semaem;
};

void* GuestWritablePointer(std::uint64_t Address) noexcept {
  return reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address));
}

static_assert(sizeof(X86CompatIpcPermission) == 16);
static_assert(offsetof(X86CompatIpcPermission, UID) == 4);
static_assert(offsetof(X86CompatIpcPermission, Mode) == 12);
static_assert(sizeof(X86CompatIpc64Permission) == 36);
static_assert(offsetof(X86CompatIpc64Permission, UID) == 4);
static_assert(offsetof(X86CompatIpc64Permission, Mode) == 20);
static_assert(offsetof(X86CompatIpc64Permission, Unused) == 28);
static_assert(sizeof(X86CompatSemidDS) == 44);
static_assert(offsetof(X86CompatSemidDS, OperationTime) == 16);
static_assert(offsetof(X86CompatSemidDS, SemaphoreCount) == 40);
static_assert(sizeof(X86CompatSemid64DS) == 64);
static_assert(offsetof(X86CompatSemid64DS, OperationTime) == 36);
static_assert(offsetof(X86CompatSemid64DS, SemaphoreCount) == 52);
static_assert(sizeof(X86CompatSeminfo) == sizeof(struct seminfo));

X86CompatIpcPermission ToCompatPermission(const struct ipc64_perm& Permission) noexcept {
  X86CompatIpcPermission Guest {};
  Guest.Key = static_cast<std::uint32_t>(Permission.key);
  Guest.UID = static_cast<std::uint16_t>(Permission.uid);
  Guest.GID = static_cast<std::uint16_t>(Permission.gid);
  Guest.CreatorUID = static_cast<std::uint16_t>(Permission.cuid);
  Guest.CreatorGID = static_cast<std::uint16_t>(Permission.cgid);
  Guest.Mode = static_cast<std::uint16_t>(Permission.mode);
  Guest.Sequence = static_cast<std::uint16_t>(Permission.seq);
  return Guest;
}

X86CompatIpc64Permission ToCompat64Permission(const struct ipc64_perm& Permission) noexcept {
  X86CompatIpc64Permission Guest {};
  Guest.Key = static_cast<std::uint32_t>(Permission.key);
  Guest.UID = Permission.uid;
  Guest.GID = Permission.gid;
  Guest.CreatorUID = Permission.cuid;
  Guest.CreatorGID = Permission.cgid;
  Guest.Mode = static_cast<std::uint16_t>(Permission.mode);
  Guest.Sequence = static_cast<std::uint16_t>(Permission.seq);
  return Guest;
}

X86CompatSemidDS ToCompatSemidDS(const struct semid64_ds& Host) noexcept {
  X86CompatSemidDS Guest {};
  Guest.Permission = ToCompatPermission(Host.sem_perm);
  Guest.OperationTime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Host.sem_otime));
  Guest.ChangeTime = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(Host.sem_ctime));
  Guest.SemaphoreCount = static_cast<std::uint16_t>(Host.sem_nsems);
  return Guest;
}

X86CompatSemid64DS ToCompatSemid64DS(const struct semid64_ds& Host) noexcept {
  X86CompatSemid64DS Guest {};
  Guest.Permission = ToCompat64Permission(Host.sem_perm);
  const std::uint64_t OperationTime = static_cast<std::uint64_t>(Host.sem_otime);
  const std::uint64_t ChangeTime = static_cast<std::uint64_t>(Host.sem_ctime);
  Guest.OperationTime = static_cast<std::uint32_t>(OperationTime);
  Guest.OperationTimeHigh = static_cast<std::uint32_t>(OperationTime >> 32);
  Guest.ChangeTime = static_cast<std::uint32_t>(ChangeTime);
  Guest.ChangeTimeHigh = static_cast<std::uint32_t>(ChangeTime >> 32);
  Guest.SemaphoreCount = static_cast<std::uint32_t>(Host.sem_nsems);
  return Guest;
}

void FromCompatPermission(const X86CompatIpcPermission& Guest, struct ipc64_perm* Host) noexcept {
  Host->uid = Guest.UID;
  Host->gid = Guest.GID;
  Host->mode = Guest.Mode;
}

void FromCompat64Permission(const X86CompatIpc64Permission& Guest, struct ipc64_perm* Host) noexcept {
  Host->uid = Guest.UID;
  Host->gid = Guest.GID;
  Host->mode = Guest.Mode;
}

std::uint64_t CopyoutSeminfo(std::uint64_t GuestAddress, const struct seminfo& Host) {
  X86CompatSeminfo Guest {};
  Guest.SemMap = Host.semmap;
  Guest.Semmni = Host.semmni;
  Guest.Semmns = Host.semmns;
  Guest.Semmnu = Host.semmnu;
  Guest.Semmsl = Host.semmsl;
  Guest.Semopm = Host.semopm;
  Guest.Semume = Host.semume;
  Guest.Semusz = Host.semusz;
  Guest.Semvmx = Host.semvmx;
  Guest.Semaem = Host.semaem;
  if (!GuestRangeFits(GuestAddress, sizeof(Guest)) ||
      Wasm64CopyToUser(GuestWritablePointer(GuestAddress), &Guest, sizeof(Guest)) != 0) {
    return ErrorResult(EFAULT);
  }
  return 0;
}

std::uint64_t QuerySemaphoreCount(std::int32_t SemaphoreID, std::int32_t SemaphoreNumber, std::uint64_t* Count) {
  struct semid64_ds Information {};
  std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, IPC_STAT,
                                     static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&Information)));
  if (Result >= 0) {
    *Count = Information.sem_nsems;
    return 0;
  }
  const std::int64_t StatError = Result;
  if (StatError != -EACCES && StatError != -EPERM) {
    return static_cast<std::uint64_t>(StatError);
  }

  // IPC_STAT requires read permission, while SETALL only requires write
  // permission. SEM_STAT_ANY exposes the count by slot without that permission
  // check, so enumerate the current table instead of guessing the ID layout.
  struct seminfo Limits {};
  const std::int64_t MaximumIndex = RunRawSemctl(SemaphoreID, SemaphoreNumber, IPC_INFO,
                                                  static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&Limits)));
  if (MaximumIndex < 0) {
    return ErrorResult(EOPNOTSUPP);
  }
  if (MaximumIndex > std::numeric_limits<std::int32_t>::max()) {
    return ErrorResult(EOVERFLOW);
  }

  bool MetadataDenied {};
  std::int64_t OtherMetadataError {};
  for (std::int64_t Index = 0; Index <= MaximumIndex; ++Index) {
    struct semid64_ds Candidate {};
    Result = RunRawSemctl(static_cast<std::int32_t>(Index), SemaphoreNumber, SEM_STAT_ANY,
                          static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&Candidate)));
    if (Result == SemaphoreID) {
      *Count = Candidate.sem_nsems;
      return 0;
    }
    if (Result < 0) {
      const auto Error = static_cast<int>(-Result);
      if (Error == EINVAL || Error == EIDRM) {
        continue;
      }
      if (Error == EACCES || Error == EPERM) {
        MetadataDenied = true;
      } else if (OtherMetadataError == 0) {
        OtherMetadataError = Result;
      }
    }
  }

  if (MetadataDenied) {
    return ErrorResult(EOPNOTSUPP);
  }
  if (OtherMetadataError < 0) {
    return static_cast<std::uint64_t>(OtherMetadataError);
  }
  return static_cast<std::uint64_t>(StatError);
}

std::uint64_t RunSemaphoreArrayOperation(std::int32_t SemaphoreID, std::int32_t SemaphoreNumber, std::int32_t HostCommand,
                                         std::int32_t NormalizedCommand, std::uint64_t GuestArgument) {
  // Probe the real command with a bad host pointer first. This preserves the
  // kernel's permission/security ordering before we inspect the guest array.
  const std::int64_t Probe = RunRawSemctl(SemaphoreID, SemaphoreNumber, HostCommand, std::numeric_limits<std::uintptr_t>::max());
  if (Probe != -EFAULT) {
    return static_cast<std::uint64_t>(Probe);
  }

  // sem_nsems is immutable for a set. Both metadata lookup and operation use
  // the same full id, including its sequence, so ordinary slot reuse with a
  // different sequence is rejected rather than changing the target set.
  std::uint64_t SemaphoreCount {};
  const std::uint64_t CountResult = QuerySemaphoreCount(SemaphoreID, SemaphoreNumber, &SemaphoreCount);
  if (CountResult != 0) {
    return CountResult;
  }
  if (SemaphoreCount > std::numeric_limits<std::size_t>::max() / sizeof(std::uint16_t)) {
    return ErrorResult(EOVERFLOW);
  }
  const std::size_t ArrayBytes = static_cast<std::size_t>(SemaphoreCount) * sizeof(std::uint16_t);
  const std::size_t ArrayEntries = static_cast<std::size_t>(SemaphoreCount);
  // Match the pinned kernel's SEMMSL_FAST staging size so ordinary small sets
  // do not introduce an allocation failure before user copyin.
  constexpr std::size_t FastSemaphoreCount = 256;
  std::array<std::uint16_t, FastSemaphoreCount> FastArray {};
  std::unique_ptr<std::uint16_t[]> AllocatedArray;
  std::uint16_t* HostArray = FastArray.data();
  if (ArrayEntries > FastArray.size()) {
    AllocatedArray.reset(new (std::nothrow) std::uint16_t[ArrayEntries] {});
    if (!AllocatedArray) {
      return ErrorResult(ENOMEM);
    }
    HostArray = AllocatedArray.get();
  }
  if (NormalizedCommand == SETALL && ArrayBytes != 0 &&
      (!GuestRangeFits(GuestArgument, ArrayBytes) ||
       Wasm64CopyFromUser(HostArray, GuestPointer(GuestArgument), ArrayBytes) != 0)) {
    return ErrorResult(EFAULT);
  }

  const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, HostCommand,
                                            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HostArray)));
  if (Result < 0) {
    return static_cast<std::uint64_t>(Result);
  }
  if (NormalizedCommand == GETALL && ArrayBytes != 0 &&
      (!GuestRangeFits(GuestArgument, ArrayBytes) ||
       Wasm64CopyToUser(GuestWritablePointer(GuestArgument), HostArray, ArrayBytes) != 0)) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}

std::uint64_t RunSemctl32(std::int32_t SemaphoreID, std::int32_t SemaphoreNumber,
                          std::int32_t Command, std::uint32_t Argument, bool Ipc64, bool DirectCommand) {
  if (SemaphoreID < 0) {
    return ErrorResult(EINVAL);
  }

  const std::int32_t NormalizedCommand = Command & ~GuestIPC64;
  std::int32_t HostCommand = DirectCommand ? Command : NormalizedCommand;
  const bool DirectCommandHasIPC64 = DirectCommand && (Command & GuestIPC64) != 0;
  bool ReturnFullSemaphoreID {};
  bool DirectCommandInnerSwitchMiss {};
  if (DirectCommandHasIPC64) {
    // The compat direct-semctl dispatcher strips IPC_64 only for its outer
    // switch. Its inner helpers still receive the original command. Mirror
    // the cases whose inner behavior depends on that bit instead of passing a
    // compat command to the Wasm kernel's native semctl entry.
    switch (NormalizedCommand) {
    case IPC_STAT:
    case SEM_STAT:
    case SEM_STAT_ANY:
      HostCommand = IPC_STAT;
      ReturnFullSemaphoreID = true;
      break;
    case IPC_INFO:
    case SEM_INFO:
      HostCommand = IPC_INFO;
      break;
    case SETVAL:
      HostCommand = SETVAL;
      break;
    case GETALL:
    case GETVAL:
    case GETPID:
    case GETNCNT:
    case GETZCNT:
    case SETALL:
      // These reach semctl_main with the flagged command. Its read-permission,
      // security and semnum checks run before the exact command switch returns
      // EINVAL. Probe that read path without touching a guest array.
      DirectCommandInnerSwitchMiss = true;
      break;
    default:
      // IPC_SET/RMID with IPC_64 reach semctl_down with the unstripped
      // command and fail its exact switch. Preserve those uncommon direct
      // command quirks below.
      break;
    }
  }
  if (DirectCommandInnerSwitchMiss) {
    const std::int64_t Probe = RunRawSemctl(SemaphoreID, SemaphoreNumber, GETVAL, 0);
    return Probe < 0 ? static_cast<std::uint64_t>(Probe) : ErrorResult(EINVAL);
  }
  const std::uint64_t GuestArgument = Argument;
  switch (NormalizedCommand) {
  case IPC_SET: {
    struct semid64_ds HostInformation {};
    if (Ipc64) {
      X86CompatIpc64Permission GuestPermission {};
      if (!GuestRangeFits(GuestArgument, sizeof(GuestPermission)) ||
          Wasm64CopyFromUser(&GuestPermission, GuestPointer(GuestArgument), sizeof(GuestPermission)) != 0) {
        return ErrorResult(EFAULT);
      }
      FromCompat64Permission(GuestPermission, &HostInformation.sem_perm);
    } else {
      X86CompatIpcPermission GuestPermission {};
      if (!GuestRangeFits(GuestArgument, sizeof(GuestPermission)) ||
          Wasm64CopyFromUser(&GuestPermission, GuestPointer(GuestArgument), sizeof(GuestPermission)) != 0) {
        return ErrorResult(EFAULT);
      }
      FromCompatPermission(GuestPermission, &HostInformation.sem_perm);
    }
    return static_cast<std::uint64_t>(RunRawSemctl(SemaphoreID, SemaphoreNumber, HostCommand,
                                                    static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&HostInformation))));
  }
  case IPC_STAT:
  case SEM_STAT:
  case SEM_STAT_ANY: {
    struct semid64_ds HostInformation {};
    const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, HostCommand,
                                              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&HostInformation)));
    if (Result < 0) {
      return static_cast<std::uint64_t>(Result);
    }
    if (Ipc64) {
      const X86CompatSemid64DS GuestInformation = ToCompatSemid64DS(HostInformation);
      if (!GuestRangeFits(GuestArgument, sizeof(GuestInformation)) ||
          Wasm64CopyToUser(GuestWritablePointer(GuestArgument), &GuestInformation, sizeof(GuestInformation)) != 0) {
        return ErrorResult(EFAULT);
      }
    } else {
      const X86CompatSemidDS GuestInformation = ToCompatSemidDS(HostInformation);
      if (!GuestRangeFits(GuestArgument, sizeof(GuestInformation)) ||
          Wasm64CopyToUser(GuestWritablePointer(GuestArgument), &GuestInformation, sizeof(GuestInformation)) != 0) {
        return ErrorResult(EFAULT);
      }
    }
    return static_cast<std::uint64_t>(ReturnFullSemaphoreID ? SemaphoreID : Result);
  }
  case IPC_INFO:
  case SEM_INFO: {
    struct seminfo HostInformation {};
    const std::int64_t Result = RunRawSemctl(SemaphoreID, SemaphoreNumber, HostCommand,
                                              static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&HostInformation)));
    if (Result < 0) {
      return static_cast<std::uint64_t>(Result);
    }
    const std::uint64_t CopyResult = CopyoutSeminfo(GuestArgument, HostInformation);
    return CopyResult == 0 ? static_cast<std::uint64_t>(Result) : CopyResult;
  }
  case GETALL:
  case SETALL:
    return RunSemaphoreArrayOperation(SemaphoreID, SemaphoreNumber, HostCommand, NormalizedCommand, GuestArgument);
  case SETVAL: {
    const std::int32_t Value = std::bit_cast<std::int32_t>(Argument);
    return static_cast<std::uint64_t>(RunRawSemctl(SemaphoreID, SemaphoreNumber, HostCommand,
                                                    static_cast<std::uint64_t>(static_cast<std::int64_t>(Value))));
  }
  case IPC_RMID:
  case GETVAL:
  case GETPID:
  case GETNCNT:
  case GETZCNT:
    return static_cast<std::uint64_t>(RunRawSemctl(SemaphoreID, SemaphoreNumber, HostCommand, 0));
  default:
    return static_cast<std::uint64_t>(RunRawSemctl(SemaphoreID, SemaphoreNumber, HostCommand, Argument));
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSemctlLegacy32(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t SemaphoreID,
                                                                              std::int32_t SemaphoreNumber,
                                                                              std::int32_t Command,
                                                                              std::uint32_t ArgumentCell) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  if (ArgumentCell == 0) {
    return ErrorResult(EINVAL);
  }
  std::uint32_t Argument {};
  if (sizeof(Argument) > std::numeric_limits<std::uint32_t>::max() - ArgumentCell ||
      Wasm64CopyFromUser(&Argument, GuestPointer(ArgumentCell), sizeof(Argument)) != 0) {
    return ErrorResult(EFAULT);
  }
  const bool Ipc64 = (Command & GuestIPC64) != 0;
  return RunSemctl32(SemaphoreID, SemaphoreNumber, Command, Argument, Ipc64, false);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSemctlDirect32(FEXCore::Core::CpuStateFrame* Frame,
                                                                              std::int32_t SemaphoreID,
                                                                              std::int32_t SemaphoreNumber,
                                                                              std::int32_t Command,
                                                                              std::uint32_t Argument) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};
  return RunSemctl32(SemaphoreID, SemaphoreNumber, Command, Argument, true, true);
}
