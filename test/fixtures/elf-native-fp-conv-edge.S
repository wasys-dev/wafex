# SPDX-License-Identifier: MIT
# Baseline x86-64+SSE2 regression fixture for MXCSR sticky-flag preservation on
# scalar/packed FP conversions under 0x1F80 (default) and 0x9FC0 (FTZ+DAZ+RNE).
# Exit code 0 = all cases pass; 1..18 = failing case number.
.section .rodata
.balign 16
mxcsr_1f80:
  .long 0x1f80
mxcsr_9fc0:
  .long 0x9fc0

.balign 16
f64_1_5:
  .quad 0x3ff8000000000000, 0x0000000000000000
f64_qnan:
  .quad 0x7ff8123456789abc, 0x0000000000000000
f64_1e30:
  .quad 0x46293e5939a08cea, 0x0000000000000000
f32_1_5:
  .long 0x3fc00000, 0x00000000, 0x00000000, 0x00000000
f32_subnorm:
  .long 0x00000001, 0x00000000, 0x00000000, 0x00000000
i32x4_inexact:
  .long 0x01000001, 0x00000001, 0x00000002, 0x00000003
f32x4_frac:
  .long 0x3fc00000, 0x40000000, 0x40400000, 0x40800000
f32x4_qnan:
  .long 0x7fc12345, 0x40000000, 0x40400000, 0x40800000
f64x2_mixed:
  .quad 0x3ff8000000000000, 0x7ff8123456789abc
f64x2_halfway:
  .quad 0x3ff0000010000000, 0x3ff0000000000000
f64x2_tiny:
  .quad 0x380fffffe0000000, 0x3ff0000000000000
f32x4_snan:
  .long 0x7f812345, 0x3f800000, 0x00000000, 0x00000000
base_sd2ss:
  .long 0xa1b2c3d4, 0x12345678, 0x9abcdef0, 0x0badc0de
base_ss2sd:
  .quad 0xfeedfacecafebeef, 0x1122334455667788

.section .data
.balign 16
observed_mxcsr:
  .long 0
.balign 16
observed_vec:
  .zero 16

.section .text
.global _start
.type _start,@function

.macro CHECK_FLAGS expected, err
  stmxcsr observed_mxcsr(%rip)
  movl observed_mxcsr(%rip), %ecx
  andl $0x3f, %ecx
  cmpl $\expected, %ecx
  jne .Lfail_\err
.endm

