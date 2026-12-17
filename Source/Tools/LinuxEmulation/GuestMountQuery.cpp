// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestMountQuery.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"
#include "LinuxSyscalls/Syscalls.h"

#include <FEXCore/Core/CoreState.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <linux/mount.h>
#include <sys/syscall.h>
#include <type_traits>

namespace {
// The x86-64 guest ABI uses a 4K page for the versioned mnt_id_req size
// contract. The pinned Wasm kernel itself has 64K pages, so oversized guest
// requests are represented with a size just beyond the host kernel's limit.
constexpr std::uint32_t X86GuestPageSize = 4096;
constexpr std::uint32_t WasmKernelPageSize = 64 * 1024;
constexpr std::uint64_t ListmountMaximumCount = 1'000'000;

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(std::size_t) == sizeof(std::uint64_t));
static_assert(sizeof(struct mnt_id_req) == 32);
static_assert(MNT_ID_REQ_SIZE_VER0 == 24);
static_assert(MNT_ID_REQ_SIZE_VER1 == 32);
static_assert(offsetof(struct statmount, str) == sizeof(struct statmount));

#if !defined(SYS_statmount) || !defined(SYS_listmount)
#error "Wasm64 mount query support requires statmount and listmount syscalls"
#endif

std::uint64_t NegativeErrno(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

void* InvalidUserPointer() noexcept {
  return reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max());
}

bool KernelAccessOk(std::uint64_t Address, std::uint64_t Size) noexcept {
  const auto Limit = FEX::HLE::SyscallHandler::TASK_MAX_64BIT;
  return Size <= Limit && Address <= Limit - Size;
}

bool CopyFromGuest(void* Destination, std::uint64_t Address, std::size_t Size) noexcept {
  if (!KernelAccessOk(Address, Size)) {
    return false;
  }
  if (Size == 0) {
    return true;
  }
  return Wasm64CopyFromUser(Destination, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(Address)), Size) == 0;
}

const void* PrepareRequest(std::uint64_t GuestAddress, std::array<std::byte, X86GuestPageSize>& Buffer) noexcept {
  std::uint32_t GuestSize {};
  if (!CopyFromGuest(&GuestSize, GuestAddress, sizeof(GuestSize))) {
    return InvalidUserPointer();
  }

  std::memcpy(Buffer.data(), &GuestSize, sizeof(GuestSize));
  if (GuestSize < MNT_ID_REQ_SIZE_VER0) {
    // The kernel rejects the size before copy_struct_from_user reads the rest.
    return Buffer.data();
  }
  if (GuestSize > X86GuestPageSize) {
    // Preserve x86's 4K UAPI size limit even though the pinned Wasm kernel has
    // a 64K PAGE_SIZE. copy_mnt_id_req checks this field before reading tails.
    constexpr std::uint32_t HostOversize = WasmKernelPageSize + 1;
    std::memcpy(Buffer.data(), &HostOversize, sizeof(HostOversize));
    return Buffer.data();
  }

  if (!CopyFromGuest(Buffer.data(), GuestAddress, GuestSize)) {
    return InvalidUserPointer();
  }
  return Buffer.data();
}

std::uint64_t FinishSyscall(long Result) noexcept {
  if (Result == -1) {
    const int Error = errno;
    return NegativeErrno(Error == 0 ? EIO : Error);
  }
  return static_cast<std::uint64_t>(Result);
}

long RawStatmount(const void* Request, void* Buffer, std::size_t BufferSize, unsigned int Flags) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_statmount, reinterpret_cast<long>(Request), reinterpret_cast<long>(Buffer), BufferSize, Flags);
}

