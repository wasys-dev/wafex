// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/SharedMemoryAccess.h"

#include <cerrno>
#include <dlfcn.h>
#include <limits>
#include <new>

namespace FEXCore::CPU {
namespace {
  int CheckRange(uint64_t Offset, uint64_t Length, uint64_t Capacity) noexcept {
    if (Length > std::numeric_limits<uint64_t>::max() - Offset) {
      return -EOVERFLOW;
    }

    return Offset + Length <= Capacity ? 0 : -EFAULT;
  }

  bool IsAtomicWidth(uint32_t Width) noexcept {
    return Width == 1 || Width == 2 || Width == 4 || Width == 8;
  }

  uint64_t WidthMask(uint32_t Width) noexcept {
    return Width == 8 ? std::numeric_limits<uint64_t>::max() : (uint64_t {1} << (Width * 8)) - 1;
  }

  bool CloseHandle(void* Handle) noexcept {
    dlerror();
    if (dlclose(Handle) == 0) {
      return true;
    }
    dlerror();
    return false;
  }

  uint64_t PrimaryAddress(const void* Pointer) noexcept {
    return static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(Pointer));
  }

  static_assert(std::numeric_limits<std::uintptr_t>::digits <= std::numeric_limits<uint64_t>::digits,
                "the shared memory bridge ABI uses 64-bit pointer words");
} // namespace

WasmSharedMemoryAccess::WasmSharedMemoryAccess(void* Handle_, ReadFunction Read, WriteFunction Write,
                                               LoadU64Function LoadU64,
                                               CompareExchangeU64Function CompareExchangeU64,
                                               AtomicLoadFunction AtomicLoad,
                                               CompareExchangeAtomicFunction CompareExchangeAtomic,
                                               CapacityFunction Capacity) noexcept
  : Handle {Handle_}
  , ReadFunctionPtr {Read}
  , WriteFunctionPtr {Write}
  , LoadU64FunctionPtr {LoadU64}
  , CompareExchangeU64FunctionPtr {CompareExchangeU64}
  , AtomicLoadFunctionPtr {AtomicLoad}
  , CompareExchangeAtomicFunctionPtr {CompareExchangeAtomic}
  , CapacityFunctionPtr {Capacity} {}

WasmSharedMemoryAccess::~WasmSharedMemoryAccess() noexcept {
  if (Handle == nullptr) {
    return;
  }

  const int SavedErrno = errno;
  CloseHandle(Handle);
  errno = SavedErrno;
}

std::unique_ptr<WasmSharedMemoryAccess> WasmSharedMemoryAccess::Open(const char* Path) noexcept {
  if (Path == nullptr || Path[0] == '\0') {
    errno = EINVAL;
    return {};
  }

  errno = 0;
  dlerror();
  void* Handle = dlopen(Path, RTLD_NOW | RTLD_LOCAL);
  if (Handle == nullptr) {
    const int LoadError = errno;
    dlerror();
    errno = LoadError == 0 ? ENOENT : LoadError;
    return {};
  }

  auto FailBeforePublication = [Handle](int Error) noexcept -> std::unique_ptr<WasmSharedMemoryAccess> {
    errno = CloseHandle(Handle) ? Error : EIO;
    return {};
  };
  auto Lookup = [Handle](const char* Name) noexcept -> void* {
    dlerror();
    void* Address = dlsym(Handle, Name);
    const char* Error = dlerror();
    return Error == nullptr && Address != nullptr ? Address : nullptr;
  };

  void* ReadAddress = Lookup("fex_shared_read");
  void* WriteAddress = Lookup("fex_shared_write");
  void* LoadU64Address = Lookup("fex_shared_load_u64");
  void* CompareExchangeU64Address = Lookup("fex_shared_cmpxchg_u64");
  void* AtomicLoadAddress = Lookup("fex_shared_atomic_load");
  void* CompareExchangeAtomicAddress = Lookup("fex_shared_atomic_cmpxchg");
  void* CapacityAddress = Lookup("fex_shared_capacity");
  if (ReadAddress == nullptr || WriteAddress == nullptr || LoadU64Address == nullptr ||
      CompareExchangeU64Address == nullptr || CapacityAddress == nullptr) {
    return FailBeforePublication(ENOSYS);
  }

  auto* Access = new (std::nothrow) WasmSharedMemoryAccess(
    Handle, reinterpret_cast<ReadFunction>(ReadAddress), reinterpret_cast<WriteFunction>(WriteAddress),
    reinterpret_cast<LoadU64Function>(LoadU64Address),
    reinterpret_cast<CompareExchangeU64Function>(CompareExchangeU64Address),
    reinterpret_cast<AtomicLoadFunction>(AtomicLoadAddress),
    reinterpret_cast<CompareExchangeAtomicFunction>(CompareExchangeAtomicAddress),
    reinterpret_cast<CapacityFunction>(CapacityAddress));
  if (Access == nullptr) {
    return FailBeforePublication(ENOMEM);
  }

  return std::unique_ptr<WasmSharedMemoryAccess> {Access};
}

