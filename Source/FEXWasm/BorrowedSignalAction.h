// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEX::HLE {

// Independent logical dispositions for the borrowed child. Callable handlers
// require translated delivery support and cannot be installed through here.
class BorrowedSignalActions {
public:
  void SetInheritedIgnore(int Signal) noexcept;
  bool IsIgnored(int Signal) const noexcept;
  std::uint64_t Syscall(FEXCore::Core::CpuStateFrame* Frame, int Signal, std::uint64_t GuestNew,
                        std::uint64_t GuestOld, std::uint64_t SigsetSize) noexcept;

private:
  // Linux x86-64 kernel sigaction wire order, independent of host libc.
  struct Action {
    std::uint64_t Handler {};
    std::uint64_t Flags {};
    std::uint64_t Restorer {};
    std::uint64_t Mask {};
  };
  std::array<Action, 64> Actions {};
};

} // namespace FEX::HLE
