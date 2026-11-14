# SPDX-License-Identifier: MIT
#
# $info$
# tags: backend|wasm64
# desc: Publishes a retired stack and exits without touching the C stack after publication.
# $end_info$

.text
.file "Wasm64ThreadExit.s"
.import_module syscall_v2, linux
.import_name syscall_v2, syscall_v2
.functype syscall_v2 (i64, i64, i64, i64, i64, i64, i64) -> (i64)
.globl FEXWasmPublishStackAndExit
.functype FEXWasmPublishStackAndExit (i64, i32, i32) -> ()
.section .text.FEXWasmPublishStackAndExit,"",@
.type FEXWasmPublishStackAndExit,@function
FEXWasmPublishStackAndExit:
.functype FEXWasmPublishStackAndExit (i64, i32, i32) -> ()
local.get 0
i64.eqz
if
else
  local.get 0
  i32.const 1
  i32.atomic.store8 0
end_if

local.get 1
i64.extend_i32_u
local.get 2
i64.extend_i32_s
i64.const 0
i64.const 0
i64.const 0
i64.const 0
i64.const 0
call syscall_v2
drop
unreachable
end_function
