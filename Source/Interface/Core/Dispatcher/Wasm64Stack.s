# SPDX-License-Identifier: MIT
#
# $info$
# tags: backend|wasm64
# desc: Temporarily switches the WebAssembly linear C stack for a callback,
# restores it on normal return, and returns the callback result. This does not
# switch the engine/JIT dispatcher stack.
# $end_info$

	.text
	.file	"Wasm64Stack.s"
	.globaltype __stack_pointer, i64
	.functype FEXWasmPostStackPivot (i64) -> ()
	.globl	FEXWasmStackPivotAndCall
	.functype FEXWasmStackPivotAndCall (i64, i64, i64) -> (i64)
	.section	.text.FEXWasmStackPivotAndCall,"",@
	.type	FEXWasmStackPivotAndCall,@function
FEXWasmStackPivotAndCall:
	.functype FEXWasmStackPivotAndCall (i64, i64, i64) -> (i64)
	.local i64, i64
	global.get __stack_pointer
	local.set 3
	local.get 2
	i64.const -16
	i64.and
	global.set __stack_pointer
	local.get 0
	local.get 1
	call_indirect (i64) -> (i64)
	local.set 4
	local.get 3
	global.set __stack_pointer
	local.get 2
	call FEXWasmPostStackPivot
	local.get 4
	end_function
