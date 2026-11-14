# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  mov $100, %eax
  xor %edx, %edx
  mov $7, %ecx
  div %ecx
  cmp $14, %eax
  jne fail
  cmp $2, %edx
  jne fail
  mov $-100, %eax
  cdq
  idiv %ecx
  cmp $-14, %eax
  jne fail
  cmp $-2, %edx
  jne fail
  mov $1, %edx
  xor %eax, %eax
  mov $3, %ecx
  div %ecx
  cmp $1431655765, %eax
  jne fail
  cmp $1, %edx
  jne fail
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
