# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  pcmpeqb %xmm0, %xmm0
  movss single(%rip), %xmm0
  movdqu %xmm0, whole(%rip)
  mov $0x3f800001, %eax
  cmp %rax, whole(%rip)
  jne fail
  cmpq $0, whole+8(%rip)
  jne fail
  movss %xmm0, partial(%rip)
  cmpl $0x3f800001, partial(%rip)
  jne fail
  cmpl $-1, partial+4(%rip)
  jne fail
  pcmpeqb %xmm0, %xmm0
  movsd double(%rip), %xmm0
  movdqu %xmm0, whole(%rip)
  movabs $0x7ff8000000000001, %rax
  cmp %rax, whole(%rip)
  jne fail
  cmpq $0, whole+8(%rip)
  jne fail
  movsd %xmm0, partial(%rip)
  cmp %rax, partial(%rip)
  jne fail
  cmpq $-1, partial+8(%rip)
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
single:
  .long 0x3f800001
double:
  .quad 0x7ff8000000000001
whole:
  .zero 16
partial:
  .quad -1, -1
.section .note.GNU-stack,"",@progbits
