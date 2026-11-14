# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  mov $-1, %rax
  mov $2, %rbx
  mul %rbx
  cmp $1, %rdx
  jne fail
  cmp $-2, %rax
  jne fail
  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