long RawListmount(const void* Request, std::uint64_t* MountIDs, std::size_t Count, unsigned int Flags) noexcept {
  errno = 0;
  return Wafex::HostSyscall(SYS_listmount, reinterpret_cast<long>(Request), reinterpret_cast<long>(MountIDs), Count, Flags);
}

} // namespace

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestStatmount64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRequest, std::uint64_t GuestBuffer, std::uint64_t GuestBufferSize, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  if ((Flags & ~STATMOUNT_BY_FD) != 0) {
    return FinishSyscall(RawStatmount(InvalidUserPointer(), InvalidUserPointer(), static_cast<std::size_t>(GuestBufferSize), Flags));
  }

  std::array<std::byte, X86GuestPageSize> RequestBuffer {};
  const void* Request = PrepareRequest(GuestRequest, RequestBuffer);

  // statmount checks flags and req/namespace validity before access_ok(buf).
  // Only the numerical user range is checked here, matching the kernel's
  // access_ok; mapping/permission faults are deferred until copyout.
  const bool BufferRangeValid = KernelAccessOk(GuestBuffer, GuestBufferSize);
  constexpr std::size_t kStackMountQueryBytes = 512;
  alignas(struct statmount) std::byte StackBuffer[kStackMountQueryBytes];
  std::unique_ptr<void, decltype(&std::free)> HeapBuffer {nullptr, &std::free};
  void* HostBuffer = InvalidUserPointer();
  std::size_t AllocationSize {};
  if (BufferRangeValid && GuestBufferSize <= std::numeric_limits<std::size_t>::max()) {
    AllocationSize = std::max<std::size_t>(static_cast<std::size_t>(GuestBufferSize), sizeof(struct statmount));
    if (AllocationSize <= sizeof(StackBuffer)) {
      HostBuffer = StackBuffer;
    } else {
      HeapBuffer.reset(std::malloc(AllocationSize));
      HostBuffer = HeapBuffer.get();
      if (HostBuffer == nullptr) {
        return NegativeErrno(ENOMEM);
      }
    }
  }

  const auto Result = RawStatmount(Request, HostBuffer, static_cast<std::size_t>(GuestBufferSize), Flags);
  const auto GuestResult = FinishSyscall(Result);
  if (Result < 0 || !BufferRangeValid) {
    return GuestResult;
  }

  std::size_t BytesToCopy = std::min<std::size_t>(static_cast<std::size_t>(GuestBufferSize), sizeof(struct statmount));
  if (GuestBufferSize >= sizeof(struct statmount)) {
    std::uint32_t ReportedSize {};
    std::memcpy(&ReportedSize, HostBuffer, sizeof(ReportedSize));
    if (ReportedSize > GuestBufferSize || ReportedSize > AllocationSize || ReportedSize < sizeof(struct statmount)) {
      return NegativeErrno(EIO);
    }
    BytesToCopy = ReportedSize;
  }

  if (BytesToCopy != 0 &&
      (GuestBuffer == 0 ||
       Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestBuffer)), HostBuffer, BytesToCopy) != 0)) {
    return NegativeErrno(EFAULT);
  }
  return GuestResult;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestListmount64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestRequest,
                                                                        std::uint64_t GuestMountIDs, std::uint64_t GuestMountIDCount,
                                                                        std::uint32_t Flags) {
  if (Frame == nullptr) {
    return NegativeErrno(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Linux validates flags, count, then the numeric output range before it
  // copies mnt_id_req. Keep those validation stages in the raw syscall.
  if ((Flags & ~LISTMOUNT_REVERSE) != 0 || GuestMountIDCount > ListmountMaximumCount) {
    std::array<std::byte, sizeof(struct mnt_id_req)> SafeRequest {};
    std::array<std::uint64_t, 1> SafeIDs {};
    return FinishSyscall(RawListmount(SafeRequest.data(), SafeIDs.data(), static_cast<std::size_t>(GuestMountIDCount), Flags));
  }

  if (GuestMountIDCount > std::numeric_limits<std::size_t>::max() / sizeof(std::uint64_t)) {
    // The kernel's max-count check should make this unreachable on Wasm64.
    return NegativeErrno(EOVERFLOW);
  }
  const std::size_t Count = static_cast<std::size_t>(GuestMountIDCount);
  const std::size_t OutputSize = Count * sizeof(std::uint64_t);
  const bool OutputRangeValid = KernelAccessOk(GuestMountIDs, OutputSize);

  std::array<std::byte, X86GuestPageSize> RequestBuffer {};
  const void* Request = PrepareRequest(GuestRequest, RequestBuffer);
  std::array<std::uint64_t, 64> StackIDs {};
  std::unique_ptr<std::uint64_t, decltype(&std::free)> HostIDs {nullptr, &std::free};
  std::uint64_t EmptyOutput {};
  std::uint64_t* Output = &EmptyOutput;
  if (OutputRangeValid && OutputSize != 0) {
    if (Count <= StackIDs.size()) {
      Output = StackIDs.data();
    } else {
      HostIDs.reset(static_cast<std::uint64_t*>(std::malloc(OutputSize)));
      if (!HostIDs) {
        return NegativeErrno(ENOMEM);
      }
      Output = HostIDs.get();
    }
  } else if (!OutputRangeValid) {
    Output = reinterpret_cast<std::uint64_t*>(InvalidUserPointer());
  }

  const auto Result = RawListmount(Request, Output, Count, Flags);
  const auto GuestResult = FinishSyscall(Result);
  if (Result <= 0 || !OutputRangeValid) {
    return GuestResult;
  }

  if (static_cast<std::uint64_t>(Result) > GuestMountIDCount) {
    return NegativeErrno(EIO);
  }
  const std::size_t BytesToCopy = static_cast<std::size_t>(Result) * sizeof(std::uint64_t);
  if (BytesToCopy != 0 &&
      (GuestMountIDs == 0 ||
       Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestMountIDs)), Output, BytesToCopy) != 0)) {
    return NegativeErrno(EFAULT);
  }
  return GuestResult;
}
