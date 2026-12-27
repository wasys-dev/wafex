// SPDX-License-Identifier: MIT
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "Tools/LinuxEmulation/GuestAIO.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/TemporarySignalMask.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include "Tools/LinuxEmulation/SyscallSoundnessValidation.h"
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <linux/aio_abi.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {
constexpr std::uint32_t GuestIovMax = IOV_MAX;
constexpr std::size_t DirectIOAlignment = 4096;
constexpr std::uint64_t GuestMaxRWCount = static_cast<std::uint64_t>(INT_MAX) & ~(DirectIOAlignment - 1);
constexpr std::uint32_t MaxOpaqueGuestCtx = 0x7FFFFFFFU;
constexpr std::uint64_t KernelSignalSetSize = sizeof(std::uint64_t);

struct GuestAioIocb {
  std::uint64_t Data;
  std::uint32_t Key;
  std::uint32_t RWFlags;
  std::uint16_t LioOpcode;
  std::int16_t ReqpPrio;
  std::uint32_t Fildes;
  std::uint64_t Buf;
  std::uint64_t NBytes;
  std::int64_t Offset;
  std::uint64_t Reserved2;
  std::uint32_t Flags;
  std::uint32_t ResFD;
};
static_assert(sizeof(GuestAioIocb) == 64);
static_assert(offsetof(GuestAioIocb, Key) == 8);

struct GuestAioEvent {
  std::uint64_t Data;
  std::uint64_t Obj;
  std::int64_t Res;
  std::int64_t Res2;
};
static_assert(sizeof(GuestAioEvent) == 32);

struct GuestIOVec32 {
  std::uint32_t Base;
  std::uint32_t Length;
};
static_assert(sizeof(GuestIOVec32) == 8);

struct GuestIOVec64 {
  std::uint64_t Base;
  std::uint64_t Length;
};
static_assert(sizeof(GuestIOVec64) == 16);

struct GuestTimespec32 {
  std::int32_t Seconds;
  std::int32_t Nanoseconds;
};
static_assert(sizeof(GuestTimespec32) == 8);

struct GuestTimespec64 {
  std::int64_t Seconds;
  std::int64_t Nanoseconds;
};
static_assert(sizeof(GuestTimespec64) == 16);

struct GuestAioSigset32 {
  std::uint32_t Sigmask;
  std::uint32_t SigsetSize;
};
static_assert(sizeof(GuestAioSigset32) == 8);

struct GuestAioSigset64 {
  std::uint64_t Sigmask;
  std::uint64_t SigsetSize;
};
static_assert(sizeof(GuestAioSigset64) == 16);

struct HostAioSigset {
  const void* Sigmask;
  std::uint64_t SigsetSize;
};

struct GuestSegment {
  std::uint64_t Address;
  std::size_t Length;
};

struct FreeAllocation {
  void operator()(void* Ptr) const noexcept {
    std::free(Ptr);
  }
};

struct PendingRequest {
  GuestAioIocb HostIocb {};
  std::uint64_t GuestIocbAddr {};
  std::uint64_t GuestData {};
  std::uint16_t Opcode {};
  std::unique_ptr<std::byte, FreeAllocation> BounceBuffer {nullptr};
  std::size_t TotalBytes {};
  std::vector<iovec> HostIOVs;
  std::vector<GuestSegment> GuestSegments;
};

struct ContextEntry {
  std::uint64_t HostCtx {};
  std::uint32_t NrEvents {};
  pid_t OwnerPID {};
  bool Destroying {false};
  std::mutex ReqMutex;
  std::unordered_map<std::uint64_t, std::shared_ptr<PendingRequest>> ActiveRequests;
};

struct AIOTableState {
  std::mutex TableMutex;
  std::uint32_t NextID {1};
  std::unordered_map<std::uint64_t, std::shared_ptr<ContextEntry>> Contexts;
};

std::atomic<AIOTableState*>& GetAIOTableStorage() noexcept {
  static std::atomic<AIOTableState*> StatePtr {nullptr};
  return StatePtr;
}

AIOTableState& GetAIOTable() noexcept {
  auto& Storage = GetAIOTableStorage();
  AIOTableState* State = Storage.load(std::memory_order_acquire);
  if (State == nullptr) {
    auto* Fresh = new AIOTableState();
    if (Storage.compare_exchange_strong(State, Fresh, std::memory_order_acq_rel)) {
      State = Fresh;
    } else {
      delete Fresh;
    }
  }
  return *State;
}

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

int SyscallErrno() noexcept {
  return errno != 0 ? errno : EIO;
}

bool ValidateGuestRange(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Address, std::size_t Size,
                        std::uint32_t Protection) noexcept {
  if (Size == 0) {
    return true;
  }
  return Address <= UINTPTR_MAX && Size <= UINTPTR_MAX - Address &&
         WafexValidateGuestRange(Frame, Address, Size, Protection) == 0;
}

bool CopyFromGuest(void* HostDestination, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress > UINTPTR_MAX || Size > UINTPTR_MAX - GuestAddress) {
    return false;
  }
  return Wasm64CopyFromUser(HostDestination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(std::uint64_t GuestAddress, const void* HostSource, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress > UINTPTR_MAX || Size > UINTPTR_MAX - GuestAddress) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), HostSource, Size) == 0;
}

