// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestNuma.h"

#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/syscall.h>
#include <vector>

namespace {
constexpr std::uint64_t MaxNumaNodesBits = 4096ULL * 8ULL;
constexpr std::uint64_t MaxMovePagesCount = 1ULL << 20;
constexpr std::size_t kStackMaskWords = 16; // 1024 NUMA nodes on stack
constexpr std::size_t kStackMovePages = 16; // 16 pages on stack

static_assert(sizeof(const void*) == sizeof(std::uint64_t));

template<typename T, std::size_t StackCount>
class NumaBuffer final {
public:
  void ResizeZero(std::size_t Count) {
    if (Count == 0) {
      Ptr = nullptr;
      Size = 0;
      return;
    }
    if (Count <= StackCount) {
      Stack.fill(T {});
      Ptr = Stack.data();
      Size = Count;
      return;
    }
    Heap.assign(Count, T {});
    Ptr = Heap.data();
    Size = Count;
  }

  T* data() noexcept { return Ptr; }
  const T* data() const noexcept { return Ptr; }
  std::size_t size() const noexcept { return Size; }
  bool empty() const noexcept { return Size == 0; }
  T& operator[](std::size_t Index) noexcept { return Ptr[Index]; }
  const T& operator[](std::size_t Index) const noexcept { return Ptr[Index]; }

private:
  std::array<T, StackCount> Stack {};
  std::vector<T> Heap;
  T* Ptr {nullptr};
  std::size_t Size {0};
};

using NumaMaskBuffer = NumaBuffer<unsigned long, kStackMaskWords>;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-static_cast<std::int64_t>(Error));
}

int SyscallErrno() noexcept {
  return errno != 0 ? errno : EIO;
}

bool CopyFromGuest(void* HostDestination, std::uint64_t GuestAddress, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > UINTPTR_MAX ||
      Size > UINTPTR_MAX - static_cast<std::uintptr_t>(GuestAddress)) {
    return false;
  }
  return Wasm64CopyFromUser(HostDestination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(GuestAddress)), Size) == 0;
}

bool CopyToGuest(std::uint64_t GuestAddress, const void* HostSource, std::size_t Size) noexcept {
  if (Size == 0) {
    return true;
  }
  if (GuestAddress == 0 || GuestAddress > UINTPTR_MAX ||
      Size > UINTPTR_MAX - static_cast<std::uintptr_t>(GuestAddress)) {
    return false;
  }
  return Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), HostSource, Size) == 0;
}

int ReadGuestNodemask(std::uint64_t GuestNodemask, std::uint64_t Maxnode, bool Is32Bit,
                      NumaMaskBuffer& HostMask, unsigned long*& OutHostPtr,
                      std::uint64_t& OutHostMaxnode) {
  OutHostPtr = nullptr;
  OutHostMaxnode = Maxnode;
  if (Maxnode > MaxNumaNodesBits) {
    return EINVAL;
  }
  if (GuestNodemask == 0 || Maxnode == 0) {
    return 0;
  }

  const std::uint64_t NrBits = Maxnode - 1;
  const std::size_t HostWords = static_cast<std::size_t>((NrBits + (8 * sizeof(unsigned long)) - 1) / (8 * sizeof(unsigned long)));
  HostMask.ResizeZero(std::max<std::size_t>(HostWords, 1));

  if (NrBits > 0) {
    if (Is32Bit) {
      const std::size_t GuestWords = static_cast<std::size_t>((NrBits + 31) / 32);
      NumaBuffer<std::uint32_t, kStackMaskWords * 2> GuestMask32;
      GuestMask32.ResizeZero(GuestWords);
      if (!CopyFromGuest(GuestMask32.data(), GuestNodemask, GuestWords * sizeof(std::uint32_t))) {
        return EFAULT;
      }
      for (std::size_t i = 0; i < GuestWords; ++i) {
        const std::size_t HostIdx = i / 2;
        const std::uint64_t Shift = (i % 2) * 32U;
        HostMask[HostIdx] |= static_cast<unsigned long>(GuestMask32[i]) << Shift;
      }
    } else {
      const std::size_t GuestWords = static_cast<std::size_t>((NrBits + 63) / 64);
      if (!CopyFromGuest(HostMask.data(), GuestNodemask, GuestWords * sizeof(std::uint64_t))) {
        return EFAULT;
      }
    }
  }

  OutHostPtr = HostMask.data();
  return 0;
}

