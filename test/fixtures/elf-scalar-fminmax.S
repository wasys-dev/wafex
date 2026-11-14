# SPDX-License-Identifier: MIT
# Verify scalar MINSS/MINSD select raw source bits for unordered/equal values
# and preserve all upper lanes from the first source operand.
.section .rodata
.balign 16
f32_one:
  .long 0x3f800000, 0x89abcdef, 0x01234567, 0xdeadbeef
f32_two:
  .long 0x40000000, 0x76543210, 0xfedcba98, 0x13579bdf
f32_expect_one:
  .long 0x3f800000, 0x89abcdef, 0x01234567, 0xdeadbeef
f32_expect_two_from_one:
  .long 0x40000000, 0x89abcdef, 0x01234567, 0xdeadbeef
f32_three:
  .long 0x40400000, 0x11223344, 0x55667788, 0x99aabbcc
f32_two_for_three:
  .long 0x40000000, 0xcafebabe, 0xdeadbeef, 0xfeedface
f32_expect_two_from_three:
  .long 0x40000000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_three:
  .long 0x40400000, 0x11223344, 0x55667788, 0x99aabbcc
f32_nan_a:
  .long 0x7fc12345, 0xa1a2a3a4, 0xb1b2b3b4, 0xc1c2c3c4
f32_num_2_5:
  .long 0x40200000, 0x01020304, 0x11121314, 0x21222324
f32_expect_2_5_from_nan:
  .long 0x40200000, 0xa1a2a3a4, 0xb1b2b3b4, 0xc1c2c3c4
f32_nan_b:
  .long 0x7fc54321, 0xd1d2d3d4, 0xe1e2e3e4, 0xf1f2f3f4
f32_expect_nan_b_from_num:
  .long 0x7fc54321, 0x01020304, 0x11121314, 0x21222324
f32_expect_nan_b_from_nan:
  .long 0x7fc54321, 0xa1a2a3a4, 0xb1b2b3b4, 0xc1c2c3c4
f32_poszero:
  .long 0x00000000, 0x12345678, 0x9abcdef0, 0x0badcafe
f32_negzero:
  .long 0x80000000, 0xfedcba98, 0x76543210, 0xdeadbeef
f32_expect_negzero_from_pos:
  .long 0x80000000, 0x12345678, 0x9abcdef0, 0x0badcafe
f32_expect_poszero_from_neg:
  .long 0x00000000, 0xfedcba98, 0x76543210, 0xdeadbeef

.balign 16
f64_one:
  .quad 0x3ff0000000000000, 0x1122334455667788
f64_two:
  .quad 0x4000000000000000, 0x8877665544332211
f64_expect_one:
  .quad 0x3ff0000000000000, 0x1122334455667788
f64_expect_two_from_one:
  .quad 0x4000000000000000, 0x1122334455667788
f64_three:
  .quad 0x4008000000000000, 0x0123456789abcdef
f64_two_for_three:
  .quad 0x4000000000000000, 0xfedcba9876543210
f64_expect_two_from_three:
  .quad 0x4000000000000000, 0x0123456789abcdef
f64_expect_three:
  .quad 0x4008000000000000, 0x0123456789abcdef
f64_nan_a:
  .quad 0x7ff8000000001234, 0xa1a2a3a4b1b2b3b4
f64_num_2_5:
  .quad 0x4004000000000000, 0x0102030411121314
f64_expect_2_5_from_nan:
  .quad 0x4004000000000000, 0xa1a2a3a4b1b2b3b4
f64_nan_b:
  .quad 0x7ff8000000005678, 0xc1c2c3c4d1d2d3d4
f64_expect_nan_b_from_num:
  .quad 0x7ff8000000005678, 0x0102030411121314
f64_expect_nan_b_from_nan:
  .quad 0x7ff8000000005678, 0xa1a2a3a4b1b2b3b4
f64_poszero:
  .quad 0x0000000000000000, 0x123456789abcdef0
f64_negzero:
  .quad 0x8000000000000000, 0xfedcba9876543210
f64_expect_negzero_from_pos:
  .quad 0x8000000000000000, 0x123456789abcdef0
f64_expect_poszero_from_neg:
  .quad 0x0000000000000000, 0xfedcba9876543210

.macro CHECK_VECTOR expected
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne fail
.endm

.macro TEST_F32 lhs, rhs, expected_min, expected_max
  movdqu \lhs(%rip), %xmm0
  movdqu \rhs(%rip), %xmm1
  minss %xmm1, %xmm0
  CHECK_VECTOR \expected_min
  movdqu \lhs(%rip), %xmm0
  movdqu \rhs(%rip), %xmm1
  maxss %xmm1, %xmm0
  CHECK_VECTOR \expected_max
.endm

.macro TEST_F64 lhs, rhs, expected_min, expected_max
  movdqu \lhs(%rip), %xmm0
  movdqu \rhs(%rip), %xmm1
  minsd %xmm1, %xmm0
  CHECK_VECTOR \expected_min
  movdqu \lhs(%rip), %xmm0
  movdqu \rhs(%rip), %xmm1
  maxsd %xmm1, %xmm0
  CHECK_VECTOR \expected_max
.endm

.section .text
.global _start
.type _start,@function
_start:
  TEST_F32 f32_one, f32_two, f32_expect_one, f32_expect_two_from_one
  TEST_F32 f32_three, f32_two_for_three, f32_expect_two_from_three, f32_expect_three
  TEST_F32 f32_nan_a, f32_num_2_5, f32_expect_2_5_from_nan, f32_expect_2_5_from_nan
  TEST_F32 f32_num_2_5, f32_nan_b, f32_expect_nan_b_from_num, f32_expect_nan_b_from_num
  TEST_F32 f32_nan_a, f32_nan_b, f32_expect_nan_b_from_nan, f32_expect_nan_b_from_nan
  TEST_F32 f32_poszero, f32_negzero, f32_expect_negzero_from_pos, f32_expect_negzero_from_pos
  TEST_F32 f32_negzero, f32_poszero, f32_expect_poszero_from_neg, f32_expect_poszero_from_neg

  TEST_F64 f64_one, f64_two, f64_expect_one, f64_expect_two_from_one
  TEST_F64 f64_three, f64_two_for_three, f64_expect_two_from_three, f64_expect_three
  TEST_F64 f64_nan_a, f64_num_2_5, f64_expect_2_5_from_nan, f64_expect_2_5_from_nan
  TEST_F64 f64_num_2_5, f64_nan_b, f64_expect_nan_b_from_num, f64_expect_nan_b_from_num
  TEST_F64 f64_nan_a, f64_nan_b, f64_expect_nan_b_from_nan, f64_expect_nan_b_from_nan
  TEST_F64 f64_poszero, f64_negzero, f64_expect_negzero_from_pos, f64_expect_negzero_from_pos
  TEST_F64 f64_negzero, f64_poszero, f64_expect_poszero_from_neg, f64_expect_poszero_from_neg

  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