bool IsDirectIOFile(int FD) noexcept {
  if (FD < 0) {
    return false;
  }
  const int SavedErrno = errno;
  bool Direct = false;
  int Flags {};
  do {
    errno = 0;
    Flags = ::fcntl(FD, F_GETFL);
  } while (Flags < 0 && errno == EINTR);
  if (Flags >= 0 && (Flags & O_DIRECT) != 0) {
    struct stat Status {};
    int Result {};
    do {
      errno = 0;
      Result = ::fstat(FD, &Status);
    } while (Result < 0 && errno == EINTR);
    Direct = Result == 0 && (S_ISREG(Status.st_mode) || S_ISBLK(Status.st_mode));
  }
  errno = SavedErrno;
  return Direct;
}

std::unique_ptr<std::byte, FreeAllocation> AllocateBounceBuffer(std::size_t Size, bool DirectIO) noexcept {
  if (Size == 0) {
    return nullptr;
  }
  if (DirectIO) {
    if (Size > std::numeric_limits<std::size_t>::max() - (DirectIOAlignment - 1)) {
      return nullptr;
    }
    const std::size_t AlignedSize = (Size + (DirectIOAlignment - 1)) & ~(DirectIOAlignment - 1);
    return std::unique_ptr<std::byte, FreeAllocation>(static_cast<std::byte*>(std::aligned_alloc(DirectIOAlignment, AlignedSize)));
  }
  return std::unique_ptr<std::byte, FreeAllocation>(static_cast<std::byte*>(std::malloc(Size)));
}

std::shared_ptr<ContextEntry> LookupContext(std::uint64_t GuestCtx) {
  if (GuestCtx == 0 || GuestCtx > MaxOpaqueGuestCtx) {
    return nullptr;
  }
  const pid_t CurrentPID = ::getpid();
  auto& Table = GetAIOTable();
  std::lock_guard<std::mutex> Lock(Table.TableMutex);
  const auto It = Table.Contexts.find(GuestCtx);
  if (It == Table.Contexts.end() || It->second->Destroying || It->second->OwnerPID != CurrentPID) {
    return nullptr;
  }
  return It->second;
}

