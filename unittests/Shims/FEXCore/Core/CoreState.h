// SPDX-License-Identifier: MIT
/*
$info$
tags: backend|wasm64
desc: CpuStateFrame subset for the wasm64 backend prototype.
Merge note: when merging into FEX, delete this file and include FEXCore's real
CoreState.h; the wasm64 block ABI only depends on the frame's address being a
64-bit linear-memory pointer, never on field layout.
$end_info$
*/

#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::Core {

/**
 * @brief Result contract of the uniform wasm64 block signature.
 *
 * Uniform block signature (single source of truth lives in the emitter,
 * CodeEmitter::BlockABI::Type for the wasm side):
 *
 *   (param i64 state) (result i64 exit_reason)
 *
 * Blocks chain between themselves with return_call / return_call_indirect
 * (stack-flat CPS). Only a true exit returns up to the dispatcher loop, which
 * reads the reason and either re-dispatches or leaves the JIT.
 */
enum class ExitReason : uint64_t {
  CONTINUE = 0, ///< Block chain ended with no special handling needed; dispatcher re-looks-up RIP.
  EXIT = 1,     ///< Guest requested termination.
  SYSCALL = 2,  ///< Guest executed a syscall; host service required.
};

/**
 * @brief Guest CPU state visible to generated blocks.
 *
 * Prototype subset: GPRs + RIP + FLAGS image. Blocks keep hot registers in
 * wasm locals and spill to this frame at block exits (frame lives in linear
 * memory, so its address is a plain i64 and flows through the block ABI).
 */
struct CPUState {
  uint64_t rip;            ///< Guest-visible RIP.
  uint64_t gregs[16];      ///< X86 GPRs (RAX..R15, X86State reg order).
  uint32_t flags[16];      ///< FLAGS image, FEXCore x86 flag slot order.
};

/**
 * @brief Per-thread state frame pointer type that flows through the JIT.
 *
 * In the wasm64 build this pointer is a 64-bit linear-memory address; on the
 * host-native build it is a plain host pointer. Both are "i64-shaped" at the
 * block ABI boundary.
 */
struct CpuStateFrame {
  CPUState State;
  // Dispatch bookkeeping (subset; grows with LookupCache/CodeCache work).
  uint64_t ExitFunctionLinkers[4]; ///< Reserved for exit-linker fast paths.
};

static_assert(sizeof(CPUState) % 8 == 0, "CPUState must stay 8-byte aligned in size");
static_assert(offsetof(CPUState, gregs) == 8, "gregs expected right after rip in the prototype layout");
static_assert(offsetof(CPUState, flags) == 8 + sizeof(uint64_t) * 16, "flags expected right after gregs in the prototype layout");
static_assert(offsetof(CpuStateFrame, State) == 0, "State expected at offset 0 of CpuStateFrame");
static_assert(offsetof(CpuStateFrame, ExitFunctionLinkers) == sizeof(CPUState),
              "ExitFunctionLinkers expected right after State in CpuStateFrame");

} // namespace FEXCore::Core
