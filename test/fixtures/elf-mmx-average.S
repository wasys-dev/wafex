# SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .text
_start:
  # PAVGB checks 0, max, max-1 and the round-up cases 0+1 and 127+128.
  movq pavgb_lhs(%rip), %mm0
  movq pavgb_rhs(%rip), %mm1
  pavgb %mm1, %mm0
  movq %mm0, result+0(%rip)
  movq result+0(%rip), %rax
  cmpq pavgb_expected(%rip), %rax
  jne fail

  # PAVGW exercises the same boundaries in 16-bit lanes.
  movq pavgw_lhs(%rip), %mm0
  movq pavgw_rhs(%rip), %mm1
  pavgw %mm1, %mm0
  movq %mm0, result+8(%rip)
  movq result+8(%rip), %rax
  cmpq pavgw_expected(%rip), %rax
  jne fail

  # Return the observed bytes so native and Wasm execution can be compared.
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall

fail:
  mov $60, %eax
  mov $1, %edi
  syscall
.size _start, .-_start

.section .data
.p2align 3
pavgb_lhs:
  .byte 0, 255, 254, 0, 1, 127, 1, 254
pavgb_rhs:
  .byte 0, 255, 255, 1, 0, 128, 2, 254
pavgb_expected:
  .byte 0, 255, 255, 1, 1, 128, 2, 254

pavgw_lhs:
  .word 0, 65535, 65534, 0
pavgw_rhs:
  .word 0, 65535, 65535, 1
pavgw_expected:
  .word 0, 65535, 65535, 1

result:
  .zero 16

.section .note.GNU-stack,"",@progbits
