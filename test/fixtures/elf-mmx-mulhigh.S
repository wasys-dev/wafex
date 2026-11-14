# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
lhs: .short -32768, -1, 32767, -32767
rhs: .short -1, -32768, 32767, 2
alias_words: .short -32768, -1, 32767, 2
result: .zero 32

.section .text
_start:
  # PMULHW covers negative operands, 0x8000 * -1, and positive extrema.
  lea lhs(%rip), %rax
  movq (%rax), %mm0
  lea rhs(%rip), %rax
  movq (%rax), %mm1
  pmulhw %mm1, %mm0
  movq %mm0, result+0(%rip)

  # PMULHUW uses the same bit patterns as unsigned values, including 0xffff.
  lea lhs(%rip), %rax
  movq (%rax), %mm0
  lea rhs(%rip), %rax
  movq (%rax), %mm1
  pmulhuw %mm1, %mm0
  movq %mm0, result+8(%rip)

  # Both source operands and the destination alias for signed high multiply.
  lea alias_words(%rip), %rax
  movq (%rax), %mm2
  pmulhw %mm2, %mm2
  movq %mm2, result+16(%rip)

  # Repeat with unsigned interpretation to exercise 0xffff squared.
  lea alias_words(%rip), %rax
  movq (%rax), %mm2
  pmulhuw %mm2, %mm2
  movq %mm2, result+24(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $32, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
