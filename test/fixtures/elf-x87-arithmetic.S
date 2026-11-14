# SPDX-License-Identifier: MIT
.section .rodata
.p2align 4
one:
  .quad 0x8000000000000000
  .word 0x3fff
  .zero 6
epsilon:
  .quad 0x8000000000000000
  .word 0x3fc0
  .zero 6
two: .double 2.0

.section .data
.p2align 4
result: .zero 48

.section .text
.global _start
.type _start,@function
_start:
  # The low bit survives 80-bit addition and would be lost with f64 arithmetic.
  fldt one(%rip)
  fldt epsilon(%rip)
  faddp
  fstpt result(%rip)

  fldt result(%rip)
  fstpl result+16(%rip)

  fldl two(%rip)
  fldt result(%rip)
  fmulp
  fstpt result+32(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $48, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
