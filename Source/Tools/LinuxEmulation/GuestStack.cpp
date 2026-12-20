// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestStack.h"
#include "Interface/Core/Runtime/GuestExecutionScope.h"
#include "Tools/LinuxEmulation/UserMemory.h"

#include "Tools/LinuxEmulation/LinuxSyscalls/Syscalls.h"

#include <FEXCore/Utils/TypeDefines.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sys/mman.h>
#include <sys/auxv.h>
#include <sys/random.h>
#include <vector>

namespace FEX::HLE {
namespace {
  constexpr size_t PageSize = FEXCore::Utils::FEX_PAGE_SIZE;
  constexpr size_t PageMask = PageSize - 1;
  static_assert(PageSize != 0 && (PageSize & PageMask) == 0);

  class AllocationRollback {
  public:
    AllocationRollback(SyscallMmapInterface* Handler, FEXCore::Core::InternalThreadState* Thread, void* Base, size_t Size)
      : Handler {Handler}
      , Thread {Thread}
      , Base {Base}
      , Size {Size} {}

    AllocationRollback(const AllocationRollback&) = delete;
    AllocationRollback& operator=(const AllocationRollback&) = delete;

    ~AllocationRollback() {
      if (!Active) {
        return;
      }

      const int SavedErrno = errno;
      Handler->GuestMunmap(Thread, Base, Size);
      errno = SavedErrno;
    }

    void Commit() {
      Active = false;
    }

  private:
    SyscallMmapInterface* Handler;
    FEXCore::Core::InternalThreadState* Thread;
    void* Base;
    size_t Size;
    bool Active {true};
  };