int PrepareRequest(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestIocbAddr, bool Is32Bit,
                   std::unique_ptr<PendingRequest>& OutReq) {
  GuestAioIocb Guest {};
  if (!CopyFromGuest(&Guest, GuestIocbAddr, sizeof(Guest))) {
    return EFAULT;
  }
  if (Guest.Reserved2 != 0) {
    return EINVAL;
  }
  if (std::bit_cast<std::int64_t>(Guest.NBytes) < 0) {
    return EINVAL;
  }
  if (Is32Bit && (Guest.Buf > UINT32_MAX || Guest.NBytes > UINT32_MAX)) {
    return EINVAL;
  }

  auto Req = std::make_unique<PendingRequest>();
  Req->GuestIocbAddr = GuestIocbAddr;
  Req->GuestData = Guest.Data;
  Req->Opcode = Guest.LioOpcode;
  Req->HostIocb = Guest;

  const int FD = static_cast<int>(std::bit_cast<std::int32_t>(Guest.Fildes));
  switch (Guest.LioOpcode) {
  case IOCB_CMD_PREAD:
  case IOCB_CMD_PWRITE: {
    const bool IsRead = Guest.LioOpcode == IOCB_CMD_PREAD;
    if (Guest.NBytes > GuestMaxRWCount) {
      return EINVAL;
    }
    const std::size_t Length = static_cast<std::size_t>(Guest.NBytes);
    const std::uint32_t Prot = IsRead ? FEXCore::CPU::WasmGuestAddressSpace::Write : FEXCore::CPU::WasmGuestAddressSpace::Read;
    if (!ValidateGuestRange(Frame, Guest.Buf, Length, Prot)) {
      return EFAULT;
    }
    if (Length != 0) {
      const bool DirectIO = IsDirectIOFile(FD);
      Req->BounceBuffer = AllocateBounceBuffer(Length, DirectIO);
      if (!Req->BounceBuffer) {
        return ENOMEM;
      }
      if (!IsRead && !CopyFromGuest(Req->BounceBuffer.get(), Guest.Buf, Length)) {
        return EFAULT;
      }
      Req->TotalBytes = Length;
      Req->GuestSegments.push_back({Guest.Buf, Length});
      Req->HostIocb.Buf = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Req->BounceBuffer.get()));
    } else {
      Req->HostIocb.Buf = 0;
    }
    break;
  }
  case IOCB_CMD_PREADV:
  case IOCB_CMD_PWRITEV: {
    const bool IsRead = Guest.LioOpcode == IOCB_CMD_PREADV;
    if (Guest.NBytes > GuestIovMax) {
      return EINVAL;
    }
    const std::uint32_t Count = static_cast<std::uint32_t>(Guest.NBytes);
    const std::uint32_t Prot = IsRead ? FEXCore::CPU::WasmGuestAddressSpace::Write : FEXCore::CPU::WasmGuestAddressSpace::Read;

    std::size_t TotalBytes = 0;
    if (Count != 0) {
      Req->GuestSegments.reserve(Count);
      if (Is32Bit) {
        std::vector<GuestIOVec32> Vec32(Count);
        if (!CopyFromGuest(Vec32.data(), Guest.Buf, static_cast<std::size_t>(Count) * sizeof(GuestIOVec32))) {
          return EFAULT;
        }
        for (std::uint32_t i = 0; i < Count; ++i) {
          if (std::bit_cast<std::int32_t>(Vec32[i].Length) < 0) {
            return EINVAL;
          }
          if (!ValidateGuestRange(Frame, Vec32[i].Base, Vec32[i].Length, Prot)) {
            return EFAULT;
          }
          const std::size_t Rem = static_cast<std::size_t>(GuestMaxRWCount) - TotalBytes;
          const std::size_t SegLen = std::min<std::size_t>(Vec32[i].Length, Rem);
          Req->GuestSegments.push_back({Vec32[i].Base, SegLen});
          TotalBytes += SegLen;
        }
      } else {
        std::vector<GuestIOVec64> Vec64(Count);
        if (!CopyFromGuest(Vec64.data(), Guest.Buf, static_cast<std::size_t>(Count) * sizeof(GuestIOVec64))) {
          return EFAULT;
        }
        for (std::uint32_t i = 0; i < Count; ++i) {
          if (std::bit_cast<std::int64_t>(Vec64[i].Length) < 0) {
            return EINVAL;
          }
          const std::size_t Rem = static_cast<std::size_t>(GuestMaxRWCount) - TotalBytes;
          const std::size_t SegLen = static_cast<std::size_t>(std::min<std::uint64_t>(Vec64[i].Length, Rem));
          if (!ValidateGuestRange(Frame, Vec64[i].Base, SegLen, Prot)) {
            return EFAULT;
          }
          Req->GuestSegments.push_back({Vec64[i].Base, SegLen});
          TotalBytes += SegLen;
        }
      }

      if (TotalBytes != 0) {
        const bool DirectIO = IsDirectIOFile(FD);
        Req->BounceBuffer = AllocateBounceBuffer(TotalBytes, DirectIO);
        if (!Req->BounceBuffer) {
          return ENOMEM;
        }
      }
      Req->TotalBytes = TotalBytes;
      Req->HostIOVs.resize(Count);
      std::size_t Offset = 0;
      for (std::uint32_t i = 0; i < Count; ++i) {
        const auto& Seg = Req->GuestSegments[i];
        std::byte* Ptr = (Seg.Length != 0 && Req->BounceBuffer) ? (Req->BounceBuffer.get() + Offset) : nullptr;
        Req->HostIOVs[i].iov_base = Ptr;
        Req->HostIOVs[i].iov_len = Seg.Length;
        if (!IsRead && Seg.Length != 0 && !CopyFromGuest(Ptr, Seg.Address, Seg.Length)) {
          return EFAULT;
        }
        Offset += Seg.Length;
      }
      Req->HostIocb.Buf = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Req->HostIOVs.data()));
      Req->HostIocb.NBytes = Count;
    } else {
      Req->HostIocb.Buf = 0;
    }
    break;
  }
  case IOCB_CMD_FSYNC:
  case IOCB_CMD_FDSYNC:
  case IOCB_CMD_POLL:
    break;
  default:
    return EINVAL;
  }

  OutReq = std::move(Req);
  return 0;
}

