// SPDX-License-Identifier: MIT
#pragma once

#include "Tools/LinuxEmulation/GuestEpollInternal.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/GuestArch.h>

namespace FEX::HLE::EpollInternal {
inline EventLayout LayoutFor(const FEXCore::Core::CpuStateFrame* Frame) noexcept {
  const auto Arch = static_cast<FEXCore::GuestArch>(Frame->State.GuestExt.GuestArchTag);
  const bool Aligned = Arch == FEXCore::GuestArch::Arm64 || Arch == FEXCore::GuestArch::RiscV64;
  return EventLayout {Aligned ? EventLayout::ABI::Aligned : EventLayout::ABI::Packed};
}
} // namespace FEX::HLE::EpollInternal
