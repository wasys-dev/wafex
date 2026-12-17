// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestLSM.h"

#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Interface/Core/Runtime/HostSyscall.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "LinuxSyscalls/WasmSyscallNumbers.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
// Linux's x86-64 UAPI lsm_ctx layout is four 64-bit words followed by a
// flexible byte array. Keep the wire header local so the adapter does not
// depend on host libc having installed linux/lsm.h.
struct LSMContextHeader {
  std::uint64_t ID;
  std::uint64_t Flags;
  std::uint64_t Length;
  std::uint64_t ContextLength;
};

static_assert(sizeof(void*) == sizeof(std::uint64_t));
static_assert(sizeof(long) == sizeof(std::uint64_t));
static_assert(sizeof(unsigned long) == sizeof(std::uint64_t));
static_assert(sizeof(LSMContextHeader) == 32);
static_assert(alignof(LSMContextHeader) == alignof(std::uint64_t));

constexpr std::uint32_t LSMAttrUndefined = 0;
constexpr std::uint32_t LSMFlagSingle = 1;
constexpr std::size_t LSMSetMaxSize = 4096;
constexpr std::size_t kStackLSMBytes = 512;

using OwnedBuffer = std::unique_ptr<std::byte, decltype(&std::free)>;

std::uint64_t ErrorResult(int Error) noexcept {
  return static_cast<std::uint64_t>(-Error);
}

long SyscallAddress(const void* Pointer) noexcept {
  return static_cast<long>(reinterpret_cast<std::uintptr_t>(Pointer));
}

std::uint64_t GuestAddressAt(std::uint64_t Address, std::size_t Offset) noexcept {
  if (Offset > std::numeric_limits<std::uint64_t>::max() - Address) {
    return std::numeric_limits<std::uint64_t>::max();
  }
  return Address + static_cast<std::uint64_t>(Offset);
}

void* GuestPointer(std::uint64_t Address) noexcept {
  if (Address > std::numeric_limits<std::uintptr_t>::max()) {
    return reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max());
  }
  return reinterpret_cast<void*>(static_cast<std::uintptr_t>(Address));
}

bool ValidGuestRange(std::uint64_t Address, std::size_t Size) noexcept {
  if (Size == 0) {
    return Address <= std::numeric_limits<std::uintptr_t>::max();
  }
  if (Address == 0 || Address > std::numeric_limits<std::uintptr_t>::max()) {
    return false;
  }
  return Size - 1 <= std::numeric_limits<std::uintptr_t>::max() - static_cast<std::uintptr_t>(Address);
}

int CopyFromGuest(void* Destination, std::uint64_t Address, std::size_t Size) noexcept {
  if (!ValidGuestRange(Address, Size)) {
    return EFAULT;
  }
  return Wasm64CopyFromUser(Destination, GuestPointer(Address), Size);
}

int CopyToGuest(std::uint64_t Address, const void* Source, std::size_t Size) noexcept {
  if (!ValidGuestRange(Address, Size)) {
    return EFAULT;
  }
  return Wasm64CopyToUser(GuestPointer(Address), Source, Size);
}

std::uint64_t ConvertSyscallResult(long Result) noexcept {
  if (Result != -1) {
    return static_cast<std::uint64_t>(Result);
  }
  const int Error = errno;
  return ErrorResult(Error == 0 ? EIO : Error);
}

std::uint64_t RawGetSelfAttr(std::uint32_t Attr, void* Context, std::uint32_t* Size, std::uint32_t Flags) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_lsm_get_self_attr, static_cast<long>(Attr), SyscallAddress(Context),
                                          SyscallAddress(Size), static_cast<long>(Flags));
  return ConvertSyscallResult(Result);
}

std::uint64_t RawSetSelfAttr(std::uint32_t Attr, const void* Context, std::uint32_t Size, std::uint32_t Flags) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_lsm_set_self_attr, static_cast<long>(Attr), SyscallAddress(Context),
                                          static_cast<long>(Size), static_cast<long>(Flags));
  return ConvertSyscallResult(Result);
}

std::uint64_t RawListModules(std::uint64_t* IDs, std::uint32_t* Size, std::uint32_t Flags) noexcept {
  errno = 0;
  const long Result = Wafex::HostSyscall(SYS_lsm_list_modules, SyscallAddress(IDs), SyscallAddress(Size), static_cast<long>(Flags));
  return ConvertSyscallResult(Result);
}

bool ResultCopiesGetSize(std::uint64_t Result) noexcept {
  const auto SignedResult = static_cast<std::int64_t>(Result);
  return SignedResult >= 0 || SignedResult == -E2BIG || SignedResult == -EOPNOTSUPP;
}