void FinalizeCompletedEvent(ContextEntry& Ctx, GuestAioEvent& Event) {
  std::shared_ptr<PendingRequest> Req;
  {
    std::lock_guard<std::mutex> ReqLock(Ctx.ReqMutex);
    const auto It = Ctx.ActiveRequests.find(Event.Obj);
    if (It != Ctx.ActiveRequests.end()) {
      Req = It->second;
      Ctx.ActiveRequests.erase(It);
    }
  }
  if (!Req) {
    return;
  }

  Event.Obj = Req->GuestIocbAddr;
  Event.Data = Req->GuestData;

  if ((Req->Opcode == IOCB_CMD_PREAD || Req->Opcode == IOCB_CMD_PREADV) && Event.Res > 0 && Req->BounceBuffer) {
    std::size_t Remaining = std::min<std::size_t>(static_cast<std::size_t>(Event.Res), Req->TotalBytes);
    std::size_t Offset = 0;
    for (const auto& Seg : Req->GuestSegments) {
      if (Remaining == 0) {
        break;
      }
      const std::size_t Chunk = std::min(Remaining, Seg.Length);
      if (Chunk != 0 && !CopyToGuest(Seg.Address, Req->BounceBuffer.get() + Offset, Chunk)) {
        Event.Res = -EFAULT;
        break;
      }
      Offset += Chunk;
      Remaining -= Chunk;
    }
  }
}

