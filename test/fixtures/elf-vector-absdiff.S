# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 4
left:   .byte 0, 255, 1, 254, 2, 253, 3, 252, 4, 251, 5, 250, 6, 249, 7, 248
right:  .byte 255, 0, 254, 1, 253, 2, 252, 3, 251, 4, 250, 5, 249, 6, 248, 7
mmx_left:  .quad 0x00ff10ef20df30cf
mmx_right: .quad 0xff0011ee22dd33cc
result: .zero 16

.section .text
_start:
  # XMM PSADBW consumes both halves and writes one sum per 64-bit lane.
  movdqu left(%rip), %xmm0
  movdqu right(%rip), %xmm1
  psadbw %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  # The MMX form covers the 64-bit source form as well.
  movq mmx_left(%rip), %mm0
  movq mmx_right(%rip), %mm1
  psadbw %mm1, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  # Exercise each MPSADBW immediate selection, including source lanes at the
  # high end of the vector, and stream the exact native result for comparison.
  movdqu left(%rip), %xmm0
  movdqu right(%rip), %xmm1
  mpsadbw $0, %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $16, %edx
  syscall

  movdqu left(%rip), %xmm0
  movdqu right(%rip), %xmm1
  mpsadbw $7, %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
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
