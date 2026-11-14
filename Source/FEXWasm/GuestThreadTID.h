// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {
FEX_DEFAULT_VISIBILITY int CopyGuestTID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress, std::int32_t TID) noexcept;
FEX_DEFAULT_VISIBILITY void ClearGuestTID(FEXCore::Core::CpuStateFrame* Frame, std::uint64_t GuestAddress) noexcept;
} // namespace FEX::HLE
