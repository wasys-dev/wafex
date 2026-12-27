// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/WasmThreadPool.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <utility>

#if defined(ARCHITECTURE_wasm64)
#include "Tools/LinuxEmulation/Stack.h"
#include "LinuxSyscalls/ThreadManager.h"
#include "LinuxSyscalls/Utils/Threads.h"

#include <FEXCore/Utils/AllocatorHooks.h>
#include <FEXCore/Utils/Threads.h>
#include <FEXCore/fextl/memory.h>
#include <FEXHeaderUtils/Syscalls.h>
#include <sys/resource.h>
#endif

namespace FEX::HLE {
namespace {
thread_local const WasmThreadPoolCore::TaskState* CurrentTaskState {nullptr};
thread_local void* CurrentWorkerSlot {nullptr};

uint64_t GetCurrentHostSignalMask() noexcept {
  uint64_t Mask = 0;
  ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK), 0L,
            static_cast<long>(reinterpret_cast<uintptr_t>(&Mask)), 8L, 0L, 0L);
  return Mask;
}

void SetCurrentHostSignalMask(uint64_t Mask) noexcept {
  ::syscall(static_cast<long>(SYS_rt_sigprocmask), static_cast<long>(SIG_SETMASK),
            static_cast<long>(reinterpret_cast<uintptr_t>(&Mask)), 0L, 8L, 0L, 0L);
}

void CopyThreadName(char (&Dst)[16], const char* Src, bool& HasName) noexcept {
  if (Src == nullptr || Src[0] == '\0') {
    HasName = false;
    Dst[0] = '\0';
    return;
  }
  HasName = true;
  std::strncpy(Dst, Src, sizeof(Dst) - 1);
  Dst[sizeof(Dst) - 1] = '\0';
}

int PThreadCreateWithRetry(pthread_t* Thread, const pthread_attr_t* Attr, void* (*StartRoutine)(void*), void* Arg) noexcept {
  int CreateResult = ::pthread_create(Thread, Attr, StartRoutine, Arg);
#if defined(ARCHITECTURE_wasm64)
  for (int Retry = 0; CreateResult == EAGAIN && Retry < 200; ++Retry) {
    ::sched_yield();
    struct timespec Pause {0, 1000000L};
    ::nanosleep(&Pause, nullptr);
    CreateResult = ::pthread_create(Thread, Attr, StartRoutine, Arg);
  }
#endif
  return CreateResult;
}
} // namespace

bool WasmThreadPoolCore::Handle::joinable() noexcept {
  if (!Task) {
    return false;
  }
  std::lock_guard<std::mutex> Lock(Task->Mutex);
  return !Task->Detached;
}

bool WasmThreadPoolCore::Handle::join(void** ret) noexcept {
  if (!Task || IsSelf()) {
    return false;
  }
  std::unique_lock<std::mutex> Lock(Task->Mutex);
  if (Task->Detached) {
    return false;
  }
  Task->CV.wait(Lock, [&] { return Task->Done; });
  Task->Detached = true;
  if (ret != nullptr) {
    *ret = Task->ReturnValue;
  }
  return true;
}

bool WasmThreadPoolCore::Handle::detach() noexcept {
  if (!Task) {
    return false;
  }
  std::lock_guard<std::mutex> Lock(Task->Mutex);
  if (Task->Detached) {
    return false;
  }
  Task->Detached = true;
  return true;
}

bool WasmThreadPoolCore::Handle::IsSelf() const noexcept {
  return Task != nullptr && CurrentTaskState == Task.get();
}

WasmThreadPoolCore::WasmThreadPoolCore(Config Cfg) noexcept : Cfg {Cfg} {
  this->Cfg.MaxIdleWorkers = std::min(this->Cfg.MaxIdleWorkers, kMaxIdleWorkers);
}

WasmThreadPoolCore::~WasmThreadPoolCore() {
  Drain(true, false);
}