std::size_t GetCompleteRecordPrefix(const std::byte* Buffer, std::size_t Capacity) noexcept {
  constexpr std::size_t HeaderSize = sizeof(LSMContextHeader);
  std::size_t Offset = 0;
  while (Capacity - Offset >= HeaderSize) {
    LSMContextHeader Header {};
    std::memcpy(&Header, Buffer + Offset, sizeof(Header));
    if (Header.ID == LSMAttrUndefined || Header.Length < HeaderSize || (Header.Length & 7) != 0 || Header.Length > Capacity - Offset ||
        Header.ContextLength > Header.Length - HeaderSize) {
      break;
    }

    const std::uint64_t UnpaddedLength = HeaderSize + Header.ContextLength;
    if (UnpaddedLength > std::numeric_limits<std::uint64_t>::max() - 7 || ((UnpaddedLength + 7) & ~std::uint64_t {7}) != Header.Length) {
      break;
    }

    Offset += static_cast<std::size_t>(Header.Length);
  }
  return Offset;
}

int CopyContextRecordsToGuest(std::uint64_t GuestAddress, const std::byte* Buffer, std::size_t Size) noexcept {
  constexpr std::size_t HeaderSize = sizeof(LSMContextHeader);
  std::size_t Offset = 0;
  while (Offset < Size) {
    if (Size - Offset < HeaderSize) {
      return EIO;
    }

    LSMContextHeader Header {};
    std::memcpy(&Header, Buffer + Offset, sizeof(Header));
    if (Header.ID == LSMAttrUndefined || Header.Length < HeaderSize || (Header.Length & 7) != 0 || Header.Length > Size - Offset ||
        Header.ContextLength > Header.Length - HeaderSize) {
      return EIO;
    }

    const std::uint64_t UnpaddedLength = HeaderSize + Header.ContextLength;
    if (UnpaddedLength > std::numeric_limits<std::uint64_t>::max() - 7 || ((UnpaddedLength + 7) & ~std::uint64_t {7}) != Header.Length) {
      return EIO;
    }

    const std::uint64_t Destination = GuestAddressAt(GuestAddress, Offset);
    if (Destination == std::numeric_limits<std::uint64_t>::max() ||
        CopyToGuest(Destination, Buffer + Offset, static_cast<std::size_t>(Header.Length)) != 0) {
      return EFAULT;
    }
    Offset += static_cast<std::size_t>(Header.Length);
  }
  return 0;
}

int CopyModuleIDsToGuest(std::uint64_t GuestAddress, const std::byte* Buffer, std::size_t Size) noexcept {
  if ((Size & (sizeof(std::uint64_t) - 1)) != 0) {
    return EIO;
  }

  for (std::size_t Offset = 0; Offset < Size; Offset += sizeof(std::uint64_t)) {
    const std::uint64_t Destination = GuestAddressAt(GuestAddress, Offset);
    if (Destination == std::numeric_limits<std::uint64_t>::max() || CopyToGuest(Destination, Buffer + Offset, sizeof(std::uint64_t)) != 0) {
      return EFAULT;
    }
  }
  return 0;
}

OwnedBuffer AllocateZeroed(std::size_t Size) noexcept {
  if (Size == 0) {
    return OwnedBuffer {nullptr, &std::free};
  }
  auto* Memory = static_cast<std::byte*>(std::malloc(Size));
  if (Memory != nullptr) {
    std::memset(Memory, 0, Size);
  }
  return OwnedBuffer {Memory, &std::free};
}

bool AllocateZeroedOrStack(std::size_t Size, std::byte* StackBuffer, std::size_t StackCapacity, OwnedBuffer& HeapBuffer,
                           std::byte*& OutputPtr) noexcept {
  OutputPtr = nullptr;
  if (Size == 0) {
    return true;
  }
  if (Size <= StackCapacity) {
    std::memset(StackBuffer, 0, Size);
    OutputPtr = StackBuffer;
    return true;
  }
  HeapBuffer = AllocateZeroed(Size);
  OutputPtr = HeapBuffer.get();
  return OutputPtr != nullptr;
}