std::uint64_t RunGetEvents(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::int64_t MinNr, std::int64_t Nr,
                           std::uint64_t GuestEvents, std::uint64_t GuestTimeout, std::uint64_t GuestUSig, bool Time64,
                           bool Is32Bit, bool WithSig) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  auto Ctx = LookupContext(GuestCtx);
  if (!Ctx) {
    return ErrorResult(EINVAL);
  }
  if (MinNr < 0 || MinNr > Nr) {
    return ErrorResult(EINVAL);
  }

  GuestTimespec64 HostTimeout {};
  const GuestTimespec64* TimeoutPtr = nullptr;
  if (GuestTimeout != 0) {
    if (Time64) {
      if (!CopyFromGuest(&HostTimeout, GuestTimeout, sizeof(HostTimeout))) {
        return ErrorResult(EFAULT);
      }
    } else {
      GuestTimespec32 Timeout32 {};
      if (!CopyFromGuest(&Timeout32, GuestTimeout, sizeof(Timeout32))) {
        return ErrorResult(EFAULT);
      }
      HostTimeout.Seconds = Timeout32.Seconds;
      HostTimeout.Nanoseconds = Timeout32.Nanoseconds;
    }
    TimeoutPtr = &HostTimeout;
  }

  std::uint64_t HostSigmask = 0;
  HostAioSigset HostSig {};
  const HostAioSigset* HostSigPtr = nullptr;
  if (WithSig && GuestUSig != 0) {
    std::uint64_t MaskPtr = 0;
    std::uint64_t MaskSize = 0;
    if (Is32Bit) {
      GuestAioSigset32 Sig32 {};
      if (!CopyFromGuest(&Sig32, GuestUSig, sizeof(Sig32))) {
        return ErrorResult(EFAULT);
      }
      MaskPtr = Sig32.Sigmask;
      MaskSize = Sig32.SigsetSize;
    } else {
      GuestAioSigset64 Sig64 {};
      if (!CopyFromGuest(&Sig64, GuestUSig, sizeof(Sig64))) {
        return ErrorResult(EFAULT);
      }
      MaskPtr = Sig64.Sigmask;
      MaskSize = Sig64.SigsetSize;
    }
    if (MaskPtr != 0) {
      if (MaskSize != KernelSignalSetSize) {
        return ErrorResult(EINVAL);
      }
      if (!CopyFromGuest(&HostSigmask, MaskPtr, sizeof(HostSigmask))) {
        return ErrorResult(EFAULT);
      }
      HostSig.Sigmask = &HostSigmask;
      HostSig.SigsetSize = KernelSignalSetSize;
    }
    HostSigPtr = &HostSig;
  }

  const std::size_t MaxReap = static_cast<std::size_t>(std::min<std::uint64_t>(
    static_cast<std::uint64_t>(Nr), std::max<std::uint64_t>(static_cast<std::uint64_t>(Ctx->NrEvents) * 2ULL, 64ULL)));
  if (MinNr > 0 &&
      (static_cast<std::uint64_t>(MinNr) > std::numeric_limits<std::size_t>::max() / sizeof(GuestAioEvent) ||
       !ValidateGuestRange(Frame, GuestEvents, static_cast<std::size_t>(MinNr) * sizeof(GuestAioEvent),
                           FEXCore::CPU::WasmGuestAddressSpace::Write))) {
    return ErrorResult(EFAULT);
  }
  std::vector<GuestAioEvent> HostEvents(MaxReap);

  Wafex::TemporarySyscallSignalMaskScope TemporarySignalMaskScope {
    Frame, WithSig && HostSig.Sigmask != nullptr, HostSigmask};
  if (WithSig && HostSig.Sigmask != nullptr) {
    HostSigmask = TemporarySignalMaskScope.HostMask();
  }

  errno = 0;
  long Result {};
  if (WithSig) {
    Result = Wafex::HostSyscall(
      SYS_io_pgetevents, static_cast<long>(Ctx->HostCtx), static_cast<long>(MinNr), static_cast<long>(MaxReap),
      static_cast<long>(MaxReap == 0 ? 0 : reinterpret_cast<std::uintptr_t>(HostEvents.data())),
      static_cast<long>(TimeoutPtr == nullptr ? 0 : reinterpret_cast<std::uintptr_t>(TimeoutPtr)),
      static_cast<long>(HostSigPtr == nullptr ? 0 : reinterpret_cast<std::uintptr_t>(HostSigPtr)));
  } else {
    Result = Wafex::HostSyscall(
      SYS_io_getevents, static_cast<long>(Ctx->HostCtx), static_cast<long>(MinNr), static_cast<long>(MaxReap),
      static_cast<long>(MaxReap == 0 ? 0 : reinterpret_cast<std::uintptr_t>(HostEvents.data())),
      static_cast<long>(TimeoutPtr == nullptr ? 0 : reinterpret_cast<std::uintptr_t>(TimeoutPtr)));
  }

  if (Result < 0) {
    return ErrorResult(SyscallErrno());
  }
  if (!FEX::HLE::IsValidHostResultCount(Result, MaxReap)) {
    return ErrorResult(EIO);
  }

  const std::size_t Count = static_cast<std::size_t>(Result);
  for (std::size_t i = 0; i < Count; ++i) {
    FinalizeCompletedEvent(*Ctx, HostEvents[i]);
  }
  if (Count != 0 && !CopyToGuest(GuestEvents, HostEvents.data(), Count * sizeof(GuestAioEvent))) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoSetup(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t NrEvents, std::uint64_t GuestCtxPtr, bool Is32Bit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  std::uint64_t ExistingCtx = 0;
  if (Is32Bit) {
    std::uint32_t Ctx32 = 0;
    if (!CopyFromGuest(&Ctx32, GuestCtxPtr, sizeof(Ctx32))) {
      return ErrorResult(EFAULT);
    }
    ExistingCtx = Ctx32;
  } else {
    if (!CopyFromGuest(&ExistingCtx, GuestCtxPtr, sizeof(ExistingCtx))) {
      return ErrorResult(EFAULT);
    }
  }
  if (ExistingCtx != 0 || NrEvents == 0) {
    return ErrorResult(EINVAL);
  }

  std::uint64_t HostCtx = 0;
  errno = 0;
  if (Wafex::HostSyscall(SYS_io_setup, static_cast<long>(NrEvents),
                           static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostCtx))) < 0) {
    return ErrorResult(SyscallErrno());
  }

  auto Entry = std::make_shared<ContextEntry>();
  Entry->HostCtx = HostCtx;
  Entry->NrEvents = NrEvents;
  Entry->OwnerPID = ::getpid();

  std::uint64_t GuestID = 0;
  {
    auto& Table = GetAIOTable();
    std::lock_guard<std::mutex> Lock(Table.TableMutex);
    for (std::uint32_t Attempts = 0; Attempts < MaxOpaqueGuestCtx; ++Attempts) {
      const std::uint32_t Candidate = Table.NextID;
      Table.NextID = (Table.NextID >= MaxOpaqueGuestCtx) ? 1 : (Table.NextID + 1);
      if (Table.Contexts.find(Candidate) == Table.Contexts.end()) {
        GuestID = Candidate;
        Table.Contexts.emplace(GuestID, Entry);
        break;
      }
    }
  }

  if (GuestID == 0) {
    (void)Wafex::HostSyscall(SYS_io_destroy, static_cast<long>(HostCtx));
    return ErrorResult(ENOMEM);
  }

  bool CopyOk = false;
  if (Is32Bit) {
    const std::uint32_t GuestID32 = static_cast<std::uint32_t>(GuestID);
    CopyOk = CopyToGuest(GuestCtxPtr, &GuestID32, sizeof(GuestID32));
  } else {
    CopyOk = CopyToGuest(GuestCtxPtr, &GuestID, sizeof(GuestID));
  }

  if (!CopyOk) {
    {
      auto& Table = GetAIOTable();
      std::lock_guard<std::mutex> Lock(Table.TableMutex);
      Table.Contexts.erase(GuestID);
    }
    (void)Wafex::HostSyscall(SYS_io_destroy, static_cast<long>(HostCtx));
    return ErrorResult(EFAULT);
  }

  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoDestroy(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (GuestCtx == 0 || GuestCtx > MaxOpaqueGuestCtx) {
    return ErrorResult(EINVAL);
  }

  std::shared_ptr<ContextEntry> Entry;
  const pid_t CurrentPID = ::getpid();
  {
    auto& Table = GetAIOTable();
    std::lock_guard<std::mutex> Lock(Table.TableMutex);
    const auto It = Table.Contexts.find(GuestCtx);
    if (It == Table.Contexts.end() || It->second->Destroying || It->second->OwnerPID != CurrentPID) {
      return ErrorResult(EINVAL);
    }
    Entry = It->second;
    Entry->Destroying = true;
    Table.Contexts.erase(It);
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_io_destroy, static_cast<long>(Entry->HostCtx));
  {
    std::lock_guard<std::mutex> ReqLock(Entry->ReqMutex);
    Entry->ActiveRequests.clear();
  }
  if (Result < 0) {
    return ErrorResult(SyscallErrno());
  }
  return 0;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoSubmit(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::int64_t Nr, std::uint64_t GuestIocbPP, bool Is32Bit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (Nr < 0) {
    return ErrorResult(EINVAL);
  }
  auto Ctx = LookupContext(GuestCtx);
  if (!Ctx) {
    return ErrorResult(EINVAL);
  }
  if (Nr == 0) {
    return 0;
  }

  const std::size_t Count = static_cast<std::size_t>(std::min<std::uint64_t>(
    static_cast<std::uint64_t>(Nr), std::max<std::uint64_t>(static_cast<std::uint64_t>(Ctx->NrEvents) * 2ULL, 64ULL)));
  std::vector<std::uint64_t> GuestIocbAddrs(Count);
  if (Is32Bit) {
    std::vector<std::uint32_t> Addrs32(Count);
    if (!CopyFromGuest(Addrs32.data(), GuestIocbPP, Count * sizeof(std::uint32_t))) {
      return ErrorResult(EFAULT);
    }
    for (std::size_t i = 0; i < Count; ++i) {
      GuestIocbAddrs[i] = Addrs32[i];
    }
  } else {
    if (!CopyFromGuest(GuestIocbAddrs.data(), GuestIocbPP, Count * sizeof(std::uint64_t))) {
      return ErrorResult(EFAULT);
    }
  }

  std::vector<std::shared_ptr<PendingRequest>> Prepared;
  Prepared.reserve(Count);
  int PrepError = 0;
  for (std::size_t i = 0; i < Count; ++i) {
    std::unique_ptr<PendingRequest> Req;
    PrepError = PrepareRequest(Frame, GuestIocbAddrs[i], Is32Bit, Req);
    if (PrepError != 0) {
      break;
    }
    const std::uint32_t KeyZero = 0;
    if (!CopyToGuest(GuestIocbAddrs[i] + offsetof(GuestAioIocb, Key), &KeyZero, sizeof(KeyZero))) {
      PrepError = EFAULT;
      break;
    }
    Prepared.push_back(std::shared_ptr<PendingRequest>(std::move(Req)));
  }

  if (Prepared.empty()) {
    return ErrorResult(PrepError != 0 ? PrepError : EINVAL);
  }

  const std::size_t SubmitCount = Prepared.size();
  std::vector<std::uint64_t> Keys(SubmitCount);
  std::vector<GuestAioIocb*> HostPtrs(SubmitCount);
  {
    std::lock_guard<std::mutex> ReqLock(Ctx->ReqMutex);
    for (std::size_t i = 0; i < SubmitCount; ++i) {
      GuestAioIocb* HostIocbPtr = &Prepared[i]->HostIocb;
      const std::uint64_t Key = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(HostIocbPtr));
      Keys[i] = Key;
      HostPtrs[i] = HostIocbPtr;
      Ctx->ActiveRequests.emplace(Key, std::move(Prepared[i]));
    }
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(
    SYS_io_submit, static_cast<long>(Ctx->HostCtx), static_cast<long>(SubmitCount),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostPtrs.data())));
  const int SubmitErrno = Result < 0 ? SyscallErrno() : 0;
  if (Result > 0 && !FEX::HLE::IsValidHostResultCount(Result, SubmitCount)) {
    return ErrorResult(EIO);
  }
  const std::size_t Accepted = Result > 0 ? static_cast<std::size_t>(Result) : 0;

  if (Accepted < SubmitCount) {
    std::lock_guard<std::mutex> ReqLock(Ctx->ReqMutex);
    for (std::size_t i = Accepted; i < SubmitCount; ++i) {
      Ctx->ActiveRequests.erase(Keys[i]);
    }
  }

  if (Result < 0) {
    return ErrorResult(SubmitErrno);
  }
  if (Accepted == 0 && PrepError != 0) {
    return ErrorResult(PrepError);
  }
  return static_cast<std::uint64_t>(Accepted);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoCancel(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::uint64_t GuestIocb, std::uint64_t GuestResult) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if (!ValidateGuestRange(Frame, GuestResult, sizeof(GuestAioEvent), FEXCore::CPU::WasmGuestAddressSpace::Write)) {
    return ErrorResult(EFAULT);
  }

  std::uint32_t Key = 0;
  if (GuestIocb > std::numeric_limits<std::uint64_t>::max() - offsetof(GuestAioIocb, Key) ||
      !CopyFromGuest(&Key, GuestIocb + offsetof(GuestAioIocb, Key), sizeof(Key))) {
    return ErrorResult(EFAULT);
  }
  if (Key != 0) {
    return ErrorResult(EINVAL);
  }

  auto Ctx = LookupContext(GuestCtx);
  if (!Ctx) {
    return ErrorResult(EINVAL);
  }

  std::shared_ptr<PendingRequest> TargetReq;
  std::uint64_t TargetKey = 0;
  {
    std::lock_guard<std::mutex> ReqLock(Ctx->ReqMutex);
    for (const auto& [ReqKey, Req] : Ctx->ActiveRequests) {
      if (Req->GuestIocbAddr == GuestIocb) {
        TargetKey = ReqKey;
        TargetReq = Req;
        break;
      }
    }
  }
  if (!TargetReq) {
    return ErrorResult(EINVAL);
  }

  GuestAioEvent HostResult {};
  errno = 0;
  const long Result = Wafex::HostSyscall(
    SYS_io_cancel, static_cast<long>(Ctx->HostCtx),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(&TargetReq->HostIocb)),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(&HostResult)));
  if (Result < 0) {
    return ErrorResult(SyscallErrno());
  }
  if (Result == 0) {
    HostResult.Obj = TargetKey;
    FinalizeCompletedEvent(*Ctx, HostResult);
    if (!CopyToGuest(GuestResult, &HostResult, sizeof(HostResult))) {
      return ErrorResult(EFAULT);
    }
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoGetevents(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::int64_t MinNr, std::int64_t Nr,
  std::uint64_t GuestEvents, std::uint64_t GuestTimeout, bool Time64) {
  return RunGetEvents(Frame, GuestCtx, MinNr, Nr, GuestEvents, GuestTimeout, 0, Time64, false, false);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestIoPgetevents(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestCtx, std::int64_t MinNr, std::int64_t Nr,
  std::uint64_t GuestEvents, std::uint64_t GuestTimeout, std::uint64_t GuestUSig, bool Time64, bool Is32Bit) {
  return RunGetEvents(Frame, GuestCtx, MinNr, Nr, GuestEvents, GuestTimeout, GuestUSig, Time64, Is32Bit, true);
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexResetAIOAfterFork() noexcept {
  GetAIOTableStorage().store(new AIOTableState(), std::memory_order_release);
}