void WasmThreadPoolCore::RemoveIdleTIDLocked(int32_t TID) noexcept {
  if (TID <= 0) {
    return;
  }
  for (auto& Slot : IdleTIDSlots) {
    if (Slot.load(std::memory_order_relaxed) == TID) {
      Slot.store(0, std::memory_order_release);
      IdleTIDCount.fetch_sub(1, std::memory_order_acq_rel);
      return;
    }
  }
}

void WasmThreadPoolCore::AddIdleTIDLocked(int32_t TID) noexcept {
  if (TID <= 0) {
    return;
  }
  for (auto& Slot : IdleTIDSlots) {
    if (Slot.load(std::memory_order_relaxed) == 0) {
      Slot.store(TID, std::memory_order_release);
      IdleTIDCount.fetch_add(1, std::memory_order_acq_rel);
      return;
    }
  }
}

void WasmThreadPoolCore::ReapFinishedWorkers() noexcept {
  std::vector<WorkerSlot*> ToJoin;
  {
    std::lock_guard<std::mutex> Lock(PoolMutex);
    for (auto It = RetiringWorkers.begin(); It != RetiringWorkers.end();) {
      WorkerSlot* Worker = *It;
      if (Worker->Exited.load(std::memory_order_acquire)) {
        ToJoin.push_back(Worker);
        It = RetiringWorkers.erase(It);
      } else {
        ++It;
      }
    }
  }
  for (WorkerSlot* Worker : ToJoin) {
    ::pthread_join(Worker->HostPThread, nullptr);
    delete Worker;
  }
}

void* WasmThreadPoolCore::WorkerMain(void* Opaque) {
  auto* Worker = static_cast<WorkerSlot*>(Opaque);
  auto* Pool = Worker->Pool;
  CurrentWorkerSlot = Worker;
  Worker->HostTID.store(static_cast<int32_t>(::syscall(static_cast<long>(SYS_gettid))), std::memory_order_release);

  for (;;) {
    std::shared_ptr<TaskState> Task;
    {
      std::unique_lock<std::mutex> Lock(Worker->Mutex);
      Worker->CV.wait(Lock, [&] { return Worker->PendingTask != nullptr || Worker->StopRequested; });
      if (Worker->PendingTask == nullptr && Worker->StopRequested) {
        break;
      }
      Task = std::move(Worker->PendingTask);
    }

    if (Task->HasThreadName) {
      ::pthread_setname_np(::pthread_self(), Task->ThreadName);
    }
    errno = 0;
    SetCurrentHostSignalMask(Task->InitialSignalMask);
    if (Pool->Cfg.NoteSigMask != nullptr) {
      Pool->Cfg.NoteSigMask(Task->InitialSignalMask);
    }

    CurrentTaskState = Task.get();
    void* Ret = nullptr;
    if (Pool->Cfg.PivotInvoke != nullptr) {
      Ret = Pool->Cfg.PivotInvoke(Task->Arg, Task->Func, Worker->PivotStack, Worker->PivotStackSize);
    } else {
      Ret = Task->Func(Task->Arg);
    }
    CurrentTaskState = nullptr;

    SetCurrentHostSignalMask(~uint64_t {0});
    if (Pool->Cfg.InvalidateSigMask != nullptr) {
      Pool->Cfg.InvalidateSigMask();
    }
    if (Pool->Cfg.ResetTls != nullptr) {
      Pool->Cfg.ResetTls();
    }

    {
      std::lock_guard<std::mutex> Lock(Task->Mutex);
      Task->ReturnValue = Ret;
      Task->Done = true;
    }
    Task->CV.notify_all();
    Task.reset();

    bool KeepIdle = false;
    {
      std::lock_guard<std::mutex> Lock(Pool->PoolMutex);
      if (!Pool->Draining && !Worker->StopRequested && Pool->IdleWorkers.size() < Pool->Cfg.MaxIdleWorkers) {
        Pool->AddIdleTIDLocked(Worker->HostTID.load(std::memory_order_relaxed));
        Pool->IdleWorkers.push_back(Worker);
        KeepIdle = true;
      } else {
        Pool->RetiringWorkers.push_back(Worker);
      }
    }
    if (!KeepIdle) {
      break;
    }
  }

  if (Pool->Cfg.FinalizeWorker != nullptr) {
    Pool->Cfg.FinalizeWorker();
  }
  if (Worker->PivotStack != nullptr) {
    ::munmap(Worker->PivotStack, Worker->PivotStackSize);
    Worker->PivotStack = nullptr;
  }
  CurrentWorkerSlot = nullptr;
  Worker->Exited.store(true, std::memory_order_release);
  Pool->LiveWorkers.fetch_sub(1, std::memory_order_acq_rel);
  return nullptr;
}

