# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  rdtsc
  shl $32, %rdx
  or %rdx, %rax
  mov %rax, %r8
  test %r8, %r8
  jz fail
  rdtscp
  shl $32, %rdx
  or %rdx, %rax
  cmp %r8, %rax
  jb fail
  mov %rcx, %rdx
  shr $32, %rdx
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
