# SPDX-License-Identifier: MIT
#
# $info$
# tags: backend|wasm64
# desc: Enter stub for dynamic block dispatch -- the ABI firewall between the
# C++ runtime and runtime-generated WebAssembly blocks. Single uniform block
# dispatcher signature (i64 frame, i64 slot) -> i64; blocks retain the
# single-frame signature (i64 frame) -> i64. The LinkTable (imported as
# env.__indirect_function_table) carries funcrefs of dynamically compiled
# block instances. Assembled by clang's wasm assembler into a wasm64 object
# and linked into the runtime module; the host supplies the table at
# instantiation. Counterpart of upstream's generated dispatcher loop: the
# block->block fast path lives in emitted code (return_call / indirect), this
# stub serves the C++ -> dynamic boundary only.
# $end_info$

	.text
	.file	"Wasm64Dispatch.s"
	.globl	Wasm64Dispatch
	.functype	Wasm64Dispatch (i64, i64) -> (i64)
	.section	.text.Wasm64Dispatch,"",@
	.type	Wasm64Dispatch,@function
Wasm64Dispatch:
	.functype	Wasm64Dispatch (i64, i64) -> (i64)
	local.get	0
	local.get	1
	return_call_indirect	 (i64) -> (i64)
	.size	Wasm64Dispatch, 0
end_function
