// SPDX-License-Identifier: MIT
#include "Tools/LinuxEmulation/GuestStack.h"

#include <FEXCore/Utils/LogManager.h>
#include <FEXCore/fextl/string.h>

#include <cerrno>
#include <new>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace FEX::HLE {

bool SetupWasmGuestInitialStack(FEXCore::Core::CpuStateFrame* Frame, uintptr_t& StackPointer, size_t StackSize, bool Is64Bit,
                                std::span<const fextl::string> ApplicationArgs,
                                std::span<const fextl::string> EnvironmentVariables, std::string_view GuestExecFilename,
                                std::span<const WasmGuestAuxiliaryEntry> AuxVariables, std::string_view PlatformName,
                                uintptr_t& AuxTabBase, size_t& AuxTabSize) noexcept {
  std::vector<std::string_view> Arguments;
  std::vector<std::string_view> Environment;
  try {
    Arguments.reserve(ApplicationArgs.size());
    for (const auto& Argument : ApplicationArgs) {
      Arguments.emplace_back(Argument.data(), Argument.size());
    }
    Environment.reserve(EnvironmentVariables.size());
    for (const auto& Variable : EnvironmentVariables) {
      Environment.emplace_back(Variable.data(), Variable.size());
    }
  } catch (const std::bad_alloc&) {
    errno = ENOMEM;
    return false;
  } catch (const std::length_error&) {
    errno = ENOMEM;
    return false;
  }

  WasmGuestInitialStackState InitialState {};
  const int Error = BuildWasmGuestInitialStack(
    Frame, StackPointer, StackSize, Is64Bit, Arguments, Environment, GuestExecFilename, AuxVariables, PlatformName, InitialState);
  if (Error != 0) {
    errno = Error;
    LogMan::Msg::EFmt("Failed to populate Wasm guest initial stack: {}", Error);
    return false;
  }

  StackPointer = InitialState.StackPointer;
  AuxTabBase = InitialState.AuxvAddress;
  AuxTabSize = InitialState.AuxvSize;

#if defined(HAS_PROGRAM_INVOCATION_NAME) && HAS_PROGRAM_INVOCATION_NAME
  if (!ApplicationArgs.empty()) {
    // These are host globals. Keep them on stable host-owned argument storage;
    // the corresponding guest string lives at a guest VA in the copied image.
    const char* InvocationName = ApplicationArgs.front().c_str();
    const std::string_view InvocationView {InvocationName};
    auto* ShortName = InvocationName;
    const auto Slash = InvocationView.rfind('/');
    if (Slash != InvocationView.npos) {
      ShortName = InvocationName + Slash + 1;
    }
    program_invocation_name = const_cast<char*>(InvocationName);
    program_invocation_short_name = const_cast<char*>(ShortName);
  }
#endif
  // Wasm guest VAs are not host VMAs, so PR_SET_MM cannot publish them as
  // this host process's /proc/self/cmdline range.
  return true;
}

} // namespace FEX::HLE
