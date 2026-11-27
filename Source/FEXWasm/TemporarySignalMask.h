// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

extern "C" FEX_DEFAULT_VISIBILITY std::uint64_t FEXWasmBeginTemporarySyscallSignalMask(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestTempMask, std::uint64_t* OutHostMask) noexcept;

extern "C" FEX_DEFAULT_VISIBILITY void FEXWasmEndTemporarySyscallSignalMask(
  FEXCore::Core::CpuStateFrame* Frame, std::uint64_t OriginalMask) noexcept;

namespace FEXWasm {
class TemporarySyscallSignalMaskScope final {
public:
  TemporarySyscallSignalMaskScope(FEXCore::Core::CpuStateFrame* Frame, bool Active, std::uint64_t GuestTempMask) noexcept
    : Frame_ {Frame}
    , Active_ {Active && Frame != nullptr} {
    if (Active_) {
      OriginalMask_ = FEXWasmBeginTemporarySyscallSignalMask(Frame_, GuestTempMask, &HostMask_);
    }
  }

  ~TemporarySyscallSignalMaskScope() noexcept {
    if (Active_) {
      FEXWasmEndTemporarySyscallSignalMask(Frame_, OriginalMask_);
    }
  }

  TemporarySyscallSignalMaskScope(const TemporarySyscallSignalMaskScope&) = delete;
  TemporarySyscallSignalMaskScope& operator=(const TemporarySyscallSignalMaskScope&) = delete;

  [[nodiscard]] std::uint64_t HostMask() const noexcept {
    return HostMask_;
  }

private:
  FEXCore::Core::CpuStateFrame* Frame_ {nullptr};
  std::uint64_t OriginalMask_ {0};
  std::uint64_t HostMask_ {0};
  bool Active_ {false};
};
} // namespace FEXWasm
