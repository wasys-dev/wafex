# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  movabs $0x8000000000000001, %rax
  popcnt %rax, %rbx
  cmp $2, %rbx
  jne fail
  bsf %rax, %rcx
  test %rcx, %rcx
  jne fail
  bsr %rax, %rdx
  cmp $63, %rdx
  jne fail
  bswap %rax
  movabs $0x0100000000000080, %r8
  cmp %r8, %rax
  jne fail
  neg %rbx
  cmp $-2, %rbx
  jne fail
  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
