# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  pcmpeqb %xmm0, %xmm0
  mov $0x3fc00000, %eax
  movd %eax, %xmm1
  movss %xmm1, %xmm0
  addss %xmm1, %xmm0
  mulss %xmm1, %xmm0
  subss %xmm1, %xmm0
  divss %xmm1, %xmm0
  movd %xmm0, %eax
  cmp $0x40000000, %eax
  jne fail
  movdqu %xmm0, result(%rip)
  cmpl $-1, result+4(%rip)
  jne fail
  cmpq $-1, result+8(%rip)
  jne fail
  pcmpeqb %xmm0, %xmm0
  movabs $0x3ff8000000000000, %rax
  movq %rax, %xmm1
  movsd %xmm1, %xmm0
  addsd %xmm1, %xmm0
  mulsd %xmm1, %xmm0
  subsd %xmm1, %xmm0
  divsd %xmm1, %xmm0
  movq %xmm0, %rax
  movabs $0x4000000000000000, %rdx
  cmp %rdx, %rax
  jne fail
  movdqu %xmm0, result(%rip)
  cmpq $-1, result+8(%rip)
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
result:
  .zero 16
.section .note.GNU-stack,"",@progbits
