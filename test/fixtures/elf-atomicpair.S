# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  lea pair(%rip), %rsi
  mov $1, %eax
  mov $2, %edx
  mov $3, %ebx
  mov $4, %ecx
  lock cmpxchg8b (%rsi)
  jne fail
  cmpl $3, (%rsi)
  jne fail
  cmpl $4, 4(%rsi)
  jne fail
  mov $1, %eax
  mov $2, %edx
  lock cmpxchg8b (%rsi)
  je fail
  cmp $3, %eax
  jne fail
  cmp $4, %edx
  jne fail
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.data
.balign 8
pair:
  .long 1, 2
.section .note.GNU-stack,"",@progbits
