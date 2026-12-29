// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/WasmThreadPool.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <signal.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

using FEX::HLE::WasmThreadPoolCore;

#define REQUIRE(cond)                                                                         \
  do {                                                                                        \
    if (!(cond)) {                                                                            \
      std::fprintf(stderr, "TestWasmThreadPool FAILED at %s:%d: %s\n", __FILE__, __LINE__,    \
                   #cond);                                                                    \
      std::abort();                                                                           \
    }                                                                                         \
  } while (0)

namespace {

int32_t HostGetTid() {
  return static_cast<int32_t>(::syscall(SYS_gettid));
}

template <typename Pred>
bool WaitUntil(Pred&& P, std::chrono::milliseconds Timeout = std::chrono::milliseconds(500)) {
  const auto Deadline = std::chrono::steady_clock::now() + Timeout;
  while (!P()) {
    if (std::chrono::steady_clock::now() >= Deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  return true;
}

void TestSequentialReuseAndSelfCheck() {
  WasmThreadPoolCore Pool({.PivotStackSize = 0, .MaxIdleWorkers = 4});

  int32_t FirstTid = 0;
  std::unique_ptr<WasmThreadPoolCore::Handle> FirstHandle;

  for (int i = 0; i < 20; ++i) {
    struct Ctx {
      int Value;
      int32_t Tid {0};
      bool SelfInTask {false};
      bool JoinSelfResult {true};
      WasmThreadPoolCore::Handle* HandlePtr {nullptr};
      std::mutex Mu;
      std::condition_variable CV;
      bool HandlePublished {false};
    } C {i + 1};

    auto H = Pool.Create(
      [](void* Arg) -> void* {
        auto* C = static_cast<Ctx*>(Arg);
        {
          std::unique_lock<std::mutex> Lk(C->Mu);
          C->CV.wait(Lk, [&] { return C->HandlePublished; });
        }
        C->Tid = HostGetTid();
        C->SelfInTask = C->HandlePtr->IsSelf();
        C->JoinSelfResult = C->HandlePtr->join(nullptr);
        return reinterpret_cast<void*>(static_cast<uintptr_t>(C->Value * 3));
      },
      &C, false, "pool_seq");
    REQUIRE(H != nullptr);
    REQUIRE(H->joinable());
    REQUIRE(!H->IsSelf());
    {
      std::lock_guard<std::mutex> Lk(C.Mu);
      C.HandlePtr = H.get();
      C.HandlePublished = true;
    }
    C.CV.notify_one();

    void* Ret = nullptr;
    REQUIRE(H->join(&Ret));
    REQUIRE(reinterpret_cast<uintptr_t>(Ret) == static_cast<uintptr_t>((i + 1) * 3));
    REQUIRE(!H->joinable());
    REQUIRE(!H->join(nullptr));
    REQUIRE(C.SelfInTask);
    REQUIRE(!C.JoinSelfResult);

    // Wait briefly for the worker to park in IdleWorkers before the next Create()
    // so sequential reuse is deterministic in the unit test.
    REQUIRE(WaitUntil([&] { return Pool.GetIdleCount() == 1; }));

    if (i == 0) {
      FirstTid = C.Tid;
      FirstHandle = std::move(H);
    } else {
      REQUIRE(C.Tid == FirstTid);
      // Old handle must never alias the reused worker running a later task.
      REQUIRE(!FirstHandle->IsSelf());
    }
  }

  REQUIRE(Pool.GetReuseCount() >= 19);
  REQUIRE(WaitUntil([&] { return Pool.IsIdleHostTID(FirstTid); }));
  REQUIRE(Pool.GetIdleCount() == 1);

  Pool.Drain(true, true);
  REQUIRE(!Pool.IsIdleHostTID(FirstTid));
  REQUIRE(Pool.GetLiveCount() == 0);
}

void TestDetachAndIdleTidTracking() {
  WasmThreadPoolCore Pool({.PivotStackSize = 0, .MaxIdleWorkers = 4});

  struct Sync {
    std::mutex Mu;
    std::condition_variable CV;
    bool Go {false};
    std::atomic<int32_t> Tid {0};
  } S;

  auto H1 = Pool.Create(
    [](void* Arg) -> void* {
      auto* S = static_cast<Sync*>(Arg);
      S->Tid.store(HostGetTid(), std::memory_order_release);
      return nullptr;
    },
    &S, false, nullptr);
  REQUIRE(H1 != nullptr);
  REQUIRE(H1->detach());
  REQUIRE(!H1->joinable());
  REQUIRE(!H1->detach());
  REQUIRE(!H1->join(nullptr));

  REQUIRE(WaitUntil([&] {
    const int32_t Tid = S.Tid.load(std::memory_order_acquire);
    return Tid > 0 && Pool.IsIdleHostTID(Tid);
  }));
  const int32_t WorkerTid = S.Tid.load(std::memory_order_acquire);

  // When popped for a new task, the TID must immediately stop appearing idle.
  auto H2 = Pool.Create(
    [](void* Arg) -> void* {
      auto* S = static_cast<Sync*>(Arg);
      std::unique_lock<std::mutex> Lk(S->Mu);
      S->CV.wait(Lk, [&] { return S->Go; });
      return nullptr;
    },
    &S, false, nullptr);
  REQUIRE(H2 != nullptr);
  REQUIRE(!Pool.IsIdleHostTID(WorkerTid));

  {
    std::lock_guard<std::mutex> Lk(S.Mu);
    S.Go = true;
  }
  S.CV.notify_one();
  REQUIRE(H2->join(nullptr));
  REQUIRE(WaitUntil([&] { return Pool.IsIdleHostTID(WorkerTid); }));

  Pool.Drain(false, true);
  REQUIRE(!Pool.IsIdleHostTID(WorkerTid));
  REQUIRE(Pool.GetLiveCount() == 0);
}

void TestSignalMaskInheritance() {
  WasmThreadPoolCore Pool({.PivotStackSize = 0, .MaxIdleWorkers = 4});

  sigset_t OldSet {};
  sigset_t Usr1Set {};
  sigemptyset(&Usr1Set);
  sigaddset(&Usr1Set, SIGUSR1);
  REQUIRE(::pthread_sigmask(SIG_BLOCK, &Usr1Set, &OldSet) == 0);

  auto CheckUsr1Blocked = [](void*) -> void* {
    sigset_t Cur {};
    ::pthread_sigmask(SIG_SETMASK, nullptr, &Cur);
    return reinterpret_cast<void*>(static_cast<uintptr_t>(sigismember(&Cur, SIGUSR1) ? 1 : 0));
  };

  void* Ret1 = nullptr;
  auto H1 = Pool.Create(CheckUsr1Blocked, nullptr, false, nullptr);
  REQUIRE(H1 != nullptr && H1->join(&Ret1));
  REQUIRE(reinterpret_cast<uintptr_t>(Ret1) == 1);
  REQUIRE(WaitUntil([&] { return Pool.GetIdleCount() == 1; }));

  REQUIRE(::pthread_sigmask(SIG_UNBLOCK, &Usr1Set, nullptr) == 0);

  void* Ret2 = nullptr;
  auto H2 = Pool.Create(CheckUsr1Blocked, nullptr, false, nullptr);
  REQUIRE(H2 != nullptr && H2->join(&Ret2));
  REQUIRE(reinterpret_cast<uintptr_t>(Ret2) == 0);
  REQUIRE(Pool.GetReuseCount() >= 1);
  REQUIRE(WaitUntil([&] { return Pool.GetIdleCount() == 1; }));

  // Also verify BlockAllSignals=true blocks SIGUSR1 even when unblocked in parent.
  void* Ret3 = nullptr;
  auto H3 = Pool.Create(CheckUsr1Blocked, nullptr, true, nullptr);
  REQUIRE(H3 != nullptr && H3->join(&Ret3));
  REQUIRE(reinterpret_cast<uintptr_t>(Ret3) == 1);

  REQUIRE(::pthread_sigmask(SIG_SETMASK, &OldSet, nullptr) == 0);
  Pool.Drain(true, true);
}

void TestBurstAndForkDrain() {
  WasmThreadPoolCore Pool({.PivotStackSize = 0, .MaxIdleWorkers = 4});

  struct Barrier {
    std::mutex Mu;
    std::condition_variable CV;
    int Arrived {0};
    bool Release {false};
  } B;

  std::vector<std::unique_ptr<WasmThreadPoolCore::Handle>> Handles;
  for (int i = 0; i < 8; ++i) {
    auto H = Pool.Create(
      [](void* Arg) -> void* {
        auto* B = static_cast<Barrier*>(Arg);
        std::unique_lock<std::mutex> Lk(B->Mu);
        ++B->Arrived;
        B->CV.notify_all();
        B->CV.wait(Lk, [&] { return B->Release; });
        return nullptr;
      },
      &B, false, nullptr);
    REQUIRE(H != nullptr);
    Handles.push_back(std::move(H));
  }

  {
    std::unique_lock<std::mutex> Lk(B.Mu);
    B.CV.wait(Lk, [&] { return B.Arrived == 8; });
    B.Release = true;
  }
  B.CV.notify_all();

  for (auto& H : Handles) {
    REQUIRE(H->join(nullptr));
  }

  REQUIRE(WaitUntil([&] { return Pool.GetLiveCount() == 4 && Pool.GetIdleCount() == 4; }));

  // Reap retiring workers via Create, then verify non-permanent Drain leaves pool usable.
  auto HNext = Pool.Create([](void*) -> void* { return reinterpret_cast<void*>(42); }, nullptr, false, nullptr);
  void* Ret = nullptr;
  REQUIRE(HNext != nullptr && HNext->join(&Ret));
  REQUIRE(reinterpret_cast<uintptr_t>(Ret) == 42);

  Pool.Drain(false, true);
  REQUIRE(Pool.GetLiveCount() == 0);
  REQUIRE(Pool.GetIdleCount() == 0);

  auto HAfterDrain = Pool.Create([](void*) -> void* { return reinterpret_cast<void*>(99); }, nullptr, false, nullptr);
  void* RetAfter = nullptr;
  REQUIRE(HAfterDrain != nullptr && HAfterDrain->join(&RetAfter));
  REQUIRE(reinterpret_cast<uintptr_t>(RetAfter) == 99);

  Pool.Drain(true, true);
  REQUIRE(Pool.GetLiveCount() == 0);
}

void TestRetiringWorkersDrainedBeforeForkReturn() {
  for (int Round = 0; Round < 40; ++Round) {
    WasmThreadPoolCore Pool({.PivotStackSize = 0, .MaxIdleWorkers = 0});

    std::atomic<int> Completed {0};
    std::vector<std::unique_ptr<WasmThreadPoolCore::Handle>> Handles;
    for (int i = 0; i < 4; ++i) {
      auto H = Pool.Create(
        [](void* Arg) -> void* {
          auto* Done = static_cast<std::atomic<int>*>(Arg);
          Done->fetch_add(1, std::memory_order_release);
          return nullptr;
        },
        &Completed, false, "retire_drain");
      REQUIRE(H != nullptr);
      Handles.push_back(std::move(H));
    }

    for (auto& H : Handles) {
      REQUIRE(H->join(nullptr));
    }

    Pool.Drain(false, true);
    REQUIRE(Completed.load(std::memory_order_acquire) == 4);
    REQUIRE(Pool.GetLiveCount() == 0);
    REQUIRE(Pool.GetIdleCount() == 0);
  }
}

} // namespace

int main() {
  TestSequentialReuseAndSelfCheck();
  TestDetachAndIdleTidTracking();
  TestSignalMaskInheritance();
  TestBurstAndForkDrain();
  TestRetiringWorkersDrainedBeforeForkReturn();
  std::printf("TestWasmThreadPool: all checks passed\n");
  return 0;
}
