# SPDX-License-Identifier: MIT
.section .rodata
.p2align 4
source_f32:
  .long 0x41100000, 0x3f800000, 0x40000000, 0x40400000
source_f64:
  .quad 0x4022000000000000, 0x4000000000000000
destination_f32:
  .long 0x40800000, 0x40a00000, 0x40c00000, 0x40e00000
destination_f64:
  .quad 0x4000000000000000, 0x4010000000000000

.section .data
.p2align 4
output:
  .zero 32

.section .text
.global _start
.type _start,@function
_start:
  movups source_f32(%rip), %xmm1
  movups destination_f32(%rip), %xmm0
  sqrtss %xmm1, %xmm0
  movups %xmm0, output(%rip)
  movupd source_f64(%rip), %xmm3
  movupd destination_f64(%rip), %xmm2
  sqrtsd %xmm3, %xmm2
  movupd %xmm2, output+16(%rip)
  mov $1, %eax
  mov $1, %edi
  lea output(%rip), %rsi
  mov $32, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
