# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
table:      .quad 0x7766554433221100
indices:   .byte 0, 7, 8, 15, 0x80, 0xff, 1, 6
alias_data: .quad 0x0001020304050607
result:     .zero 16

.section .text
_start:
  # 8-byte MMX table: out-of-table indices and PSHUFB bit-7 indices produce zero.
  movq table(%rip), %mm0
  pshufb indices(%rip), %mm0
  movq %mm0, result(%rip)

  # Exercise an in-place table/index alias with non-identity selected bytes.
  movq alias_data(%rip), %mm1
  pshufb %mm1, %mm1
  movq %mm1, result+8(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