  [[nodiscard]] int ErrorFromMmapPointer(void* Result) {
    const uintptr_t ErrorValue = uintptr_t {0} - reinterpret_cast<uintptr_t>(Result);
    return ErrorValue > 0 && ErrorValue <= 4095 ? static_cast<int>(ErrorValue) : ENOMEM;
  }
} // namespace

std::optional<WasmGuestStack>
AllocateWasmGuestStack(FEXCore::Core::InternalThreadState* Thread, SyscallMmapInterface* Handler, size_t Size, bool Executable) {
  if (Handler == nullptr || Size == 0) {
    errno = EINVAL;
    return {};
  }
  if (Size > std::numeric_limits<size_t>::max() - PageMask) {
    errno = EOVERFLOW;
    return {};
  }

  const size_t RoundedSize = (Size + PageMask) & ~PageMask;
  void* const Mapping = Handler->GuestMmap(Thread, nullptr, RoundedSize, PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK | MAP_GROWSDOWN, -1, 0);
  if (HasSyscallError(Mapping)) {
    errno = ErrorFromMmapPointer(Mapping);
    return {};
  }

  AllocationRollback Rollback {Handler, Thread, Mapping, RoundedSize};
  const uintptr_t Base = reinterpret_cast<uintptr_t>(Mapping);
  if ((Base & static_cast<uintptr_t>(PageMask)) != 0) {
    errno = ENOMEM;
    return {};
  }
  if (Base > std::numeric_limits<uintptr_t>::max() - RoundedSize) {
    errno = EOVERFLOW;
    return {};
  }

  int ExpectedProtection = PROT_READ | PROT_WRITE;
  if (Executable) {
    ExpectedProtection |= PROT_EXEC;
  }
  Handler->AddVirtualPage(Thread, Base, RoundedSize, ExpectedProtection);
  Rollback.Commit();
  return WasmGuestStack {.Base = Base, .Size = RoundedSize};
}

int BuildWasmGuestInitialStack(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestStackBase, std::uint64_t GuestStackSize,
                               bool GuestIs64Bit, std::span<const std::string_view> Arguments,
                               std::span<const std::string_view> Environment, std::string_view ExecuteFilename,
                               std::span<const WasmGuestAuxiliaryEntry> AuxiliaryEntries, std::string_view PlatformName,
                               WasmGuestInitialStackState& Result) noexcept {
  constexpr std::uint64_t Guest32AddressLimit = std::uint64_t {1} << 32;
  constexpr std::uint64_t PlatformNameCapacity = 7;
  constexpr std::uint64_t StackAlignment = 16;
  constexpr std::uint64_t RandomSize = 16;

  if (Frame == nullptr || Arguments.empty() || PlatformName.size() >= PlatformNameCapacity) {
    return EINVAL;
  }
  if (GuestStackSize > std::numeric_limits<std::uint64_t>::max() - GuestStackBase) {
    return EOVERFLOW;
  }
  const std::uint64_t StackEnd = GuestStackBase + GuestStackSize;
  if (!GuestIs64Bit && (GuestStackBase >= Guest32AddressLimit || StackEnd > Guest32AddressLimit)) {
    return EOVERFLOW;
  }
  if ((StackEnd & (StackAlignment - 1)) != 0) {
    return EINVAL;
  }

  const std::uint64_t PointerSize = GuestIs64Bit ? sizeof(std::uint64_t) : sizeof(std::uint32_t);
  const std::uint64_t AuxvEntrySize = PointerSize * 2;
  std::uint64_t ArgumentBackingSize {};
  std::uint64_t EnvironmentBackingSize {};
  auto AddChecked = [](std::uint64_t& Value, std::uint64_t Add) {
    if (Add > std::numeric_limits<std::uint64_t>::max() - Value) {
      return false;
    }
    Value += Add;
    return true;
  };
  auto AddStringSize = [&](std::uint64_t& Total, std::string_view String) {
    if (String.size() >= std::numeric_limits<std::uint64_t>::max()) {
      return false;
    }
    return AddChecked(Total, static_cast<std::uint64_t>(String.size()) + 1);
  };

  for (const std::string_view Argument : Arguments) {
    if (!AddStringSize(ArgumentBackingSize, Argument)) {
      return EOVERFLOW;
    }
  }
  for (const std::string_view Variable : Environment) {
    if (!AddStringSize(EnvironmentBackingSize, Variable)) {
      return EOVERFLOW;
    }
  }

  std::uint64_t TotalArgumentSize {};
  // argc, argv[] plus argv terminator, envp[] plus envp terminator.
  std::uint64_t PointerCount = 3;
  if (!AddChecked(PointerCount, static_cast<std::uint64_t>(Arguments.size())) ||
      !AddChecked(PointerCount, static_cast<std::uint64_t>(Environment.size()))) {
    return EOVERFLOW;
  }
  if (PointerCount > std::numeric_limits<std::uint64_t>::max() / PointerSize || !AddChecked(TotalArgumentSize, PointerCount * PointerSize)) {
    return EOVERFLOW;
  }
  const std::uint64_t AuxvOffset = TotalArgumentSize;
  if (AuxiliaryEntries.size() > std::numeric_limits<std::uint64_t>::max() / AuxvEntrySize) {
    return EOVERFLOW;
  }
  const std::uint64_t AuxvSize = static_cast<std::uint64_t>(AuxiliaryEntries.size()) * AuxvEntrySize;
  if (!AddChecked(TotalArgumentSize, AuxvSize)) {
    return EOVERFLOW;
  }

  const std::uint64_t ArgumentOffset = TotalArgumentSize;
  if (!AddChecked(TotalArgumentSize, ArgumentBackingSize)) {
    return EOVERFLOW;
  }
  const std::uint64_t EnvironmentOffset = TotalArgumentSize;
  if (!AddChecked(TotalArgumentSize, EnvironmentBackingSize)) {
    return EOVERFLOW;
  }
  const std::uint64_t PlatformOffset = TotalArgumentSize;
  if (!AddChecked(TotalArgumentSize, PlatformNameCapacity)) {
    return EOVERFLOW;
  }
  const std::uint64_t ExecFNOffset = TotalArgumentSize;
  if (!AddStringSize(TotalArgumentSize, ExecuteFilename)) {
    return EOVERFLOW;
  }
  if (TotalArgumentSize > std::numeric_limits<std::uint64_t>::max() - (StackAlignment - 1)) {
    return EOVERFLOW;
  }
  TotalArgumentSize = (TotalArgumentSize + StackAlignment - 1) & ~(StackAlignment - 1);
  const std::uint64_t RandomOffset = TotalArgumentSize;
  if (!AddChecked(TotalArgumentSize, RandomSize)) {
    return EOVERFLOW;
  }
  if (TotalArgumentSize > GuestStackSize) {
    return E2BIG;
  }

  const std::uint64_t GuestStackPointer = StackEnd - TotalArgumentSize;
  if (!GuestIs64Bit && (GuestStackPointer >= Guest32AddressLimit || GuestStackPointer + TotalArgumentSize > Guest32AddressLimit)) {
    return EOVERFLOW;
  }
  if (GuestStackPointer > std::numeric_limits<std::uint64_t>::max() - RandomOffset ||
      GuestStackPointer + RandomOffset > std::numeric_limits<std::uint64_t>::max() - RandomSize) {
    return EOVERFLOW;
  }

  std::vector<std::uint8_t> StackImage;
  try {
    if (TotalArgumentSize > std::numeric_limits<std::size_t>::max()) {
      return ENOMEM;
    }
    StackImage.resize(static_cast<std::size_t>(TotalArgumentSize), 0);
  } catch (const std::bad_alloc&) {
    return ENOMEM;
  } catch (const std::length_error&) {
    return ENOMEM;
  }

  auto StoreGuestWord = [&](std::uint64_t Offset, std::uint64_t Value) {
    if (Offset > StackImage.size() || PointerSize > StackImage.size() - Offset) {
      return false;
    }
    if (GuestIs64Bit) {
      std::memcpy(StackImage.data() + Offset, &Value, sizeof(Value));
    } else {
      if (Value > std::numeric_limits<std::uint32_t>::max()) {
        return false;
      }
      const auto NarrowValue = static_cast<std::uint32_t>(Value);
      std::memcpy(StackImage.data() + Offset, &NarrowValue, sizeof(NarrowValue));
    }
    return true;
  };

  auto GuestAddressForOffset = [&](std::uint64_t Offset, std::uint64_t& GuestAddress) {
    if (Offset > std::numeric_limits<std::uint64_t>::max() - GuestStackPointer) {
      return false;
    }
    GuestAddress = GuestStackPointer + Offset;
    return GuestIs64Bit || GuestAddress <= std::numeric_limits<std::uint32_t>::max();
  };

  if (!StoreGuestWord(0, Arguments.size())) {
    return EOVERFLOW;
  }

  const std::uint64_t ArgvOffset = PointerSize;
  const std::uint64_t ArgvTerminatorOffset = ArgvOffset + Arguments.size() * PointerSize;
  const std::uint64_t EnvpOffset = ArgvTerminatorOffset + PointerSize;
  std::uint64_t ArgumentBackingOffset {};
  for (std::size_t Index = 0; Index < Arguments.size(); ++Index) {
    std::uint64_t GuestAddress {};
    if (!GuestAddressForOffset(ArgumentOffset + ArgumentBackingOffset, GuestAddress) ||
        !StoreGuestWord(ArgvOffset + Index * PointerSize, GuestAddress)) {
      return EOVERFLOW;
    }
    const std::string_view Argument = Arguments[Index];
    if (!Argument.empty()) {
      std::memcpy(StackImage.data() + ArgumentOffset + ArgumentBackingOffset, Argument.data(), Argument.size());
    }
    ArgumentBackingOffset += Argument.size() + 1;
  }
  if (!StoreGuestWord(ArgvTerminatorOffset, 0)) {
    return EOVERFLOW;
  }

  std::uint64_t EnvironmentBackingOffset {};
  for (std::size_t Index = 0; Index < Environment.size(); ++Index) {
    std::uint64_t GuestAddress {};
    if (!GuestAddressForOffset(EnvironmentOffset + EnvironmentBackingOffset, GuestAddress) ||
        !StoreGuestWord(EnvpOffset + Index * PointerSize, GuestAddress)) {
      return EOVERFLOW;
    }
    const std::string_view Variable = Environment[Index];
    if (!Variable.empty()) {
      std::memcpy(StackImage.data() + EnvironmentOffset + EnvironmentBackingOffset, Variable.data(), Variable.size());
    }
    EnvironmentBackingOffset += Variable.size() + 1;
  }
  if (!StoreGuestWord(EnvpOffset + Environment.size() * PointerSize, 0)) {
    return EOVERFLOW;
  }

  std::uint64_t GuestAuxvAddress {};
  std::uint64_t GuestPlatformAddress {};
  std::uint64_t GuestRandomAddress {};
  std::uint64_t GuestExecFNAddress {};
  if (!GuestAddressForOffset(AuxvOffset, GuestAuxvAddress) || !GuestAddressForOffset(PlatformOffset, GuestPlatformAddress) ||
      !GuestAddressForOffset(RandomOffset, GuestRandomAddress) || !GuestAddressForOffset(ExecFNOffset, GuestExecFNAddress)) {
    return EOVERFLOW;
  }

  std::memcpy(StackImage.data() + PlatformOffset, PlatformName.data(), PlatformName.size());
  if (!ExecuteFilename.empty()) {
    std::memcpy(StackImage.data() + ExecFNOffset, ExecuteFilename.data(), ExecuteFilename.size());
  }

  std::uint64_t AuxvIndex {};
  for (const WasmGuestAuxiliaryEntry& Entry : AuxiliaryEntries) {
    std::uint64_t Value = Entry.Value;
    switch (Entry.Type) {
    case AT_PLATFORM:
    case AT_BASE_PLATFORM: Value = GuestPlatformAddress; break;
    case AT_RANDOM: Value = GuestRandomAddress; break;
    case AT_EXECFN: Value = GuestExecFNAddress; break;
    default: break;
    }

    if (!GuestIs64Bit) {
      const bool IsGuestAddress = Entry.Type == 3 || Entry.Type == 7 || Entry.Type == 9 || Entry.Type == AT_PLATFORM ||
                                  Entry.Type == AT_BASE_PLATFORM || Entry.Type == AT_RANDOM ||
                                  Entry.Type == AT_EXECFN || Entry.Type == 32 || Entry.Type == 33;
      if (IsGuestAddress && Value > std::numeric_limits<std::uint32_t>::max()) {
        return EOVERFLOW;
      }
    }

    const std::uint64_t Offset = AuxvOffset + AuxvIndex * AuxvEntrySize;
    if (!StoreGuestWord(Offset, Entry.Type) || !StoreGuestWord(Offset + PointerSize, Value)) {
      return EOVERFLOW;
    }
    ++AuxvIndex;
  }

  std::array<std::uint64_t, 2> RandomWords {};
  const auto HostRandom = static_cast<std::uintptr_t>(::getauxval(AT_RANDOM));
  if (HostRandom != 0) {
    std::memcpy(RandomWords.data(), reinterpret_cast<const void*>(HostRandom), RandomSize);
  } else {
    auto* const RandomBytes = reinterpret_cast<std::uint8_t*>(RandomWords.data());
    std::size_t BytesRead {};
    while (BytesRead < RandomSize) {
      errno = 0;
      const ssize_t RandomResult = ::getrandom(RandomBytes + BytesRead, RandomSize - BytesRead, 0);
      if (RandomResult > 0) {
        if (static_cast<std::size_t>(RandomResult) > RandomSize - BytesRead) {
          return EIO;
        }
        BytesRead += static_cast<std::size_t>(RandomResult);
        continue;
      }
      if (RandomResult == -1 && errno == EINTR) {
        continue;
      }
      return RandomResult == 0 ? EIO : (errno != 0 ? errno : EIO);
    }
  }
  std::memcpy(StackImage.data() + RandomOffset, RandomWords.data(), RandomSize);

  {
    constexpr std::uint64_t MaxAddress = static_cast<std::uint64_t>(std::numeric_limits<std::uintptr_t>::max());
    if (GuestStackPointer == 0 || GuestStackPointer > MaxAddress || StackImage.size() > MaxAddress - GuestStackPointer) {
      return EFAULT;
    }
    FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
    const int CopyResult =
      Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestStackPointer)), StackImage.data(), StackImage.size());
    if (CopyResult != 0) {
      return CopyResult;
    }
  }

  Result = WasmGuestInitialStackState {.StackPointer = GuestStackPointer, .AuxvAddress = GuestAuxvAddress, .AuxvSize = AuxvSize};
  return 0;
}

