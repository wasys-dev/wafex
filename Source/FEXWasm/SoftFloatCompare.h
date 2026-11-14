// SPDX-License-Identifier: MIT
#pragma once

#include "FEXWasm/SoftFloat.h"

#include <cstdint>

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmSoftFloatCompare(FEXCore::Core::CpuStateFrame* Frame, FEXCore::CPU::WasmSoftFloatVector Left,
                        FEXCore::CPU::WasmSoftFloatVector Right);
