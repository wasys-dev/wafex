# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  cmpq $1, (%rsp)
  jne fail
  mov 8(%rsp), %rdi
  test %rdi, %rdi
  jz fail
  cmpb $0, (%rdi)
  je fail
  cmpq $0, 16(%rsp)
  jne fail
  lea 24(%rsp), %rsi
environment:
  mov (%rsi), %rax
  add $8, %rsi
  test %rax, %rax
  jne environment
  xor %r12d, %r12d
auxiliary:
  mov (%rsi), %rax
  mov 8(%rsi), %rdx
  add $16, %rsi
  test %rax, %rax
  jz finished
  cmp $4, %rax
  je phent
  cmp $5, %rax
  je phnum
  cmp $6, %rax
  je pagesize
  cmp $9, %rax
  je entry
  cmp $25, %rax
  je random
  cmp $31, %rax
  jne auxiliary
  cmpb $0, (%rdx)
  je fail
  or $32, %r12d
  jmp auxiliary
phent:
  cmp $56, %rdx
  jne fail
  or $1, %r12d
  jmp auxiliary
phnum:
  test %rdx, %rdx
  jz fail
  or $2, %r12d
  jmp auxiliary
pagesize:
  cmp $4096, %rdx
  jne fail
  or $4, %r12d
  jmp auxiliary
entry:
  lea _start(%rip), %rcx
  cmp %rcx, %rdx
  jne fail
  or $8, %r12d
  jmp auxiliary
random:
  test %rdx, %rdx
  jz fail
  mov (%rdx), %rcx
  mov 8(%rdx), %rcx
  or $16, %r12d
  jmp auxiliary
finished:
  cmp $63, %r12d
  jne fail
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
