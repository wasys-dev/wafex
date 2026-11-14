// SPDX-License-Identifier: MIT
.global _start
.type _start,@function
.section .data
.p2align 3
input_low:
  .short 1000, -2000, 3000, -4000
input_high:
  .short 16384, 8192, -16384, -8192
expected:
  .short 250, -250, -750, 500
result:
  .zero 8

.section .text
_start:
  movq input_low(%rip), %mm0
  movq input_high(%rip), %mm1
  // 3DNow! PMULHRW (0F 0F /r B7) lowers through VUShrNI with a 16-bit shift.
  .byte 0x0f, 0x0f, 0xc1, 0xb7
  movq %mm0, result(%rip)

  mov $1, %eax
  mov $1, %edi
  lea result(%rip), %rsi
  mov $8, %edx
  syscall

  movq result(%rip), %rax
  cmpq expected(%rip), %rax
  jne fail
  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