_start:
  # Case 1: cvttsd2si (0x1F80) 1.5 -> 1, PE
  ldmxcsr mxcsr_1f80(%rip)
  movsd f64_1_5(%rip), %xmm0
  cvttsd2si %xmm0, %eax
  cmpl $1, %eax
  jne .Lfail_1
  CHECK_FLAGS 0x20, 1

  # Case 2: cvttsd2si (0x1F80) qNaN -> 0x80000000, IE
  ldmxcsr mxcsr_1f80(%rip)
  movsd f64_qnan(%rip), %xmm0
  cvttsd2si %xmm0, %eax
  cmpl $0x80000000, %eax
  jne .Lfail_2
  CHECK_FLAGS 0x01, 2

  # Case 3: cvttss2si (0x1F80) 1.5f -> 1, PE
  ldmxcsr mxcsr_1f80(%rip)
  movss f32_1_5(%rip), %xmm0
  cvttss2si %xmm0, %eax
  cmpl $1, %eax
  jne .Lfail_3
  CHECK_FLAGS 0x20, 3

  # Case 4: cvttss2si (0x9FC0) f32 subnormal -> 0, no flags (DAZ)
  ldmxcsr mxcsr_9fc0(%rip)
  movss f32_subnorm(%rip), %xmm0
  cvttss2si %xmm0, %eax
  testl %eax, %eax
  jne .Lfail_4
  CHECK_FLAGS 0x00, 4

  # Case 5: cvtsd2si (0x1F80) 1.5 -> 2, PE
  ldmxcsr mxcsr_1f80(%rip)
  movsd f64_1_5(%rip), %xmm0
  cvtsd2si %xmm0, %eax
  cmpl $2, %eax
  jne .Lfail_5
  CHECK_FLAGS 0x20, 5

  # Case 6: cvtsd2si (0x1F80) 1e30 -> 0x80000000, IE
  ldmxcsr mxcsr_1f80(%rip)
  movsd f64_1e30(%rip), %xmm0
  cvtsd2si %xmm0, %eax
  cmpl $0x80000000, %eax
  jne .Lfail_6
  CHECK_FLAGS 0x01, 6

  # Case 7: cvtsi2ss (0x1F80) 0x01000001 -> 0x4b800000, PE
  ldmxcsr mxcsr_1f80(%rip)
  xorps %xmm0, %xmm0
  movl $0x01000001, %eax
  cvtsi2ss %eax, %xmm0
  movd %xmm0, %eax
  cmpl $0x4b800000, %eax
  jne .Lfail_7
  CHECK_FLAGS 0x20, 7

  # Case 8: cvtsi2sd (0x1F80) 0x0020000000000001 -> 0x4340000000000000, PE
  ldmxcsr mxcsr_1f80(%rip)
  xorpd %xmm0, %xmm0
  movabs $0x0020000000000001, %rax
  cvtsi2sd %rax, %xmm0
  movq %xmm0, %rax
  movabs $0x4340000000000000, %rdx
  cmpq %rdx, %rax
  jne .Lfail_8
  CHECK_FLAGS 0x20, 8

  # Case 9: cvtdq2ps (0x1F80) lane0=0x01000001 -> 0x4b800000, PE
  ldmxcsr mxcsr_1f80(%rip)
  movdqa i32x4_inexact(%rip), %xmm0
  cvtdq2ps %xmm0, %xmm1
  movdqa %xmm1, observed_vec(%rip)
  cmpl $0x4b800000, observed_vec(%rip)
  jne .Lfail_9
  CHECK_FLAGS 0x20, 9

  # Case 10: cvttps2dq (0x1F80) {1.5, 2, 3, 4} -> {1, 2, 3, 4}, PE
  ldmxcsr mxcsr_1f80(%rip)
  movaps f32x4_frac(%rip), %xmm0
  cvttps2dq %xmm0, %xmm1
  movdqa %xmm1, observed_vec(%rip)
  cmpl $1, observed_vec(%rip)
  jne .Lfail_10
  CHECK_FLAGS 0x20, 10

  # Case 11: cvttps2dq (0x1F80) {qNaN, 2, 3, 4} -> {0x80000000, 2, 3, 4}, IE
  ldmxcsr mxcsr_1f80(%rip)
  movaps f32x4_qnan(%rip), %xmm0
  cvttps2dq %xmm0, %xmm1
  movdqa %xmm1, observed_vec(%rip)
  cmpl $0x80000000, observed_vec(%rip)
  jne .Lfail_11
  CHECK_FLAGS 0x01, 11

  # Case 12: cvtps2dq (0x1F80) {1.5, 2, 3, 4} -> {2, 2, 3, 4}, PE
  ldmxcsr mxcsr_1f80(%rip)
  movaps f32x4_frac(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  movdqa %xmm1, observed_vec(%rip)
  cmpl $2, observed_vec(%rip)
  jne .Lfail_12
  CHECK_FLAGS 0x20, 12

  # Case 13: cvttpd2dq (0x1F80) {1.5, qNaN} -> {1, 0x80000000, 0, 0}, IE|PE
  ldmxcsr mxcsr_1f80(%rip)
  movapd f64x2_mixed(%rip), %xmm0
  cvttpd2dq %xmm0, %xmm1
  movdqa %xmm1, observed_vec(%rip)
  cmpl $1, observed_vec(%rip)
  jne .Lfail_13
  cmpl $0x80000000, observed_vec+4(%rip)
  jne .Lfail_13
  CHECK_FLAGS 0x21, 13

  # Case 14: cvtpd2ps (0x1F80) {1+2^-24, 1.0} -> {1.0f, 1.0f, 0, 0}, PE
  ldmxcsr mxcsr_1f80(%rip)
  movapd f64x2_halfway(%rip), %xmm0
  cvtpd2ps %xmm0, %xmm1
  movdqa %xmm1, observed_vec(%rip)
  cmpl $0x3f800000, observed_vec(%rip)
  jne .Lfail_14
  CHECK_FLAGS 0x20, 14

  # Case 15: cvtpd2ps (0x9FC0) {FLT_MIN*(1-2^-24), 1.0} -> {0.0f, 1.0f, 0, 0}, UE|PE
  ldmxcsr mxcsr_9fc0(%rip)
  movapd f64x2_tiny(%rip), %xmm0
  cvtpd2ps %xmm0, %xmm1
  movdqa %xmm1, observed_vec(%rip)
  cmpl $0x00000000, observed_vec(%rip)
  jne .Lfail_15
  CHECK_FLAGS 0x30, 15

  # Case 16: cvtps2pd (0x9FC0) {sNaN 0x7f812345, 1.0f} -> {qNaN, 1.0}, IE
  ldmxcsr mxcsr_9fc0(%rip)
  movaps f32x4_snan(%rip), %xmm0
  cvtps2pd %xmm0, %xmm1
  movdqa %xmm1, observed_vec(%rip)
  movabs $0x7ff82468a0000000, %rax
  cmpq %rax, observed_vec(%rip)
  jne .Lfail_16
  CHECK_FLAGS 0x01, 16

  # Case 17: cvtsd2ss (0x1F80) 1+2^-24 preserving upper lanes -> 1.0f, PE
  ldmxcsr mxcsr_1f80(%rip)
  movaps base_sd2ss(%rip), %xmm0
  movapd f64x2_halfway(%rip), %xmm1
  cvtsd2ss %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  cmpl $0x3f800000, observed_vec(%rip)
  jne .Lfail_17
  cmpl $0x12345678, observed_vec+4(%rip)
  jne .Lfail_17
  CHECK_FLAGS 0x20, 17

  # Case 18: cvtss2sd (0x9FC0) sNaN preserving upper lane -> qNaN, IE
  ldmxcsr mxcsr_9fc0(%rip)
  movapd base_ss2sd(%rip), %xmm0
  movaps f32x4_snan(%rip), %xmm1
  cvtss2sd %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  movabs $0x7ff82468a0000000, %rax
  cmpq %rax, observed_vec(%rip)
  jne .Lfail_18
  movabs $0x1122334455667788, %rax
  cmpq %rax, observed_vec+8(%rip)
  jne .Lfail_18
  CHECK_FLAGS 0x01, 18

  xorl %edi, %edi
  jmp .Lexit

.irp n, 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18
.Lfail_\n:
  movl $\n, %edi
  jmp .Lexit
.endr

.Lexit:
  movl $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
