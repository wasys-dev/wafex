# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
bytes_a: .quad 0x552240ff01007f80
bytes_b: .quad 0x332241fe02008080
words_a: .quad 0x123400007fff8000
words_b: .quad 0x4321000180018000
dwords_a: .quad 0x7fffffff80000000
dwords_b: .quad 0x8000000080000000
result: .zero 48

.section .text
_start:
  # Equal and signed-greater comparisons cover byte/word/dword lanes,
  # equality, signed minima/maxima, and in-place destination aliasing.
  movq bytes_a(%rip), %mm0
  movq bytes_b(%rip), %mm1
  pcmpeqb %mm1, %mm0
  movq %mm0, result+0(%rip)

  movq bytes_a(%rip), %mm0
  movq bytes_b(%rip), %mm1
  pcmpgtb %mm1, %mm0
  movq %mm0, result+8(%rip)

  movq words_a(%rip), %mm0
  movq words_b(%rip), %mm1
  pcmpeqw %mm1, %mm0
  movq %mm0, result+16(%rip)

  movq words_a(%rip), %mm0
  movq words_b(%rip), %mm1
  pcmpgtw %mm1, %mm0
  movq %mm0, result+24(%rip)

  movq dwords_a(%rip), %mm0
  movq dwords_b(%rip), %mm1
  pcmpeqd %mm1, %mm0
  movq %mm0, result+32(%rip)

  movq dwords_a(%rip), %mm0
  movq dwords_b(%rip), %mm1
  pcmpgtd %mm1, %mm0
  movq %mm0, result+40(%rip)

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
