// SPDX-License-Identifier: MIT
#pragma once

#include "Interface/Core/Helpers/SoftFloat.h"

#include <cstdint>

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexSoftFloatCompare(FEXCore::Core::CpuStateFrame* Frame, uint32_t Quiet,
                        FEXCore::CPU::WasmSoftFloatVector Left, FEXCore::CPU::WasmSoftFloatVector Right);