std::unique_ptr<WasmThreadPoolCore::Handle>
WasmThreadPoolCore::Create(ThreadFn Func, void* Arg, bool BlockAllSignals, const char* ThreadName) noexcept {
  if (Func == nullptr) {
    return nullptr;
  }

  ReapFinishedWorkers();

  uint64_t InitialSignalMask = ~uint64_t {0};
  if (!BlockAllSignals) {
    if (Cfg.FlushSigMask != nullptr) {
      Cfg.FlushSigMask();
    }
    InitialSignalMask = GetCurrentHostSignalMask();
  }

  auto Task = std::make_shared<TaskState>();
  Task->Func = Func;
  Task->Arg = Arg;
  Task->InitialSignalMask = InitialSignalMask;
  CopyThreadName(Task->ThreadName, ThreadName, Task->HasThreadName);

  WorkerSlot* ReusedWorker = nullptr;
  {
    std::lock_guard<std::mutex> Lock(PoolMutex);
    if (!Draining && !IdleWorkers.empty()) {
      ReusedWorker = IdleWorkers.back();
      IdleWorkers.pop_back();
      RemoveIdleTIDLocked(ReusedWorker->HostTID.load(std::memory_order_relaxed));
    }
  }

  if (ReusedWorker != nullptr) {
    {
      std::lock_guard<std::mutex> Lock(ReusedWorker->Mutex);
      ReusedWorker->PendingTask = Task;
    }
    ReusedWorker->CV.notify_one();
    ReuseCount.fetch_add(1, std::memory_order_relaxed);
    return std::make_unique<Handle>(std::move(Task));
  }

  void* PivotStack = nullptr;
  if (Cfg.PivotStackSize > 0) {
    PivotStack = ::mmap(nullptr, Cfg.PivotStackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (PivotStack == MAP_FAILED) {
      return nullptr;
    }
  }

  auto* Worker = new WorkerSlot();
  Worker->Pool = this;
  Worker->PivotStack = PivotStack;
  Worker->PivotStackSize = Cfg.PivotStackSize;
  Worker->PendingTask = Task;

  LiveWorkers.fetch_add(1, std::memory_order_acq_rel);

  pthread_attr_t Attr {};
  ::pthread_attr_init(&Attr);
  if (Cfg.PivotStackSize > 0) {
    ::pthread_attr_setstacksize(&Attr, PTHREAD_STACK_MIN);
  }

  const uint64_t SavedMask = GetCurrentHostSignalMask();
  SetCurrentHostSignalMask(~uint64_t {0});
  if (Cfg.InvalidateSigMask != nullptr) {
    Cfg.InvalidateSigMask();
  }

  const int CreateResult = PThreadCreateWithRetry(&Worker->HostPThread, &Attr, WorkerMain, Worker);

  SetCurrentHostSignalMask(SavedMask);
  if (Cfg.NoteSigMask != nullptr) {
    Cfg.NoteSigMask(SavedMask);
  }
  ::pthread_attr_destroy(&Attr);

  if (CreateResult != 0) {
    LiveWorkers.fetch_sub(1, std::memory_order_acq_rel);
    if (PivotStack != nullptr) {
      ::munmap(PivotStack, Cfg.PivotStackSize);
    }
    delete Worker;
    errno = CreateResult;
    return nullptr;
  }

  return std::make_unique<Handle>(std::move(Task));
}

bool WasmThreadPoolCore::IsIdleHostTID(int32_t TID) const noexcept {
  if (TID <= 0 || IdleTIDCount.load(std::memory_order_acquire) == 0) {
    return false;
  }
  for (const auto& Slot : IdleTIDSlots) {
    if (Slot.load(std::memory_order_acquire) == TID) {
      return true;
    }
  }
  return false;
}

bool WasmThreadPoolCore::IsCurrentThreadPooledWorker() noexcept {
  return CurrentWorkerSlot != nullptr;
}

void WasmThreadPoolCore::Drain(bool Permanent, bool WaitForAllLive) noexcept {
  {
    std::lock_guard<std::mutex> Lock(PoolMutex);
    Draining = true;
  }

  constexpr int kMaxWaitIterations = 2000;
  for (int Iter = 0;; ++Iter) {
    std::vector<WorkerSlot*> ToStop;
    std::vector<WorkerSlot*> ToJoin;
    {
      std::lock_guard<std::mutex> Lock(PoolMutex);
      ToStop.swap(IdleWorkers);
      for (auto& Slot : IdleTIDSlots) {
        Slot.store(0, std::memory_order_release);
      }
      IdleTIDCount.store(0, std::memory_order_release);
      ToJoin.swap(RetiringWorkers);
    }

    for (WorkerSlot* Worker : ToStop) {
      {
        std::lock_guard<std::mutex> Lock(Worker->Mutex);
        Worker->StopRequested = true;
      }
      Worker->CV.notify_one();
    }

    for (WorkerSlot* Worker : ToStop) {
      ::pthread_join(Worker->HostPThread, nullptr);
      delete Worker;
    }
    for (WorkerSlot* Worker : ToJoin) {
      ::pthread_join(Worker->HostPThread, nullptr);
      delete Worker;
    }

    if (!WaitForAllLive || Iter >= kMaxWaitIterations) {
      break;
    }
    if (LiveWorkers.load(std::memory_order_acquire) == 0) {
      std::lock_guard<std::mutex> Lock(PoolMutex);
      if (IdleWorkers.empty() && RetiringWorkers.empty()) {
        break;
      }
    }
    ::sched_yield();
    struct timespec Pause {0, 100000L};
    ::nanosleep(&Pause, nullptr);
  }

  if (!Permanent) {
    std::lock_guard<std::mutex> Lock(PoolMutex);
    Draining = false;
  }
}

void WasmThreadPoolCore::CleanupAfterForkInChild() noexcept {
  IdleWorkers.clear();
  RetiringWorkers.clear();
  for (auto& Slot : IdleTIDSlots) {
    Slot.store(0, std::memory_order_relaxed);
  }
  IdleTIDCount.store(0, std::memory_order_relaxed);
  LiveWorkers.store(0, std::memory_order_relaxed);
  Draining = false;
}

size_t WasmThreadPoolCore::GetIdleCount() const noexcept {
  std::lock_guard<std::mutex> Lock(PoolMutex);
  return IdleWorkers.size();
}

} // namespace FEX::HLE

