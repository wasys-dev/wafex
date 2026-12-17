// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestTelemetry.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/Utils/Telemetry.h>

#include <atomic>
#include <cstdint>

extern "C" FEX_DEFAULT_VISIBILITY void WafexTelemetrySetValue(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t Value,
                                                                 std::uint32_t Index) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("Wasm telemetry import called without a CPU state frame");
  }
  if (Index >= static_cast<std::uint32_t>(FEXCore::Telemetry::TYPE_LAST)) {
    ERROR_AND_DIE_FMT("Wasm telemetry import received invalid index {}", Index);
  }

#ifndef FEX_DISABLE_TELEMETRY
  if (static_cast<std::uint32_t>(Value) != 0) {
    FEXCore::Telemetry::GetTelemetryValue(static_cast<FEXCore::Telemetry::TelemetryType>(Index))
      .fetch_or(1, std::memory_order_release);
  }
#else
  (void)Value;
#endif
}
