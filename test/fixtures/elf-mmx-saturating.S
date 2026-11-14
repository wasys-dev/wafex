# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
bytes_a: .quad 0x7f8020ff0001807f
bytes_b: .quad 0x8080200101ffff01
words_a: .quad 0x0000ffff80007fff
words_b: .quad 0x00010001ffff0001
result:  .zero 64

.section .text
_start:
  # Signed/unsigned saturating add and subtract, with destination tied to source.
  movq bytes_a(%rip), %mm0
  movq bytes_b(%rip), %mm1
  paddsb %mm1, %mm0
  movq %mm0, result+0(%rip)

  movq bytes_a(%rip), %mm0
  movq bytes_b(%rip), %mm1
  paddusb %mm1, %mm0
  movq %mm0, result+8(%rip)

  movq bytes_a(%rip), %mm0
  movq bytes_b(%rip), %mm1
  psubsb %mm1, %mm0
  movq %mm0, result+16(%rip)

  movq bytes_a(%rip), %mm0
  movq bytes_b(%rip), %mm1
  psubusb %mm1, %mm0
  movq %mm0, result+24(%rip)

  movq words_a(%rip), %mm0
  movq words_b(%rip), %mm1
  paddsw %mm1, %mm0
  movq %mm0, result+32(%rip)

  movq words_a(%rip), %mm0
  movq words_b(%rip), %mm1
  paddusw %mm1, %mm0
  movq %mm0, result+40(%rip)

  movq words_a(%rip), %mm0
  movq words_b(%rip), %mm1
  psubsw %mm1, %mm0
  movq %mm0, result+48(%rip)

  movq words_a(%rip), %mm0
  movq words_b(%rip), %mm1
  psubusw %mm1, %mm0
  movq %mm0, result+56(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $64, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