#if defined(ARCHITECTURE_wasm64)
extern "C" void WafexResetMemoryThreadState() noexcept;
extern "C" void WafexResetSUDThreadState() noexcept;
extern "C" void WafexResetSignalDeliveryThreadState() noexcept;
extern "C" void WafexResetDispatcherThreadState() noexcept;
extern "C" void WafexDestroyWorkerCodeCache() noexcept;
extern "C" void WafexReleasePooledAltStack() noexcept;

namespace FEX::HLE {
void WafexFlushDeferredHostSignalMask();
void WafexNoteAppliedHostSignalMask(uint64_t Mask) noexcept;
void WafexInvalidateHostSignalMaskCache() noexcept;

namespace {
void* WasmPivotInvoke(void* Arg, WasmThreadPoolCore::ThreadFn Func, void* PivotStackBase, size_t PivotStackSize) {
  const uint64_t StackTop = reinterpret_cast<uint64_t>(PivotStackBase) + PivotStackSize;
  return WafexStackPivotAndCall(Arg, Func, StackTop);
}

void WasmResetAllTls() {
  WafexResetMemoryThreadState();
  WafexResetSUDThreadState();
  WafexResetSignalDeliveryThreadState();
  WafexResetDispatcherThreadState();
}

void WasmFinalizeWorker() {
  WafexReleasePooledAltStack();
  WafexDestroyWorkerCodeCache();
  FEXCore::Allocator::FinalizeThread();
}

void WasmFlushSigMask() {
  WafexFlushDeferredHostSignalMask();
}

void WasmNoteSigMask(uint64_t Mask) {
  WafexNoteAppliedHostSignalMask(Mask);
}

void WasmInvalidateSigMask() {
  WafexInvalidateHostSignalMaskCache();
}

WasmThreadPoolCore& GetGlobalThreadPool() {
  static WasmThreadPoolCore Pool({
    .PivotStackSize = FEX::LinuxEmulation::Threads::STACK_SIZE,
    .MaxIdleWorkers = WasmThreadPoolCore::kMaxIdleWorkers,
    .PivotInvoke = WasmPivotInvoke,
    .ResetTls = WasmResetAllTls,
    .FinalizeWorker = WasmFinalizeWorker,
    .FlushSigMask = WasmFlushSigMask,
    .NoteSigMask = WasmNoteSigMask,
    .InvalidateSigMask = WasmInvalidateSigMask,
  });
  return Pool;
}

class PooledFEXThread final : public FEXCore::Threads::Thread {
public:
  explicit PooledFEXThread(std::unique_ptr<WasmThreadPoolCore::Handle> Handle) noexcept
    : Handle {std::move(Handle)} {}

