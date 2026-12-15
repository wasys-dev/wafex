// SPDX-License-Identifier: MIT
#include "LinuxSyscalls/SignalDelegator.h"
#include "LinuxSyscalls/ThreadManager.h"
#include "FEXWasm/WasmThreadPool.h"

#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace FEX::HLE {
void FEXWasmNoteAppliedHostSignalMask(uint64_t Mask) noexcept;
void FEXWasmInvalidateHostSignalMaskCache() noexcept;

namespace {
  static_assert(sizeof(long) == sizeof(void*), "Wasm signal TLS requires word-sized syscall pointer arguments");
  static_assert(sizeof(ThreadStateObject*) == sizeof(uint64_t), "Wasm signal TLS prefix requires a 64-bit thread pointer");

  class ScopedHostSignalMask final {
  public:
    ScopedHostSignalMask() {
      const uint64_t BlockAllSignals = ~uint64_t {0};
      errno = 0;
      const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&BlockAllSignals)),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&OriginalMask)), 8L, 0L, 0L);
      if (Result == -1) {
        const int Error = errno;
        ERROR_AND_DIE_FMT("Failed to block signals during Wasm signal TLS transition: errno={} ({})", Error, std::strerror(Error));
      }
      FEXWasmInvalidateHostSignalMaskCache();
    }

    ScopedHostSignalMask(const ScopedHostSignalMask&) = delete;
    ScopedHostSignalMask& operator=(const ScopedHostSignalMask&) = delete;

    ~ScopedHostSignalMask() {
      errno = 0;
      const long Result = ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
                                    static_cast<long>(reinterpret_cast<uintptr_t>(&OriginalMask)), 0L, 8L, 0L, 0L);
      if (Result == -1) {
        const int Error = errno;
        ERROR_AND_DIE_FMT("Failed to restore signal mask after Wasm signal TLS transition: errno={} ({})", Error,
                          std::strerror(Error));
      }
      FEXWasmNoteAppliedHostSignalMask(OriginalMask);
    }

    uint64_t OriginalMaskValue() const { return OriginalMask; }

  private:
    uint64_t OriginalMask {};
  };

  size_t ComputeAltStackSize() {
    const uint64_t BaseSize = static_cast<uint64_t>(SIGSTKSZ);
    if (BaseSize == 0 || BaseSize > std::numeric_limits<size_t>::max() / 16) {
      ERROR_AND_DIE_FMT("Invalid host SIGSTKSZ for Wasm signal altstack: {}", BaseSize);
    }
    const size_t AltStackSize = static_cast<size_t>(BaseSize * 16);
    const uint64_t MinimumStackSize = static_cast<uint64_t>(MINSIGSTKSZ);
    if (AltStackSize <= sizeof(ThreadStateObject*) || MinimumStackSize == 0 ||
        AltStackSize - sizeof(ThreadStateObject*) < MinimumStackSize) {
      ERROR_AND_DIE_FMT("Host Wasm signal altstack size {} is below MINSIGSTKSZ {}", AltStackSize, MinimumStackSize);
    }
    return AltStackSize;
  }

  size_t GetAltStackSize() {
    static const size_t CachedAltStackSize = ComputeAltStackSize();
    return CachedAltStackSize;
  }

  thread_local void* PooledWorkerAltStack {nullptr};

  void* AllocateFreshAltStack(size_t AltStackSize) {
  errno = 0;
  void* Mapping = FEXCore::Allocator::mmap(nullptr, AltStackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return Mapping;
  }

  int UnmapAndUninstallTLS(FEX::HLE::ThreadStateObject* Thread, void* Mapping, size_t Size) {
    int UnmapError = 0;
    if (Mapping != nullptr && Mapping != MAP_FAILED) {
      errno = 0;
      if (FEXCore::Allocator::munmap(Mapping, Size) != 0) {
        UnmapError = errno;
      }
    }
    FEXCore::Allocator::UninstallTLSData(Thread->Thread);
    return UnmapError;
  }
} // namespace

