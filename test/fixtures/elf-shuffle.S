# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  movdqu source(%rip), %xmm0
  pshufb indices(%rip), %xmm0
  movdqu %xmm0, result(%rip)
  movabs $0x07060500030f0000, %rax
  cmp %rax, result(%rip)
  jne fail
  movabs $0x08090a0b0c0d0e0f, %rax
  cmp %rax, result+8(%rip)
  jne fail
  movdqu destination(%rip), %xmm0
  movdqu source(%rip), %xmm1
  palignr $17, %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  movabs $0x1817161514131211, %rax
  cmp %rax, result(%rip)
  jne fail
  movabs $0x001f1e1d1c1b1a19, %rax
  cmp %rax, result+8(%rip)
  jne fail
  movdqu destination(%rip), %xmm0
  punpcklbw %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  movabs $0x0313021201110010, %rax
  cmp %rax, result(%rip)
  jne fail
  movabs $0x0717061605150414, %rax
  cmp %rax, result+8(%rip)
  jne fail
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.data
.balign 16
source:
  .byte 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
destination:
  .byte 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
indices:
  .byte 0x80, 0x10, 0x1f, 0x03, 0x84, 0x15, 0x06, 0x07
  .byte 15, 14, 13, 12, 11, 10, 9, 8
result:
  .zero 16
.section .note.GNU-stack,"",@progbits
