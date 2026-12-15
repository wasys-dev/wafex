// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>

#include <cstdint>

namespace FEX::ArchHelpers::Context {

#ifndef WASM64_SIGNAL_CONTEXT_STRUCT_INCLUDED
#define WASM64_SIGNAL_CONTEXT_STRUCT_INCLUDED

struct WasmContextBackup {
  FEXCore::Core::CPUState GuestState {};
  uint64_t sa_mask {};
  uint64_t OriginalRIP {};
  uint64_t FPStateLocation {};
  uint64_t UContextLocation {};
  uint64_t SigInfoLocation {};
  uint64_t InSyscallInfo {};
  uint64_t GuestStackLowerBound {};
  int Signal {};
  uint32_t Flags {};
  bool FaultToTopAndGeneratedException {};
};

#endif // WASM64_SIGNAL_CONTEXT_STRUCT_INCLUDED

} // namespace FEX::ArchHelpers::Context
