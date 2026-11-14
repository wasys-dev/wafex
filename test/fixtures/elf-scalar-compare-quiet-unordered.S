# SPDX-License-Identifier: MIT
# Exercise scalar VEX compare predicates composed by InsertScalarFCMPOpImpl.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-compare-quiet-unordered.S \
#   -o /tmp/elf-scalar-compare-quiet-unordered && /tmp/elf-scalar-compare-quiet-unordered

.section .rodata
.balign 16
lhs_qnan:
  .long 0x7fc12345, 0x7f800001, 0x3f800000, 0x40000000
rhs_one:
  .long 0x3f800000, 0x7f800001, 0x40400000, 0x40800000
lhs_subnormal:
  .long 0x00000001, 0x7f800001, 0x3f800000, 0x40000000
lhs_expected_true:
  .long 0xffffffff, 0x7f800001, 0x3f800000, 0x40000000
lhs_expected_false:
  .long 0x00000000, 0x7f800001, 0x3f800000, 0x40000000
mxcsr_clean:
  .long 0x00001f80
success_message:
  .ascii "SCALAR_COMPARE_QUIET_UNORDERED_OK\n"

.macro CHECK_VECTOR expected, code
  movdqu \expected(%rip), %xmm3
  pcmpeqb %xmm3, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  je 1f
  movl $\code, %edi
  jmp .Lexit
1:
.endm

.macro CHECK_FLAGS expected, code
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  je 1f
  movl $\code, %edi
  jmp .Lexit
1:
.endm

.macro RUN_QNAN predicate, expected, flags, vector_code, flags_code
  ldmxcsr mxcsr_clean(%rip)
  movdqu lhs_qnan(%rip), %xmm0
  movdqu rhs_one(%rip), %xmm1
  vcmpss $\predicate, %xmm1, %xmm0, %xmm2
  movdqa %xmm2, %xmm0
  CHECK_VECTOR \expected, \vector_code
  CHECK_FLAGS \flags, \flags_code
.endm

.section .text
.global _start
.type _start,@function
_start:
  # EQ_UQ returns true for unordered qNaN without raising IE. An sNaN in an
  # inactive lane must not affect the scalar comparison's MXCSR status.
  RUN_QNAN 8, lhs_expected_true, 0, 1, 2

  # EQ_US has the same mask result, but signals invalid for qNaN.
  RUN_QNAN 24, lhs_expected_true, 1, 3, 4

  # NEQ_OQ is false for unordered qNaN without IE; NEQ_OS signals invalid.
  RUN_QNAN 12, lhs_expected_false, 0, 5, 6
  RUN_QNAN 28, lhs_expected_false, 1, 7, 8

  # The constant predicates still perform the instruction's scalar exception
  # check before returning their low-lane constant result.
  RUN_QNAN 11, lhs_expected_false, 0, 9, 10
  RUN_QNAN 27, lhs_expected_false, 1, 11, 12
  RUN_QNAN 15, lhs_expected_true, 0, 13, 14
  RUN_QNAN 31, lhs_expected_true, 1, 15, 16

  # A low-lane denormal still sets DE for a quiet constant predicate.
  ldmxcsr mxcsr_clean(%rip)
  movdqu lhs_subnormal(%rip), %xmm0
  movdqu rhs_one(%rip), %xmm1
  vcmpss $11, %xmm1, %xmm0, %xmm2
  movdqa %xmm2, %xmm0
  CHECK_VECTOR lhs_expected_false, 17
  CHECK_FLAGS 2, 18

  movl $1, %eax
  movl $1, %edi
  leaq success_message(%rip), %rsi
  movl $34, %edx
  syscall
  xorl %edi, %edi
  jmp .Lexit

.Lexit:
  movl $60, %eax
  syscall
  ud2

.section .bss
.balign 4
mxcsr_result:
  .skip 4