int InitializeWasmGuestVSyscall(FEXCore::Core::CpuStateFrame* Frame, SyscallHandler* Handler, FEXCore::Core::InternalThreadState* Thread,
                                std::uint64_t GuestAddress) noexcept {
  if (Frame == nullptr || Handler == nullptr || Thread == nullptr || GuestAddress == 0 || (GuestAddress & PageMask) != 0) {
    return EINVAL;
  }
  if (GuestAddress > std::numeric_limits<std::uint64_t>::max() - PageSize) {
    return EOVERFLOW;
  }

  constexpr std::array<std::uint8_t, 3> VSyscallCode {0xcd, 0x80, 0xc3};
  auto Cleanup = [&] {
    Handler->GuestMunmap(Thread, reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), PageSize);
  };
  auto ErrorFromGuestSyscall = [](std::uint64_t Result) {
    if (!HasSyscallError(Result)) {
      return 0;
    }
    const auto Error = static_cast<std::int64_t>(Result);
    return static_cast<int>(-Error);
  };

  // Make the page explicitly writable before copying, then restore its guest
  // execution permissions. CopyToUser validates both address translation and
  // guest write permission; it never treats the guest VA as a host pointer.
  const std::uint64_t WritableResult =
    Handler->GuestMprotect(Thread, reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), PageSize, PROT_READ | PROT_WRITE);
  if (const int Error = ErrorFromGuestSyscall(WritableResult); Error != 0) {
    Cleanup();
    return Error;
  }

  {
    FEXCore::CPU::WasmGuestExecutionScope Scope {Frame};
    if (const int Error =
          Wasm64CopyToUser(reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), VSyscallCode.data(), VSyscallCode.size());
        Error != 0) {
      Cleanup();
      return Error;
    }
  }

  const std::uint64_t ExecutableResult =
    Handler->GuestMprotect(Thread, reinterpret_cast<void*>(static_cast<std::uintptr_t>(GuestAddress)), PageSize, PROT_READ | PROT_EXEC);
  if (const int Error = ErrorFromGuestSyscall(ExecutableResult); Error != 0) {
    Cleanup();
    return Error;
  }
  return 0;
}
} // namespace FEX::HLE