  bool joinable() override {
    return Handle != nullptr && Handle->joinable();
  }

  bool join(void** ret) override {
    return Handle != nullptr && Handle->join(ret);
  }

  bool detach() override {
    return Handle != nullptr && Handle->detach();
  }

  bool IsSelf() override {
    return Handle != nullptr && Handle->IsSelf();
  }

private:
  std::unique_ptr<WasmThreadPoolCore::Handle> Handle;
};

class DirectFEXThread final : public FEXCore::Threads::Thread {
public:
  DirectFEXThread(FEXCore::Threads::ThreadFunc Func, void* Arg, FEXCore::Threads::Flags Flags, const char* ThreadName)
    : UserFunc {Func}
    , UserArg {Arg}
    , Flags {Flags} {
    Stack = ::mmap(nullptr, FEX::LinuxEmulation::Threads::STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Stack == MAP_FAILED) {
      Stack = nullptr;
      CreateFailed = true;
      return;
    }

    pthread_attr_t Attr {};
    ::pthread_attr_init(&Attr);
    ::pthread_attr_setstacksize(&Attr, PTHREAD_STACK_MIN);

    const uint64_t SavedMask = GetCurrentHostSignalMask();
    if (Flags.Internal) {
      SetCurrentHostSignalMask(~uint64_t {0});
      WafexInvalidateHostSignalMaskCache();
    }

    const int CreateResult = PThreadCreateWithRetry(&Thread, &Attr, DirectEntry, this);

    if (Flags.Internal) {
      SetCurrentHostSignalMask(SavedMask);
      WafexNoteAppliedHostSignalMask(SavedMask);
    }
    ::pthread_attr_destroy(&Attr);

    if (CreateResult != 0) {
      ::munmap(Stack, FEX::LinuxEmulation::Threads::STACK_SIZE);
      Stack = nullptr;
      CreateFailed = true;
      return;
    }

    if (ThreadName != nullptr) {
      ::pthread_setname_np(Thread, ThreadName);
    }
  }

  bool IsCreateFailed() const noexcept {
    return CreateFailed;
  }

  bool joinable() override {
    pthread_attr_t Attr {};
    if (::pthread_getattr_np(Thread, &Attr) == 0) {
      int AttachState {};
      if (::pthread_attr_getdetachstate(&Attr, &AttachState) == 0 && AttachState == PTHREAD_CREATE_JOINABLE) {
        ::pthread_attr_destroy(&Attr);
        return true;
      }
      ::pthread_attr_destroy(&Attr);
    }
    return false;
  }

