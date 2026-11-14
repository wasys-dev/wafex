# SPDX-License-Identifier: MIT
.section .data
.p2align 4
source_f32:
  .long 0x3f800000, 0x40800000, 0x41100000, 0x41800000
source_f64:
  .quad 0x4010000000000000, 0x4022000000000000
output:
  .zero 32

.section .text
.global _start
.type _start,@function
_start:
  movaps source_f32(%rip), %xmm0
  sqrtps %xmm0, %xmm0
  movaps %xmm0, output(%rip)
  movapd source_f64(%rip), %xmm0
  sqrtpd %xmm0, %xmm0
  movapd %xmm0, output+16(%rip)
  mov $1, %eax
  mov $1, %edi
  lea output(%rip), %rsi
  mov $32, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