void SignalDelegator::RegisterTLSState(FEX::HLE::ThreadStateObject* Thread) {
  if (Thread == nullptr || Thread->Thread == nullptr) {
    ERROR_AND_DIE_FMT("Cannot register Wasm signal TLS without a thread state");
  }
  if (Thread->SignalInfo.AltStackPtr != nullptr || Thread->SignalInfo.Delegator != nullptr) {
    ERROR_AND_DIE_FMT("Wasm signal TLS is already registered for this thread");
  }

  ScopedHostSignalMask SignalMask;
  const size_t AltStackSize = GetAltStackSize();
  FEXCore::Allocator::RegisterTLSData(Thread->Thread);

  // Reserve before installing the OS altstack. If reserve throws, discard the
  // allocator TLS registration while the scope guard still blocks signals.
  try {
    Thread->SignalInfo.DeferredSignalFrames.reserve(8);
  } catch (...) {
    FEXCore::Allocator::UninstallTLSData(Thread->Thread);
    throw;
  }

  void* Mapping = nullptr;
  bool ReusedPooledAltStack = false;
  if (FEXWasmIsCurrentThreadPooledWorker() && PooledWorkerAltStack != nullptr) {
    Mapping = PooledWorkerAltStack;
    PooledWorkerAltStack = nullptr;
    ReusedPooledAltStack = true;
  } else {
    Mapping = AllocateFreshAltStack(AltStackSize);
  }
  if (Mapping == MAP_FAILED || Mapping == nullptr) {
    const int Error = errno;
    FEXCore::Allocator::UninstallTLSData(Thread->Thread);
    ERROR_AND_DIE_FMT("Couldn't allocate Wasm host signal altstack of {} bytes: errno={} ({})", AltStackSize, Error,
                      std::strerror(Error));
  }

  const uintptr_t BaseAddress = reinterpret_cast<uintptr_t>(Mapping);
  if (BaseAddress > std::numeric_limits<uintptr_t>::max() - AltStackSize) {
    const int UnmapError = UnmapAndUninstallTLS(Thread, Mapping, AltStackSize);
    if (UnmapError != 0) {
      ERROR_AND_DIE_FMT("Wasm altstack address overflow and cleanup munmap failed: errno={}", UnmapError);
    }
    ERROR_AND_DIE_FMT("Wasm host signal altstack address range overflows uintptr_t");
  }

  if (!ReusedPooledAltStack) {
    FEXCore::Allocator::VirtualName("FEXMem_Misc", Mapping, AltStackSize);
  }
  // Wasm is NOMMU: keep the allocation genuinely writable instead of
  // claiming a mprotect guard page that the runtime cannot provide.
  std::memcpy(Mapping, &Thread, sizeof(Thread));

  stack_t AltStack {};
  AltStack.ss_sp = reinterpret_cast<void*>(BaseAddress + sizeof(ThreadStateObject*));
  AltStack.ss_size = AltStackSize - sizeof(ThreadStateObject*);
  AltStack.ss_flags = 0;
  errno = 0;
  if (::sigaltstack(&AltStack, nullptr) == -1) {
    const int Error = errno;
    const int UnmapError = UnmapAndUninstallTLS(Thread, Mapping, AltStackSize);
    if (UnmapError != 0) {
      ERROR_AND_DIE_FMT("Failed to install Wasm host signal altstack (errno={}); cleanup munmap failed (errno={})", Error,
                        UnmapError);
    }
    ERROR_AND_DIE_FMT("Failed to install Wasm host signal altstack: errno={} ({})", Error, std::strerror(Error));
  }

  // Publish the fully installed state only after the allocation and OS
  // registration both succeeded. The first word remains the signal lookup ABI.
  Thread->SignalInfo.AltStackPtr = Mapping;
  Thread->SignalInfo.Delegator = this;
  Thread->SignalInfo.CurrentSignalMask.Val = SignalMask.OriginalMaskValue();
}

void SignalDelegator::UninstallTLSState(FEX::HLE::ThreadStateObject* Thread) {
  if (Thread == nullptr || Thread->Thread == nullptr || Thread->SignalInfo.AltStackPtr == nullptr || Thread->SignalInfo.Delegator != this) {
    ERROR_AND_DIE_FMT("Cannot uninstall Wasm signal TLS that is not registered for this thread");
  }

  ScopedHostSignalMask SignalMask;
  stack_t DisabledAltStack {};
  DisabledAltStack.ss_flags = SS_DISABLE;
  errno = 0;
  if (::sigaltstack(&DisabledAltStack, nullptr) == -1) {
    const int Error = errno;
    // In particular, EPERM means the current thread is executing on this
    // altstack. Keep both its mapping and allocator TLS alive and fail loudly.
    ERROR_AND_DIE_FMT("Failed to disable Wasm host signal altstack before teardown: errno={} ({})", Error,
                      std::strerror(Error));
  }

  void* Mapping = Thread->SignalInfo.AltStackPtr;
  ThreadStateObject* NullThread = nullptr;
  std::memcpy(Mapping, &NullThread, sizeof(NullThread));
  if (FEXWasmIsCurrentThreadPooledWorker() && PooledWorkerAltStack == nullptr) {
    PooledWorkerAltStack = Mapping;
  } else {
    errno = 0;
    if (FEXCore::Allocator::munmap(Mapping, GetAltStackSize()) != 0) {
      const int Error = errno;
      ERROR_AND_DIE_FMT("Failed to unmap disabled Wasm host signal altstack: errno={} ({})", Error, std::strerror(Error));
    }
  }

  Thread->SignalInfo.AltStackPtr = nullptr;
  Thread->SignalInfo.Delegator = nullptr;
  FEXCore::Allocator::UninstallTLSData(Thread->Thread);
}
} // namespace FEX::HLE

extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmReleasePooledAltStack() noexcept {
  void* Mapping = FEX::HLE::PooledWorkerAltStack;
  if (Mapping != nullptr) {
    FEX::HLE::PooledWorkerAltStack = nullptr;
    (void)FEXCore::Allocator::munmap(Mapping, FEX::HLE::GetAltStackSize());
  }
}