  bool join(void** ret) override {
    if (IsSelf()) {
      return false;
    }
    return ::pthread_join(Thread, ret) == 0;
  }

  bool detach() override {
    return ::pthread_detach(Thread) == 0;
  }

  bool IsSelf() override {
    return ::pthread_self() == Thread;
  }

private:
  static void* DirectEntry(void* Opaque) {
    auto* Self = static_cast<DirectFEXThread*>(Opaque);
    if (Self->Flags.LowPriority) {
      ::setpriority(PRIO_PROCESS, FHU::Syscalls::gettid(), 19);
    }
    void* StackBase = Self->Stack;
    void* Ret = WasmPivotInvoke(Self->UserArg, Self->UserFunc, StackBase, FEX::LinuxEmulation::Threads::STACK_SIZE);
    FEXCore::Allocator::FinalizeThread();
    ::munmap(StackBase, FEX::LinuxEmulation::Threads::STACK_SIZE);
    return Ret;
  }

  pthread_t Thread {};
  FEXCore::Threads::ThreadFunc UserFunc {nullptr};
  void* UserArg {nullptr};
  void* Stack {nullptr};
  FEXCore::Threads::Flags Flags {};
  bool CreateFailed {false};
};

bool IsThreadPoolDisabledByEnv() noexcept {
  const char* Val = std::getenv("WAFEX_DISABLE_THREAD_POOL");
  return Val != nullptr && Val[0] != '\0' && std::strcmp(Val, "0") != 0 &&
         std::strcmp(Val, "false") != 0 && std::strcmp(Val, "FALSE") != 0;
}

fextl::unique_ptr<FEXCore::Threads::Thread>
CreateThread_WasmPool(FEXCore::Threads::ThreadFunc Func, void* Arg, FEXCore::Threads::Flags Flags, const char* ThreadName) {
  if (Flags.Internal || Flags.LowPriority) {
    auto ThreadObj = fextl::make_unique<DirectFEXThread>(Func, Arg, Flags, ThreadName);
    if (ThreadObj->IsCreateFailed()) {
      return nullptr;
    }
    return ThreadObj;
  }

  auto Handle = GetGlobalThreadPool().Create(Func, Arg, false, ThreadName);
  if (!Handle) {
    return nullptr;
  }
  return fextl::make_unique<PooledFEXThread>(std::move(Handle));
}

void CleanupAfterFork_WasmPool() {
  GetGlobalThreadPool().CleanupAfterForkInChild();
}
} // namespace
} // namespace FEX::HLE

extern "C" FEX_DEFAULT_VISIBILITY void WafexInstallThreadPool() noexcept {
  if (FEX::HLE::IsThreadPoolDisabledByEnv()) {
    return;
  }
  FEXCore::Threads::Pointers Ptrs = {
    .CreateThread = FEX::HLE::CreateThread_WasmPool,
    .CleanupAfterFork = FEX::HLE::CleanupAfterFork_WasmPool,
  };
  FEXCore::Threads::Thread::SetInternalPointers(Ptrs);
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexShutdownThreadPool() noexcept {
  FEX::HLE::GetGlobalThreadPool().Drain(true, false);
}

extern "C" FEX_DEFAULT_VISIBILITY void WafexDrainThreadPoolForFork() noexcept {
  FEX::HLE::GetGlobalThreadPool().Drain(false, true);
}

extern "C" FEX_DEFAULT_VISIBILITY bool WafexIsIdlePooledHostTID(std::int32_t TID) noexcept {
  return FEX::HLE::GetGlobalThreadPool().IsIdleHostTID(TID);
}

extern "C" FEX_DEFAULT_VISIBILITY bool WafexIsCurrentThreadPooledWorker() noexcept {
  return FEX::HLE::WasmThreadPoolCore::IsCurrentThreadPooledWorker();
}
#endif
