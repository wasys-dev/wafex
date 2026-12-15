// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <vector>

#if !defined(FEX_DEFAULT_VISIBILITY)
#define FEX_DEFAULT_VISIBILITY __attribute__((visibility("default")))
#endif

namespace FEX::HLE {

struct WasmThreadPoolConfig {
  static constexpr size_t kDefaultMaxIdleWorkers = 4;

  using ThreadFn = void* (*)(void*);
  using PivotInvokeFn = void* (*)(void* Arg, ThreadFn Func, void* PivotStackBase, size_t PivotStackSize);
  using ResetTlsFn = void (*)();
  using FinalizeWorkerFn = void (*)();
  using FlushSigMaskFn = void (*)();
  using NoteSigMaskFn = void (*)(uint64_t Mask);
  using InvalidateSigMaskFn = void (*)();

  size_t PivotStackSize {0};
  size_t MaxIdleWorkers {kDefaultMaxIdleWorkers};
  PivotInvokeFn PivotInvoke {nullptr};
  ResetTlsFn ResetTls {nullptr};
  FinalizeWorkerFn FinalizeWorker {nullptr};
  FlushSigMaskFn FlushSigMask {nullptr};
  NoteSigMaskFn NoteSigMask {nullptr};
  InvalidateSigMaskFn InvalidateSigMask {nullptr};
};

class WasmThreadPoolCore final {
public:
  static constexpr size_t kMaxIdleWorkers = WasmThreadPoolConfig::kDefaultMaxIdleWorkers;

  using ThreadFn = WasmThreadPoolConfig::ThreadFn;
  using PivotInvokeFn = WasmThreadPoolConfig::PivotInvokeFn;
  using ResetTlsFn = WasmThreadPoolConfig::ResetTlsFn;
  using FinalizeWorkerFn = WasmThreadPoolConfig::FinalizeWorkerFn;
  using FlushSigMaskFn = WasmThreadPoolConfig::FlushSigMaskFn;
  using NoteSigMaskFn = WasmThreadPoolConfig::NoteSigMaskFn;
  using InvalidateSigMaskFn = WasmThreadPoolConfig::InvalidateSigMaskFn;
  using Config = WasmThreadPoolConfig;

  struct TaskState {
    ThreadFn Func {nullptr};
    void* Arg {nullptr};
    uint64_t InitialSignalMask {0};
    bool HasThreadName {false};
    char ThreadName[16] {};

    std::mutex Mutex;
    std::condition_variable CV;
    void* ReturnValue {nullptr};
    bool Done {false};
    bool Detached {false};
  };

  class Handle final {
  public:
    explicit Handle(std::shared_ptr<TaskState> Task) noexcept : Task {std::move(Task)} {}

    bool joinable() noexcept;
    bool join(void** ret) noexcept;
    bool detach() noexcept;
    bool IsSelf() const noexcept;

  private:
    std::shared_ptr<TaskState> Task;
  };

  explicit WasmThreadPoolCore(Config Cfg = {}) noexcept;
  ~WasmThreadPoolCore();

  WasmThreadPoolCore(const WasmThreadPoolCore&) = delete;
  WasmThreadPoolCore& operator=(const WasmThreadPoolCore&) = delete;

  std::unique_ptr<Handle> Create(ThreadFn Func, void* Arg, bool BlockAllSignals, const char* ThreadName) noexcept;

  bool IsIdleHostTID(int32_t TID) const noexcept;
  static bool IsCurrentThreadPooledWorker() noexcept;

  void Drain(bool Permanent, bool WaitForAllLive) noexcept;
  void CleanupAfterForkInChild() noexcept;

  uint64_t GetReuseCount() const noexcept {
    return ReuseCount.load(std::memory_order_acquire);
  }
  size_t GetIdleCount() const noexcept;
  uint32_t GetLiveCount() const noexcept {
    return LiveWorkers.load(std::memory_order_acquire);
  }

private:
  struct WorkerSlot {
    WasmThreadPoolCore* Pool {nullptr};
    pthread_t HostPThread {};
    void* PivotStack {nullptr};
    size_t PivotStackSize {0};
    std::atomic<int32_t> HostTID {0};
    std::atomic<bool> Exited {false};

    std::mutex Mutex;
    std::condition_variable CV;
    std::shared_ptr<TaskState> PendingTask;
    bool StopRequested {false};
  };

  static void* WorkerMain(void* Opaque);
  void ReapFinishedWorkers() noexcept;
  void RemoveIdleTIDLocked(int32_t TID) noexcept;
  void AddIdleTIDLocked(int32_t TID) noexcept;

  Config Cfg;
  mutable std::mutex PoolMutex;
  std::vector<WorkerSlot*> IdleWorkers;
  std::vector<WorkerSlot*> RetiringWorkers;
  bool Draining {false};

  std::array<std::atomic<int32_t>, kMaxIdleWorkers> IdleTIDSlots {};
  std::atomic<uint32_t> IdleTIDCount {0};
  std::atomic<uint32_t> LiveWorkers {0};
  std::atomic<uint64_t> ReuseCount {0};
};

} // namespace FEX::HLE

extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmInstallThreadPool() noexcept;
extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmShutdownThreadPool() noexcept;
extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmDrainThreadPoolForFork() noexcept;
extern "C" FEX_DEFAULT_VISIBILITY bool FEXWasmIsIdlePooledHostTID(std::int32_t TID) noexcept;
extern "C" FEX_DEFAULT_VISIBILITY bool FEXWasmIsCurrentThreadPooledWorker() noexcept;