std::uint64_t GetSelfAttr(FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Attr, std::uint64_t GuestContext, std::uint64_t GuestSize,
                          std::uint32_t Flags) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // The kernel checks an undefined attribute before touching the size pointer.
  if (Attr == LSMAttrUndefined) {
    return RawGetSelfAttr(Attr, nullptr, nullptr, Flags);
  }

  // security_getselfattr returns EINVAL for a null size argument before it
  // reads the context or validates flags.
  if (GuestSize == 0) {
    return RawGetSelfAttr(Attr, nullptr, nullptr, Flags);
  }

  std::uint32_t GuestCapacity {};
  if (CopyFromGuest(&GuestCapacity, GuestSize, sizeof(GuestCapacity)) != 0) {
    auto* BadSize = reinterpret_cast<std::uint32_t*>(std::numeric_limits<std::uintptr_t>::max());
    return RawGetSelfAttr(Attr, nullptr, BadSize, Flags);
  }

  if (Flags != 0 && Flags != LSMFlagSingle) {
    return RawGetSelfAttr(Attr, nullptr, &GuestCapacity, Flags);
  }
  if (Flags == LSMFlagSingle && GuestContext == 0) {
    return RawGetSelfAttr(Attr, nullptr, &GuestCapacity, Flags);
  }

  LSMContextHeader Selector {};
  if (Flags == LSMFlagSingle) {
    if (CopyFromGuest(&Selector, GuestContext, sizeof(Selector)) != 0) {
      return RawGetSelfAttr(Attr, reinterpret_cast<void*>(std::numeric_limits<std::uintptr_t>::max()), &GuestCapacity, Flags);
    }
    if (Selector.ID == LSMAttrUndefined) {
      return RawGetSelfAttr(Attr, &Selector, &GuestCapacity, Flags);
    }
    // The pinned kernel uses only the ID from the SINGLE selector. Poison the
    // output-shape fields so an untouched input header can never be mistaken
    // for a record written by an LSM hook.
    Selector.Flags = 0;
    Selector.Length = 0;
    Selector.ContextLength = 0;
  }

  // A NULL guest context is the documented size-query form. Forward it
  // directly with the caller's capacity so the kernel preserves the exact
  // query and error behavior without a second pass.
  if (GuestContext == 0 && Flags == 0) {
    std::uint32_t OutputSize = GuestCapacity;
    const std::uint64_t Result = RawGetSelfAttr(Attr, nullptr, &OutputSize, Flags);
    if (ResultCopiesGetSize(Result) && CopyToGuest(GuestSize, &OutputSize, sizeof(OutputSize)) != 0) {
      return ErrorResult(EFAULT);
    }
    return Result;
  }

  // A data request is exactly one kernel operation. The owned buffer has the
  // caller's original capacity so hook errors and E2BIG retain the same
  // successful-record prefix that the kernel produced for this call.
  const std::size_t BufferCapacity = GuestCapacity;
  const std::size_t BackingCapacity = Flags == LSMFlagSingle ? std::max(BufferCapacity, sizeof(LSMContextHeader)) : BufferCapacity;
  alignas(8) std::byte StackBuffer[kStackLSMBytes];
  OwnedBuffer HeapBuffer {nullptr, &std::free};
  std::byte* BufferPtr = nullptr;
  if (!AllocateZeroedOrStack(BackingCapacity, StackBuffer, sizeof(StackBuffer), HeapBuffer, BufferPtr)) {
    return ErrorResult(ENOMEM);
  }

  alignas(8) std::array<std::byte, 1> EmptyOutput {};
  std::byte* Output = BufferPtr != nullptr ? BufferPtr : EmptyOutput.data();
  if (Flags == LSMFlagSingle) {
    std::memcpy(Output, &Selector, sizeof(Selector));
  }

  std::uint32_t OutputSize = GuestCapacity;
  const std::uint64_t Result = RawGetSelfAttr(Attr, Output, &OutputSize, Flags);
  const auto SignedResult = static_cast<std::int64_t>(Result);

  std::size_t CopyLength = 0;
  if (SignedResult >= 0) {
    CopyLength = std::min<std::size_t>(OutputSize, BufferCapacity);
  } else {
    // E2BIG and later hook errors may follow successful hook copyouts. The
    // zeroed buffer lets us recover only complete, internally consistent
    // records that were actually written.
    CopyLength = GetCompleteRecordPrefix(Output, BufferCapacity);
  }

  if (CopyLength != 0) {
    const int CopyError = CopyContextRecordsToGuest(GuestContext, Output, CopyLength);
    if (CopyError != 0) {
      return ErrorResult(CopyError);
    }
  }
  if (ResultCopiesGetSize(Result) && CopyToGuest(GuestSize, &OutputSize, sizeof(OutputSize)) != 0) {
    return ErrorResult(EFAULT);
  }
  return Result;
}