int WasmSharedMemoryAccess::Read(uint64_t SharedOffset, std::span<std::byte> Out) const noexcept {
  if (!Out.empty() && Out.data() == nullptr) {
    return -EFAULT;
  }
  uint64_t Length = static_cast<uint64_t>(Out.size());
  const int RangeError = CheckRange(SharedOffset, Length, Capacity());
  if (RangeError != 0) {
    return RangeError;
  }
  if (Length == 0) {
    return 0;
  }

  ReadFunctionPtr(PrimaryAddress(Out.data()), SharedOffset, Length);
  return 0;
}

int WasmSharedMemoryAccess::Write(uint64_t SharedOffset, std::span<const std::byte> In) const noexcept {
  if (!In.empty() && In.data() == nullptr) {
    return -EFAULT;
  }
  uint64_t Length = static_cast<uint64_t>(In.size());
  const int RangeError = CheckRange(SharedOffset, Length, Capacity());
  if (RangeError != 0) {
    return RangeError;
  }
  if (Length == 0) {
    return 0;
  }

  WriteFunctionPtr(SharedOffset, PrimaryAddress(In.data()), Length);
  return 0;
}

int WasmSharedMemoryAccess::LoadU64(uint64_t Address, uint64_t& Value) const noexcept {
  if (Address % sizeof(uint64_t) != 0) {
    return -EINVAL;
  }
  const int RangeError = CheckRange(Address, sizeof(uint64_t), Capacity());
  if (RangeError != 0) {
    return RangeError;
  }

  Value = LoadU64FunctionPtr(Address);
  return 0;
}

int WasmSharedMemoryAccess::CompareExchangeU64(uint64_t Address, uint64_t Expected, uint64_t Replacement,
                                               uint64_t& Previous) const noexcept {
  if (Address % sizeof(uint64_t) != 0) {
    return -EINVAL;
  }
  const int RangeError = CheckRange(Address, sizeof(uint64_t), Capacity());
  if (RangeError != 0) {
    return RangeError;
  }

  Previous = CompareExchangeU64FunctionPtr(Address, Expected, Replacement);
  return 0;
}

int WasmSharedMemoryAccess::LoadAtomic(uint64_t Address, uint32_t Width, uint64_t& Value) const noexcept {
  if (!IsAtomicWidth(Width) || Address % Width != 0) {
    return -EINVAL;
  }
  const int RangeError = CheckRange(Address, Width, Capacity());
  if (RangeError != 0) {
    return RangeError;
  }

  uint64_t Loaded {};
  if (AtomicLoadFunctionPtr != nullptr) {
    Loaded = AtomicLoadFunctionPtr(Address, Width);
  } else if (Width == sizeof(uint64_t)) {
    const int Result = LoadU64(Address, Loaded);
    if (Result != 0) {
      return Result;
    }
  } else {
    return -EOPNOTSUPP;
  }

  Value = Loaded & WidthMask(Width);
  return 0;
}

int WasmSharedMemoryAccess::CompareExchangeAtomic(uint64_t Address, uint32_t Width, uint64_t Expected,
                                                   uint64_t Replacement, uint64_t& Previous) const noexcept {
  if (!IsAtomicWidth(Width) || Address % Width != 0) {
    return -EINVAL;
  }
  const int RangeError = CheckRange(Address, Width, Capacity());
  if (RangeError != 0) {
    return RangeError;
  }

  const uint64_t Mask = WidthMask(Width);
  uint64_t Observed {};
  if (CompareExchangeAtomicFunctionPtr != nullptr) {
    Observed = CompareExchangeAtomicFunctionPtr(Address, Width, Expected & Mask, Replacement & Mask);
  } else if (Width == sizeof(uint64_t)) {
    const int Result = CompareExchangeU64(Address, Expected, Replacement, Observed);
    if (Result != 0) {
      return Result;
    }
  } else {
    return -EOPNOTSUPP;
  }

  Previous = Observed & Mask;
  return 0;
}

uint64_t WasmSharedMemoryAccess::Capacity() const noexcept {
  return CapacityFunctionPtr();
}

} // namespace FEXCore::CPU
