// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/ProcessorInfo.h"

#include <FEXCore/Utils/LogManager.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <sys/syscall.h>
#include <unistd.h>

static_assert(sizeof(long) == sizeof(void*), "Wasm processor-info bridge requires word-sized syscall pointer arguments");

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t WafexProcessorID(FEXCore::Core::CpuStateFrame* Frame) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("Wasm processor-ID bridge called without a CPU state frame");
  }

#if defined(__linux__) && !defined(WAFEX_EXTERNAL_FREESTANDING) && defined(SYS_getcpu)
  std::uint32_t CPU {};
  std::uint32_t Node {};
  errno = 0;
  const long Result = syscall(SYS_getcpu, static_cast<long>(reinterpret_cast<std::uintptr_t>(&CPU)),
                              static_cast<long>(reinterpret_cast<std::uintptr_t>(&Node)), 0L, 0L, 0L, 0L);
  if (Result == -1) {
    const int Error = errno != 0 ? errno : EIO;
    ERROR_AND_DIE_FMT("syscall(SYS_getcpu) failed: errno={} ({})", Error, std::strerror(Error));
  }
  if (Result == 0) {
    // Match the native ProcessorID lowering: both syscall results are zero-extended
    // before the node value is shifted into bits 12 and above.
    return static_cast<std::uint64_t>(CPU) | (static_cast<std::uint64_t>(Node) << 12);
  }
#endif
  // Single-vCPU freestanding ExternalMM fallback: CPU 0, NUMA node 0.
  return 0;
}
