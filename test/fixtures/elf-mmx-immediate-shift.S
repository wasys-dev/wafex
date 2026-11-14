# SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
words:  .short 0x8001, 0x7fff, 0x8000, 0x0003
dwords: .long 0x80000001, 0x7fffffff
qword:  .quad 0x8000000000000001
result: .zero 8

.section .text
_start:
  # Zero shift, ordinary shift, and the all-zero out-of-range result.
  movq words(%rip), %mm0
  psllw $0, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  movq words(%rip), %mm0
  psllw $4, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  movq words(%rip), %mm0
  psllw $16, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  # Unsigned right shifts zero out of range; signed shifts saturate the count.
  movq words(%rip), %mm0
  psrlw $16, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  movq words(%rip), %mm0
  psraw $255, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  # 32-bit lane forms exercise the same 64-bit result width.
  movq dwords(%rip), %mm0
  psrad $4, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  movq dwords(%rip), %mm0
  psrld $32, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  # 64-bit lane forms cover the immediate VShlI/VUShrI path.
  movq qword(%rip), %mm0
  psllq $4, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  movq qword(%rip), %mm0
  psrlq $64, %mm0
  movq %mm0, result(%rip)
  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
