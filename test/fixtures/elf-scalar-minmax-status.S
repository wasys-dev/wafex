# SPDX-License-Identifier: MIT
# Verify scalar MIN/MAX DAZ behavior and masked MXCSR sticky flags.
# Unmasked floating-point exceptions are outside this fixture's coverage.

.section .rodata
.balign 16
f32_pos_sub:
  .long 0x00000001, 0x10203040, 0x50607080, 0x90a0b0c0
f32_neg_sub:
  .long 0x80000001, 0x11223344, 0x55667788, 0x99aabbcc
f32_zero:
  .long 0x00000000, 0x22334455, 0x66778899, 0xaabbccdd
f32_negzero:
  .long 0x80000000, 0x33445566, 0x778899aa, 0xbbccddee
f32_one:
  .long 0x3f800000, 0x44556677, 0x8899aabb, 0xccddeeff
f32_qnan:
  .long 0x7fc12345, 0x55667788, 0x99aabbcc, 0xddeeff00
f32_snan:
  .long 0x7f812345, 0x66778899, 0xaabbccdd, 0xeeff0011

.balign 16
f64_pos_sub:
  .quad 0x0000000000000001, 0x1020304050607080
f64_neg_sub:
  .quad 0x8000000000000001, 0x1122334455667788
f64_neg_one:
  .quad 0xbff0000000000000, 0x2233445566778899
f64_zero:
  .quad 0x0000000000000000, 0x33445566778899aa
f64_negzero:
  .quad 0x8000000000000000, 0x445566778899aabb
f64_one:
  .quad 0x3ff0000000000000, 0x5566778899aabbcc
f64_qnan:
  .quad 0x7ff8123456789abc, 0x66778899aabbccdd
f64_snan:
  .quad 0x7ff0123456789abc, 0x778899aabbccdde0

mxcsr_clean:
  .long 0x00001f80
mxcsr_daz:
  .long 0x00001fc0
mxcsr_existing_pe:
  .long 0x00001fa0

.section .data
mxcsr_result:
  .long 0

.macro CHECK_STATUS expected
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro TEST_F32 instruction, lhs, rhs, control, expected_bits, expected_flags
  ldmxcsr \control(%rip)
  movdqu \lhs(%rip), %xmm0
  movdqu \rhs(%rip), %xmm1
  \instruction %xmm1, %xmm0
  movd %xmm0, %eax
  cmpl $\expected_bits, %eax
  jne .Lfail
  CHECK_STATUS \expected_flags
.endm

.macro TEST_F64 instruction, lhs, rhs, control, expected_bits, expected_flags
  ldmxcsr \control(%rip)
  movdqu \lhs(%rip), %xmm0
  movdqu \rhs(%rip), %xmm1
  \instruction %xmm1, %xmm0
  movq %xmm0, %rax
  movabsq $\expected_bits, %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_STATUS \expected_flags
.endm

.section .text
.global _start
.type _start,@function
_start:
  # Both qNaN and sNaN set IE. An unordered comparison returns source2 bits.
  TEST_F32 minss, f32_qnan, f32_one, mxcsr_clean, 0x3f800000, 0x01
  TEST_F32 maxss, f32_one, f32_snan, mxcsr_clean, 0x7f812345, 0x01
  TEST_F64 minsd, f64_one, f64_qnan, mxcsr_clean, 0x7ff8123456789abc, 0x01
  TEST_F64 maxsd, f64_snan, f64_one, mxcsr_clean, 0x3ff0000000000000, 0x01

  # With DAZ clear, denormal inputs set DE and remain denormal.
  TEST_F32 maxss, f32_pos_sub, f32_zero, mxcsr_clean, 0x00000001, 0x02
  TEST_F32 minss, f32_zero, f32_neg_sub, mxcsr_clean, 0x80000001, 0x02
  TEST_F64 maxsd, f64_neg_sub, f64_neg_one, mxcsr_clean, 0x8000000000000001, 0x02

  # With DAZ set, subnormal inputs become signed zero in comparison and output.
  TEST_F32 minss, f32_zero, f32_neg_sub, mxcsr_daz, 0x80000000, 0x00
  TEST_F64 maxsd, f64_neg_sub, f64_neg_one, mxcsr_daz, 0x8000000000000000, 0x00

  # A NaN suppresses DE when the other source is denormal; IE remains sticky.
  TEST_F32 maxss, f32_qnan, f32_pos_sub, mxcsr_clean, 0x00000001, 0x01
  TEST_F64 minsd, f64_pos_sub, f64_qnan, mxcsr_clean, 0x7ff8123456789abc, 0x01

  # Existing sticky status bits survive a normal operation.
  TEST_F32 minss, f32_one, f32_one, mxcsr_existing_pe, 0x3f800000, 0x20

  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
