# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  lea buffer(%rip), %rdi
  mov $97, %eax
  mov $8, %ecx
  rep stosb
  lea source(%rip), %rsi
  lea buffer+8(%rip), %rdi
  mov $8, %ecx
  rep movsb
  std
  lea buffer+15(%rip), %rdi
  mov $122, %eax
  mov $2, %ecx
  rep stosb
  cld
  mov $1, %edi
  lea buffer(%rip), %rsi
  mov $16, %edx
  mov $1, %eax
  syscall
  xor %edi, %edi
  mov $60, %eax
  syscall
.data
source:
  .ascii "string!\n"
buffer:
  .zero 16
.section .note.GNU-stack,"",@progbits
