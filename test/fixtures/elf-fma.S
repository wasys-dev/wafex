# SPDX-License-Identifier: MIT
.intel_syntax noprefix
.global _start
.type _start,@function

.section .rodata
.p2align 4
mxcsr_nearest:
  .long 0x1f80
f32_add_dest: .long 0x3f800000, 0x40000000, 0x40400000, 0x40800000
f32_add_src1: .long 0x40000000, 0x40400000, 0x40800000, 0x40a00000
f32_add_src2: .long 0x40400000, 0x40800000, 0x40a00000, 0x40c00000
f32_sub_dest: .long 0x40000000, 0x40400000, 0x40800000, 0x40a00000
f32_sub_src1: .long 0x40400000, 0x40800000, 0x40a00000, 0x40c00000
f32_sub_src2: .long 0x3f800000, 0x40000000, 0x40400000, 0x40800000
f64_nmadd_dest: .quad 0x4000000000000000, 0x4008000000000000
f64_nmadd_src1: .quad 0x3ff0000000000000, 0x4000000000000000
f64_nmadd_src2: .quad 0x4010000000000000, 0x4014000000000000
f64_nmsub_dest: .quad 0x3ff0000000000000, 0x4000000000000000
f64_nmsub_src1: .quad 0x4000000000000000, 0x4008000000000000
f64_nmsub_src2: .quad 0x4010000000000000, 0x4014000000000000

# Fused result: (1 + 2^-23) * (1 - 2^-23) - 1 = -2^-46.
scalar_f32_dest: .long 0xbf800000, 0xdeadbeef, 0x12345678, 0x9abcdef0
scalar_f32_src1: .long 0x3f800001, 0x11111111, 0x22222222, 0x33333333
scalar_f32_src2: .long 0x3f7ffffe, 0x44444444, 0x55555555, 0x66666666

# Fused result: (1 + 2^-52) * (1 - 2^-52) - 1 = -2^-104.
scalar_f64_dest: .quad 0xbff0000000000000, 0x1111222233334444
scalar_f64_src1: .quad 0x3ff0000000000001, 0xaaaabbbbccccdddd
scalar_f64_src2: .quad 0x3feffffffffffffe, 0x5555666677778888

# Exact halfway case rounds to 1.0 and sets only MXCSR.PE.
scalar_f32_inexact_dest: .long 0x33800000, 0xdeadbeef, 0x12345678, 0x9abcdef0
scalar_f32_inexact_src1: .long 0x3f800000, 0x11111111, 0x22222222, 0x33333333
scalar_f32_inexact_src2: .long 0x3f800000, 0x44444444, 0x55555555, 0x66666666

.section .data
.p2align 4
f32_add_result: .zero 16
f32_sub_result: .zero 16
f64_nmadd_result: .zero 16
f64_nmsub_result: .zero 16
scalar_f32_result: .zero 16
scalar_f64_result: .zero 16
scalar_f32_inexact_result: .zero 16
mxcsr_after_exact: .long 0
mxcsr_after_inexact: .long 0

