# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  # New blocks must handle a runtime high half, independently of the
  # register allocator's adjacent zero/sign-extension optimization.
  xor %edx, %edx
  mov $100, %eax
  mov $3, %ecx
  jmp 1f
1:
  divq %rcx
  cmp $33, %rax
  jne fail
  cmp $1, %rdx
  jne fail
  mov $-1, %rdx
  mov $-9, %rax
  idivq %rdx
  cmp $9, %rax
  jne fail
  test %rdx, %rdx
  jne fail
  xor %edx, %edx
  mov $17, %eax
  divq %rax
  cmp $1, %rax
  jne fail
  test %rdx, %rdx
  jne fail
  mov $1, %edx
  xor %eax, %eax
  mov $3, %ecx
  div %rcx
  movabs $0x5555555555555555, %r8
  cmp %r8, %rax
  jne fail
  cmp $1, %rdx
  jne fail
  mov $-100, %rax
  cqo
  mov $7, %ecx
  idiv %rcx
  cmp $-14, %rax
  jne fail
  cmp $-2, %rdx
  jne fail
  movabs $0x8000000000000000, %rax
  cqo
  mov $1, %ecx
  idiv %rcx
  movabs $0x8000000000000000, %r8
  cmp %r8, %rax
  jne fail
  test %rdx, %rdx
  jne fail
  movabs $0x8000000000000000, %rax
  cqo
  mov %rax, %rcx
  idiv %rcx
  cmp $1, %rax
  jne fail
  test %rdx, %rdx
  jne fail
  movabs $0x8000000000000000, %rax
  xor %edx, %edx
  mov $-1, %rcx
  idiv %rcx
  movabs $0x8000000000000000, %r8
  cmp %r8, %rax
  jne fail
  test %rdx, %rdx
  jne fail
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
