# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
lhs:    .quad 0x80ff7f0180ff7f01
rhs:    .quad 0x0102ff018102ff01
result: .zero 80

.section .text
_start:
  # Packed add/sub exercise 8-, 16-, 32-, and 64-bit lanes in 64-bit MMX values.
  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  paddb %mm1, %mm0
  movq %mm0, result+0(%rip)

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  paddw %mm1, %mm0
  movq %mm0, result+8(%rip)

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  paddd %mm1, %mm0
  movq %mm0, result+16(%rip)

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  paddq %mm1, %mm0
  movq %mm0, result+24(%rip)

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  psubb %mm1, %mm0
  movq %mm0, result+32(%rip)

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  psubd %mm1, %mm0
  movq %mm0, result+40(%rip)

  # VMov and all four basic bitwise operations, including the MMX operand order of PANDN.
  movq lhs(%rip), %mm0
  movq %mm0, %mm2
  movq rhs(%rip), %mm1
  pand %mm1, %mm2
  movq %mm2, result+48(%rip)

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  pandn %mm1, %mm0
  movq %mm0, result+56(%rip)

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  por %mm1, %mm0
  movq %mm0, result+64(%rip)

  movq lhs(%rip), %mm0
  movq rhs(%rip), %mm1
  pxor %mm1, %mm0
  movq %mm0, result+72(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $80, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
