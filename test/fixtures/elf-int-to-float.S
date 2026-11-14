# SPDX-License-Identifier: MIT
# Signed GPR-to-scalar-float conversions. Upper XMM lanes must retain the
# original destination bits. Inputs exercise signed i32/i64 and RNE ties.
.section .rodata
.balign 16
base_i32_f32:
  .long 0xdeadbeef, 0x11223344, 0x55667788, 0x99aabbcc
base_i64_f32:
  .long 0xa1b2c3d4, 0x10203040, 0x50607080, 0x90a0b0c0
base_i32_f64:
  .quad 0xfeedfacecafebeef, 0x1122334455667788
base_i64_f64:
  .quad 0x8877665544332211, 0x99aabbccddeeff00

.section .data
.balign 16
result_i32_f32:
  .zero 16
result_i64_f32:
  .zero 16
result_i32_f64:
  .zero 16
result_i64_f64:
  .zero 16

.section .text
.global _start
.type _start,@function
_start:
  # INT32_MIN + 1 rounds to INT32_MIN when represented as f32.
  movdqa base_i32_f32(%rip), %xmm0
  mov $-2147483647, %eax
  cvtsi2ss %eax, %xmm0
  movdqu %xmm0, result_i32_f32(%rip)
  cmpl $0xcf000000, result_i32_f32(%rip)
  jne fail
  cmpl $0x11223344, result_i32_f32+4(%rip)
  jne fail
  cmpl $0x55667788, result_i32_f32+8(%rip)
  jne fail
  cmpl $0x99aabbcc, result_i32_f32+12(%rip)
  jne fail

  # INT64_MIN is exactly representable as f32 and checks the signed i64 path.
  movdqa base_i64_f32(%rip), %xmm1
  movabs $0x8000000000000000, %rax
  cvtsi2ssq %rax, %xmm1
  movdqu %xmm1, result_i64_f32(%rip)
  cmpl $0xdf000000, result_i64_f32(%rip)
  jne fail
  cmpl $0x10203040, result_i64_f32+4(%rip)
  jne fail
  cmpl $0x50607080, result_i64_f32+8(%rip)
  jne fail
  cmpl $0x90a0b0c0, result_i64_f32+12(%rip)
  jne fail

  # Signed i32 is exactly representable as f64.
  movdqa base_i32_f64(%rip), %xmm2
  mov $-2147483647, %eax
  cvtsi2sd %eax, %xmm2
  movdqu %xmm2, result_i32_f64(%rip)
  movabs $0xc1dfffffffc00000, %rdx
  cmpq %rdx, result_i32_f64(%rip)
  jne fail
  movabs $0x1122334455667788, %rdx
  cmpq %rdx, result_i32_f64+8(%rip)
  jne fail

  # 2^53 + 1 is halfway between f64 values and rounds to even 2^53.
  movdqa base_i64_f64(%rip), %xmm3
  movabs $0x0020000000000001, %rax
  cvtsi2sdq %rax, %xmm3
  movdqu %xmm3, result_i64_f64(%rip)
  movabs $0x4340000000000000, %rdx
  cmpq %rdx, result_i64_f64(%rip)
  jne fail
  movabs $0x99aabbccddeeff00, %rdx
  cmpq %rdx, result_i64_f64+8(%rip)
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