.section .text
_start:
  ldmxcsr DWORD PTR [rip + mxcsr_nearest]

  # Packed f32 add: src1 * src2 + dest.
  vmovdqu xmm0, XMMWORD PTR [rip + f32_add_dest]
  vmovdqu xmm1, XMMWORD PTR [rip + f32_add_src1]
  vmovdqu xmm2, XMMWORD PTR [rip + f32_add_src2]
  vfmadd231ps xmm0, xmm1, xmm2
  vmovdqu XMMWORD PTR [rip + f32_add_result], xmm0

  # Packed f32 subtract: src1 * dest - src2.
  vmovdqu xmm0, XMMWORD PTR [rip + f32_sub_dest]
  vmovdqu xmm1, XMMWORD PTR [rip + f32_sub_src1]
  vmovdqu xmm2, XMMWORD PTR [rip + f32_sub_src2]
  vfmsub213ps xmm0, xmm1, xmm2
  vmovdqu XMMWORD PTR [rip + f32_sub_result], xmm0

  # Packed f64 negated add: -(dest * src2) + src1.
  vmovdqu xmm0, XMMWORD PTR [rip + f64_nmadd_dest]
  vmovdqu xmm1, XMMWORD PTR [rip + f64_nmadd_src1]
  vmovdqu xmm2, XMMWORD PTR [rip + f64_nmadd_src2]
  vfnmadd132pd xmm0, xmm1, xmm2
  vmovdqu XMMWORD PTR [rip + f64_nmadd_result], xmm0

  # Packed f64 negated subtract: -(src1 * src2) - dest.
  vmovdqu xmm0, XMMWORD PTR [rip + f64_nmsub_dest]
  vmovdqu xmm1, XMMWORD PTR [rip + f64_nmsub_src1]
  vmovdqu xmm2, XMMWORD PTR [rip + f64_nmsub_src2]
  vfnmsub231pd xmm0, xmm1, xmm2
  vmovdqu XMMWORD PTR [rip + f64_nmsub_result], xmm0

  # Scalar single-rounding f32 and scalar upper-lane preservation.
  vmovdqu xmm0, XMMWORD PTR [rip + scalar_f32_dest]
  vmovdqu xmm1, XMMWORD PTR [rip + scalar_f32_src1]
  vmovdqu xmm2, XMMWORD PTR [rip + scalar_f32_src2]
  vfmadd231ss xmm0, xmm1, xmm2
  vmovdqu XMMWORD PTR [rip + scalar_f32_result], xmm0

  # Scalar single-rounding f64 and upper qword preservation.
  vmovdqu xmm0, XMMWORD PTR [rip + scalar_f64_dest]
  vmovdqu xmm1, XMMWORD PTR [rip + scalar_f64_src1]
  vmovdqu xmm2, XMMWORD PTR [rip + scalar_f64_src2]
  vfmadd231sd xmm0, xmm1, xmm2
  vmovdqu XMMWORD PTR [rip + scalar_f64_result], xmm0

  stmxcsr DWORD PTR [rip + mxcsr_after_exact]

  # A masked inexact result must retain the rounded bits and set PE sticky.
  ldmxcsr DWORD PTR [rip + mxcsr_nearest]
  vmovdqu xmm0, XMMWORD PTR [rip + scalar_f32_inexact_dest]
  vmovdqu xmm1, XMMWORD PTR [rip + scalar_f32_inexact_src1]
  vmovdqu xmm2, XMMWORD PTR [rip + scalar_f32_inexact_src2]
  vfmadd231ss xmm0, xmm1, xmm2
  vmovdqu XMMWORD PTR [rip + scalar_f32_inexact_result], xmm0
  stmxcsr DWORD PTR [rip + mxcsr_after_inexact]

  # Check exact packed results.
  mov rax, 0x4160000040e00000
  cmp QWORD PTR [rip + f32_add_result], rax
  jne fail
  mov rax, 0x4208000041b80000
  cmp QWORD PTR [rip + f32_add_result + 8], rax
  jne fail
  mov rax, 0x4120000040a00000
  cmp QWORD PTR [rip + f32_sub_result], rax
  jne fail
  mov rax, 0x41d0000041880000
  cmp QWORD PTR [rip + f32_sub_result + 8], rax
  jne fail
  mov rax, 0xc01c000000000000
  cmp QWORD PTR [rip + f64_nmadd_result], rax
  jne fail
  mov rax, 0xc02a000000000000
  cmp QWORD PTR [rip + f64_nmadd_result + 8], rax
  jne fail
  mov rax, 0xc022000000000000
  cmp QWORD PTR [rip + f64_nmsub_result], rax
  jne fail
  mov rax, 0xc031000000000000
  cmp QWORD PTR [rip + f64_nmsub_result + 8], rax
  jne fail

  # The exact fused low results distinguish FMA from separate multiply/add.
  cmp DWORD PTR [rip + scalar_f32_result], 0xa8800000
  jne fail
  mov rax, 0xb970000000000000
  cmp QWORD PTR [rip + scalar_f64_result], rax
  jne fail

  # Scalar FMA copies the non-result lanes from the original destination.
  mov rax, 0x12345678deadbeef
  cmp QWORD PTR [rip + scalar_f32_result + 4], rax
  jne fail
  mov rax, 0x1111222233334444
  cmp QWORD PTR [rip + scalar_f64_result + 8], rax
  jne fail

  cmp DWORD PTR [rip + mxcsr_after_exact], 0x1f80
  jne fail
  cmp DWORD PTR [rip + scalar_f32_inexact_result], 0x3f800000
  jne fail
  cmp DWORD PTR [rip + mxcsr_after_inexact], 0x1fa0
  jne fail

  mov eax, 1
  mov edi, 1
  lea rsi, [rip + fma_success_token]
  mov edx, 7
  syscall
  mov eax, 60
  mov edi, 7
  syscall

fail:
  mov eax, 60
  mov edi, 1
  syscall
.size _start, .-_start

.section .rodata
fma_success_token: .ascii "FMA_OK\n"
.section .note.GNU-stack,"",@progbits
