// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/CPUFeatures.h"
#if defined(WAFEX_EXTERNAL_FREESTANDING)
#include "Interface/Core/Runtime/SnapshotFrame.h"
#endif

#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Debug/InternalThreadState.h>
#include <FEXCore/Utils/LogManager.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#if defined(__linux__) && !defined(WAFEX_EXTERNAL_FREESTANDING)
#include <time.h>
#endif

static_assert(sizeof(void*) == sizeof(std::uint64_t), "Wasm CPU feature bridge requires 64-bit pointers");
static_assert(sizeof(WafexCPUIDVector) == 16, "CPUID bridge result must match a Wasm v128");

namespace {
FEXCore::Context::Context* TryGetContext(FEXCore::Core::CpuStateFrame* Frame, const char* Operation) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("{} called without a CPU state frame", Operation);
  }
  if (Frame->Thread == nullptr) {
    return nullptr;
  }
  return Frame->Thread->CTX;
}

// Conservative baseline x86-64 CPUID for standalone ExternalMM frames without a
// FEX context. Deliberately omits OSXSAVE/AVX/AVX2/AVX-512/AMX/FMA/RDRAND so
// glibc IFUNC dispatch selects safe baseline SSE2 paths.
WafexCPUIDVector FallbackCPUID(std::uint32_t Function, std::uint32_t Leaf) noexcept {
  switch (Function) {
  case 0x00000000u:
    // Max basic leaf = 7, vendor = "GenuineIntel"
    return WafexCPUIDVector {7u, 0x756e6547u, 0x6c65746eu, 0x49656e69u};
  case 0x00000001u:
    // Family 6 Model 14 Stepping 3.
    // Verified Wasm64 SIMD128/scalar bits only:
    //   SSE3 (0), PCLMULQDQ (1), SSSE3 (9), CMPXCHG16B (13), SSE4.1 (19),
    //   SSE4.2 (20), MOVBE (22), POPCNT (23), AES-NI (25).
    // Deliberately omits FMA, OSXSAVE, AVX, F16C, and RDRAND.
    return WafexCPUIDVector {0x000006e3u, 0x00010800u,
                             (1u << 0) | (1u << 1) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 22) |
                                 (1u << 23) | (1u << 25),
                             0x078bfbffu};
  case 0x00000004u:
    // Intel deterministic cache parameters (OpenUSD Arch_ObtainCacheLineSize()):
    // EBX[11:0] = coherency line size - 1 (63 -> 64 B), EBX[31:22] = ways - 1 (7 -> 8-way).
    if (Leaf == 0u) {
      // L1D: 32 KiB, 8-way, 64 sets, 64 B line.
      return WafexCPUIDVector {0x00000121u, 0x01c0003fu, 63u, 0u};
    }
    if (Leaf == 1u) {
      // L1I: 32 KiB, 8-way, 64 sets, 64 B line.
      return WafexCPUIDVector {0x00000122u, 0x01c0003fu, 63u, 0u};
    }
    if (Leaf == 2u) {
      // L2 unified: 256 KiB, 8-way, 512 sets, 64 B line.
      return WafexCPUIDVector {0x00000143u, 0x01c0003fu, 511u, 0u};
    }
    return WafexCPUIDVector {0u, 0u, 0u, 0u};
  case 0x00000007u:
    static_cast<void>(Leaf);
    // Verified leaf-7 subleaf-0 bits only: BMI1 (3), BMI2 (8).
    // Explicitly report zero AVX2, AVX-512, AMX, ERMS, or FSRM bits.
    if (Leaf == 0u) {
      return WafexCPUIDVector {0u, (1u << 3) | (1u << 8) | (1u << 19) | (1u << 29), 0u, 0u};
    }
    return WafexCPUIDVector {0u, 0u, 0u, 0u};
  case 0x80000000u:
    return WafexCPUIDVector {0x80000008u, 0u, 0u, 0u};
  case 0x80000001u:
    // ECX: LAHF_LM (0, required by x86-64-v2 / NumPy X86_V2), ABM/LZCNT (5).
    // EDX: SYSCALL (11), NX (20), PDPE1GB (26), RDTSCP (27), Long Mode (29).
    return WafexCPUIDVector {0u, 0u, (1u << 0) | (1u << 5), (1u << 11) | (1u << 20) | (1u << 26) | (1u << 27) | (1u << 29)};
  case 0x80000006u:
    // L2 cache info: 256 KiB, 8-way associativity (0x6), 64-byte cache line (ECX[7:0]=64).
    // Eliminates OpenUSD Arch_ObtainCacheLineSize() fallback warning.
    return WafexCPUIDVector {0u, 0u, (0x0100u << 16) | (0x6u << 12) | 64u, 0u};
  case 0x80000008u:
    // 48-bit physical and linear address width (Sv48).
    return WafexCPUIDVector {0x00003030u, 0u, 0u, 0u};
  default:
    return WafexCPUIDVector {0u, 0u, 0u, 0u};
  }
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WafexCPUIDVector WafexCPUID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Function,
                                                                    std::uint64_t Leaf) {
  auto* Context = TryGetContext(Frame, "Wasm CPUID bridge");
  if (Context == nullptr) {
    return FallbackCPUID(static_cast<std::uint32_t>(Function), static_cast<std::uint32_t>(Leaf));
  }
  const auto Results = Context->RunCPUIDFunction(static_cast<std::uint32_t>(Function), static_cast<std::uint32_t>(Leaf));
  return WafexCPUIDVector {Results.eax, Results.ebx, Results.ecx, Results.edx};
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexXGetBV(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Function) {
  auto* Context = TryGetContext(Frame, "Wasm XGetBV bridge");
  if (Context == nullptr) {
    // Match freestanding FallbackCPUID baseline (x87 + SSE enabled in XCR0)
    // unless SnapshotDispatch populated the per-context XCR0 override slot.
#if defined(WAFEX_EXTERNAL_FREESTANDING)
    if (static_cast<std::uint32_t>(Function) == 0u) {
      std::uint64_t Xcr0 = 0;
      __builtin_memcpy(&Xcr0, reinterpret_cast<const std::uint8_t*>(Frame) + SnapshotXcr0, sizeof(Xcr0));
      return Xcr0 != 0u ? Xcr0 : 3ull;
    }
    return 0ull;
#else
    return static_cast<std::uint32_t>(Function) == 0u ? 3ull : 0ull;
#endif
  }
  const auto Results = Context->RunXCRFunction(static_cast<std::uint32_t>(Function));
  return (static_cast<std::uint64_t>(Results.edx) << 32) | Results.eax;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexCycleCounter(FEXCore::Core::CpuStateFrame* Frame) {
  auto* Context = TryGetContext(Frame, "Wasm cycle-counter bridge");
#if defined(__linux__) && !defined(WAFEX_EXTERNAL_FREESTANDING)
  if (Context != nullptr) {
    timespec Time {};
    errno = 0;
    if (clock_gettime(CLOCK_MONOTONIC, &Time) != 0) {
      const int Error = errno;
      ERROR_AND_DIE_FMT("clock_gettime(CLOCK_MONOTONIC) failed: errno={} ({})", Error, std::strerror(Error));
    }
    if (Time.tv_sec < 0 || Time.tv_nsec < 0 || Time.tv_nsec >= 1'000'000'000) {
      ERROR_AND_DIE_FMT("clock_gettime(CLOCK_MONOTONIC) returned invalid timespec ({}, {})", Time.tv_sec, Time.tv_nsec);
    }

    constexpr std::uint64_t NanosecondsPerSecond = 1'000'000'000;
    const auto Seconds = static_cast<std::uint64_t>(Time.tv_sec);
    const auto Nanoseconds = static_cast<std::uint64_t>(Time.tv_nsec);
    if (Seconds > (std::numeric_limits<std::uint64_t>::max() - Nanoseconds) / NanosecondsPerSecond) {
      ERROR_AND_DIE_FMT("CLOCK_MONOTONIC nanosecond count overflows uint64_t");
    }
    return Seconds * NanosecondsPerSecond + Nanoseconds;
  }
#else
  static_cast<void>(Context);
#endif
  // Freestanding ExternalMM fallback: strictly monotonic counter with no host OS syscall.
  static std::atomic<std::uint64_t> Counter {1};
  return Counter.fetch_add(1, std::memory_order_relaxed);
}