int WriteGuestNodemask(std::uint64_t GuestNodemask, std::uint64_t Maxnode, bool Is32Bit,
                       const NumaMaskBuffer& HostMask) {
  if (GuestNodemask == 0 || Maxnode <= 1) {
    return 0;
  }
  const std::uint64_t NrBits = Maxnode - 1;
  if (Is32Bit) {
    const std::size_t GuestWords = static_cast<std::size_t>((NrBits + 31) / 32);
    NumaBuffer<std::uint32_t, kStackMaskWords * 2> GuestMask32;
    GuestMask32.ResizeZero(GuestWords);
    for (std::size_t i = 0; i < GuestWords; ++i) {
      const std::size_t HostIdx = i / 2;
      const std::uint64_t Shift = (i % 2) * 32U;
      if (HostIdx < HostMask.size()) {
        GuestMask32[i] = static_cast<std::uint32_t>((HostMask[HostIdx] >> Shift) & 0xFFFFFFFFULL);
      }
    }
    if (!CopyToGuest(GuestNodemask, GuestMask32.data(), GuestWords * sizeof(std::uint32_t))) {
      return EFAULT;
    }
  } else {
    const std::size_t GuestWords = static_cast<std::size_t>((NrBits + 63) / 64);
    if (!CopyToGuest(GuestNodemask, HostMask.data(), GuestWords * sizeof(std::uint64_t))) {
      return EFAULT;
    }
  }
  return 0;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMbind(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Addr, std::uint64_t Len, std::int32_t Mode,
  std::uint64_t GuestNodemask, std::uint64_t Maxnode, std::uint32_t Flags, bool Is32Bit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Maxnode > MaxNumaNodesBits) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  NumaMaskBuffer HostMask;
  unsigned long* HostMaskPtr = nullptr;
  std::uint64_t HostMaxnode = 0;
  const int MaskError = ReadGuestNodemask(GuestNodemask, Maxnode, Is32Bit, HostMask, HostMaskPtr, HostMaxnode);
  if (MaskError != 0) {
    return ErrorResult(MaskError);
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(
    SYS_mbind, static_cast<long>(Addr), static_cast<long>(Len), static_cast<long>(Mode),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostMaskPtr)), static_cast<long>(HostMaxnode),
    static_cast<long>(Flags));
  return Result < 0 ? ErrorResult(SyscallErrno()) : static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestSetMempolicy(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Mode, std::uint64_t GuestNodemask,
  std::uint64_t Maxnode, bool Is32Bit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Maxnode > MaxNumaNodesBits) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  NumaMaskBuffer HostMask;
  unsigned long* HostMaskPtr = nullptr;
  std::uint64_t HostMaxnode = 0;
  const int MaskError = ReadGuestNodemask(GuestNodemask, Maxnode, Is32Bit, HostMask, HostMaskPtr, HostMaxnode);
  if (MaskError != 0) {
    return ErrorResult(MaskError);
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(
    SYS_set_mempolicy, static_cast<long>(Mode),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostMaskPtr)), static_cast<long>(HostMaxnode));
  return Result < 0 ? ErrorResult(SyscallErrno()) : static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestGetMempolicy(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestModeOut, std::uint64_t GuestNodemaskOut,
  std::uint64_t Maxnode, std::uint64_t Addr, std::uint64_t Flags, bool Is32Bit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Maxnode > MaxNumaNodesBits) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  int HostMode = 0;
  int* HostModePtr = GuestModeOut != 0 ? &HostMode : nullptr;
  NumaMaskBuffer HostMask;
  unsigned long* HostMaskPtr = nullptr;
  if (GuestNodemaskOut != 0 && Maxnode > 0) {
    const std::uint64_t NrBits = Maxnode - 1;
    const std::size_t HostWords = static_cast<std::size_t>((NrBits + (8 * sizeof(unsigned long)) - 1) / (8 * sizeof(unsigned long)));
    HostMask.ResizeZero(std::max<std::size_t>(HostWords, 1));
    HostMaskPtr = HostMask.data();
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(
    SYS_get_mempolicy, static_cast<long>(reinterpret_cast<std::uintptr_t>(HostModePtr)),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostMaskPtr)), static_cast<long>(Maxnode),
    static_cast<long>(Addr), static_cast<long>(Flags));
  if (Result < 0) {
    return ErrorResult(SyscallErrno());
  }

  if (GuestModeOut != 0) {
    const std::int32_t Mode32 = HostMode;
    if (!CopyToGuest(GuestModeOut, &Mode32, sizeof(Mode32))) {
      return ErrorResult(EFAULT);
    }
  }
  const int MaskWriteError = WriteGuestNodemask(GuestNodemaskOut, Maxnode, Is32Bit, HostMask);
  if (MaskWriteError != 0) {
    return ErrorResult(MaskWriteError);
  }
  return static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMigratePages(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t Maxnode,
  std::uint64_t GuestOldNodes, std::uint64_t GuestNewNodes, bool Is32Bit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Maxnode > MaxNumaNodesBits) {
    return ErrorResult(EINVAL);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  NumaMaskBuffer HostOldMask;
  NumaMaskBuffer HostNewMask;
  unsigned long* HostOldPtr = nullptr;
  unsigned long* HostNewPtr = nullptr;
  std::uint64_t HostMaxOld = 0;
  std::uint64_t HostMaxNew = 0;
  const int OldErr = ReadGuestNodemask(GuestOldNodes, Maxnode, Is32Bit, HostOldMask, HostOldPtr, HostMaxOld);
  if (OldErr != 0) {
    return ErrorResult(OldErr);
  }
  const int NewErr = ReadGuestNodemask(GuestNewNodes, Maxnode, Is32Bit, HostNewMask, HostNewPtr, HostMaxNew);
  if (NewErr != 0) {
    return ErrorResult(NewErr);
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(
    SYS_migrate_pages, static_cast<long>(Pid), static_cast<long>(Maxnode),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostOldPtr)),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostNewPtr)));
  return Result < 0 ? ErrorResult(SyscallErrno()) : static_cast<std::uint64_t>(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestMovePages(
  FEXCore::Core::CpuStateFrame* Frame, std::int32_t Pid, std::uint64_t Count, std::uint64_t GuestPages,
  std::uint64_t GuestNodes, std::uint64_t GuestStatus, std::int32_t Flags, bool Is32Bit) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  if (Count > MaxMovePagesCount) {
    return ErrorResult(ENOMEM);
  }
  if (Count != 0 && GuestPages == 0) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  const std::size_t PageCount = static_cast<std::size_t>(Count);
  NumaBuffer<const void*, kStackMovePages> HostPages;
  NumaBuffer<std::int32_t, kStackMovePages> HostNodes;
  NumaBuffer<std::int32_t, kStackMovePages> HostStatus;

  if (PageCount != 0) {
    HostPages.ResizeZero(PageCount);
    if (Is32Bit) {
      NumaBuffer<std::uint32_t, kStackMovePages> Pages32;
      Pages32.ResizeZero(PageCount);
      if (!CopyFromGuest(Pages32.data(), GuestPages, PageCount * sizeof(std::uint32_t))) {
        return ErrorResult(EFAULT);
      }
      for (std::size_t i = 0; i < PageCount; ++i) {
        HostPages[i] = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Pages32[i]));
      }
    } else {
      if (!CopyFromGuest(HostPages.data(), GuestPages, PageCount * sizeof(std::uint64_t))) {
        return ErrorResult(EFAULT);
      }
    }

    if (GuestNodes != 0) {
      HostNodes.ResizeZero(PageCount);
      if (!CopyFromGuest(HostNodes.data(), GuestNodes, PageCount * sizeof(std::int32_t))) {
        return ErrorResult(EFAULT);
      }
    }
    if (GuestStatus != 0) {
      HostStatus.ResizeZero(PageCount);
    }
  }

  errno = 0;
  const long Result = Wafex::HostSyscall(
    SYS_move_pages, static_cast<long>(Pid), static_cast<long>(Count),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostPages.empty() ? nullptr : HostPages.data())),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostNodes.empty() ? nullptr : HostNodes.data())),
    static_cast<long>(reinterpret_cast<std::uintptr_t>(HostStatus.empty() ? nullptr : HostStatus.data())),
    static_cast<long>(Flags));
  if (Result < 0) {
    return ErrorResult(SyscallErrno());
  }

  if (!HostStatus.empty() && !CopyToGuest(GuestStatus, HostStatus.data(), PageCount * sizeof(std::int32_t))) {
    return ErrorResult(EFAULT);
  }
  return static_cast<std::uint64_t>(Result);
}