std::uint64_t ListModules(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestIDs, std::uint64_t GuestSize, std::uint32_t Flags) noexcept {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // Linux checks flags before reading size, then reads the input size and
  // writes the required size before checking capacity or touching IDs.
  if (Flags != 0) {
    return RawListModules(nullptr, nullptr, Flags);
  }
  if (GuestSize == 0) {
    return RawListModules(nullptr, nullptr, Flags);
  }

  std::uint32_t GuestCapacity {};
  if (CopyFromGuest(&GuestCapacity, GuestSize, sizeof(GuestCapacity)) != 0) {
    auto* BadSize = reinterpret_cast<std::uint32_t*>(std::numeric_limits<std::uintptr_t>::max());
    return RawListModules(nullptr, BadSize, Flags);
  }

  std::uint32_t RequiredSize = 0;
  const std::uint64_t QueryResult = RawListModules(nullptr, &RequiredSize, Flags);
  const auto QuerySigned = static_cast<std::int64_t>(QueryResult);
  if (QuerySigned < 0 && QuerySigned != -E2BIG) {
    return QueryResult;
  }

  if (GuestCapacity < RequiredSize) {
    if (CopyToGuest(GuestSize, &RequiredSize, sizeof(RequiredSize)) != 0) {
      return ErrorResult(EFAULT);
    }
    return ErrorResult(E2BIG);
  }

  for (;;) {
    alignas(8) std::byte StackBuffer[kStackLSMBytes];
    OwnedBuffer HeapBuffer {nullptr, &std::free};
    std::byte* BufferPtr = nullptr;
    if (!AllocateZeroedOrStack(RequiredSize, StackBuffer, sizeof(StackBuffer), HeapBuffer, BufferPtr)) {
      if (CopyToGuest(GuestSize, &RequiredSize, sizeof(RequiredSize)) != 0) {
        return ErrorResult(EFAULT);
      }
      return ErrorResult(ENOMEM);
    }

    std::uint32_t OutputSize = RequiredSize;
    auto* IDs = reinterpret_cast<std::uint64_t*>(BufferPtr);
    const std::uint64_t Result = RawListModules(IDs, &OutputSize, Flags);
    const auto SignedResult = static_cast<std::int64_t>(Result);
    if (SignedResult == -E2BIG && OutputSize > RequiredSize && OutputSize <= GuestCapacity) {
      RequiredSize = OutputSize;
      continue;
    }

    if (CopyToGuest(GuestSize, &OutputSize, sizeof(OutputSize)) != 0) {
      return ErrorResult(EFAULT);
    }
    if (SignedResult >= 0 && OutputSize != 0) {
      if (OutputSize > RequiredSize) {
        return ErrorResult(EIO);
      }
      const int CopyError = CopyModuleIDsToGuest(GuestIDs, BufferPtr, OutputSize);
      if (CopyError != 0) {
        return ErrorResult(CopyError);
      }
    }
    return Result;
  }
}
} // namespace

#if !defined(SYS_lsm_get_self_attr) || !defined(SYS_lsm_set_self_attr) || !defined(SYS_lsm_list_modules)
#error "Wasm LSM support requires the target Linux LSM syscall numbers"
#endif

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestLSMGetSelfAttr64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Attr, std::uint64_t GuestContext, std::uint64_t GuestSize, std::uint32_t Flags) {
  return GetSelfAttr(Frame, Attr, GuestContext, GuestSize, Flags);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexGuestLSMSetSelfAttr64(
  FEXCore::Core::CpuStateFrame* Frame, std::uint32_t Attr, std::uint64_t GuestContext, std::uint32_t Size, std::uint32_t Flags) {
  if (Frame == nullptr) {
    return ErrorResult(EFAULT);
  }
  FEXCore::CPU::WasmGuestExecutionScope GuestScope {Frame};

  // security_setselfattr checks flags, the minimum size and PAGE_SIZE before
  // copying its context. Use a guaranteed-invalid host pointer on those early
  // paths so the kernel retains that validation order.
  constexpr auto BadPointer = std::numeric_limits<std::uintptr_t>::max();
  const void* HostContext = reinterpret_cast<const void*>(BadPointer);
  std::uint32_t HostSize = Size;
  if (Size > LSMSetMaxSize) {
    // The x86-64 ABI caps this operation at its 4 KiB PAGE_SIZE, while the
    // Wasm host can use 64 KiB pages. Keep the guest's E2BIG boundary by
    // passing a size that is above either host page size; flags are unchanged
    // so the kernel still checks them first.
    HostSize = std::numeric_limits<std::uint32_t>::max();
  }
  alignas(8) std::array<std::byte, LSMSetMaxSize> Context {};
  if (Flags == 0 && Size >= sizeof(LSMContextHeader) && Size <= Context.size()) {
    if (CopyFromGuest(Context.data(), GuestContext, Size) == 0) {
      HostContext = Context.data();
    }
  }

  return RawSetSelfAttr(Attr, HostContext, HostSize, Flags);
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t
WafexGuestLSMListModules64(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestIDs, std::uint64_t GuestSize, std::uint32_t Flags) {
  return ListModules(Frame, GuestIDs, GuestSize, Flags);
}
