// SPDX-License-Identifier: MIT
.global _start
.type _start,@function

.section .text
_start:
  # MMX register and m64 shift counts both use all low 64 bits.
  movq words(%rip), %mm0
  movq count_zero(%rip), %mm1
  psllw %mm1, %mm0
  movq %mm0, result+0(%rip)

  movq words(%rip), %mm0
  psrlw count_15(%rip), %mm0
  movq %mm0, result+8(%rip)

  movq words(%rip), %mm0
  psllw count_16(%rip), %mm0
  movq %mm0, result+16(%rip)

  movq words(%rip), %mm0
  movq count_negative(%rip), %mm1
  psraw %mm1, %mm0
  movq %mm0, result+24(%rip)

  movq words(%rip), %mm0
  psllw count_2pow32(%rip), %mm0
  movq %mm0, result+32(%rip)

  movq dwords(%rip), %mm0
  movq count_31(%rip), %mm1
  pslld %mm1, %mm0
  movq %mm0, result+40(%rip)

  movq dwords(%rip), %mm0
  psrld count_32(%rip), %mm0
  movq %mm0, result+48(%rip)

  movq dwords(%rip), %mm0
  movq count_negative(%rip), %mm1
  psrad %mm1, %mm0
  movq %mm0, result+56(%rip)

  movq qword(%rip), %mm0
  movq count_63(%rip), %mm1
  psllq %mm1, %mm0
  movq %mm0, result+64(%rip)

  movq qword(%rip), %mm0
  psrlq count_64(%rip), %mm0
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

.section .data
.p2align 3
words:          .short 0x8001, 0x7fff, 0x8000, 0x0003
dwords:         .long 0x80000001, 0x7fffffff
qword:          .quad 0x8000000000000001
count_zero:     .quad 0
count_15:       .quad 15
count_16:       .quad 16
count_31:       .quad 31
count_32:       .quad 32
count_63:       .quad 63
count_64:       .quad 64
count_2pow32:   .quad 0x100000000
count_negative: .quad 0xffffffffffffffff
result:         .zero 80

.section .note.GNU-stack,"",@progbits
