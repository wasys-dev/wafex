# SPDX-License-Identifier: MIT
.section .rodata
.balign 16
sentinel:
  .long 0x11223344, 0x55667788, 0x99aabbcc, 0xddeeff00
inplace_three:
  .long 0x40400000, 0x55667788, 0x99aabbcc, 0xddeeff00
three:
  .long 0x40400000
one:
  .long 0x3f800000
reciprocal_tolerance:
  .long 0x3a83126f # 0.001
rsqrt_tolerance:
  .long 0x3ba3d70a # 0.005
absolute_value_mask:
  .long 0x7fffffff, 0x7fffffff, 0x7fffffff, 0x7fffffff
positive_zero:
  .long 0x00000000
negative_zero:
  .long 0x80000000
positive_infinity:
  .long 0x7f800000
negative_infinity:
  .long 0xff800000
quiet_nan:
  .long 0x7fc12345
negative_one:
  .long 0xbf800000

.section .data
.balign 16
result:
  .zero 16

.macro CHECK_UPPER_LANES
  cmpl $0x55667788, result+4(%rip)
  jne fail
  cmpl $0x99aabbcc, result+8(%rip)
  jne fail
  cmpl $0xddeeff00, result+12(%rip)
  jne fail
.endm

.macro CHECK_RECIP_EXACT input, expected
  movdqu sentinel(%rip), %xmm0
  movd \input(%rip), %xmm1
  rcpss %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  cmpl $\expected, result(%rip)
  jne fail
  CHECK_UPPER_LANES
.endm

.macro CHECK_RSQRT_EXACT input, expected
  movdqu sentinel(%rip), %xmm0
  movd \input(%rip), %xmm1
  rsqrtss %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  cmpl $\expected, result(%rip)
  jne fail
  CHECK_UPPER_LANES
.endm

.macro CHECK_RESULT_IS_NAN
  movl result(%rip), %eax
  movl %eax, %ecx
  andl $0x7f800000, %ecx
  cmpl $0x7f800000, %ecx
  jne fail
  andl $0x007fffff, %eax
  testl %eax, %eax
  jz fail
.endm

.section .text
.global _start
.type _start,@function
_start:
  # Normal finite inputs use a relative-error bound rather than matching the
  # implementation-dependent approximation bits from the native SSE unit.
  movdqu sentinel(%rip), %xmm0
  movss three(%rip), %xmm1
  rcpss %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  CHECK_UPPER_LANES
  movss result(%rip), %xmm2
  mulss three(%rip), %xmm2
  subss one(%rip), %xmm2
  andps absolute_value_mask(%rip), %xmm2
  ucomiss reciprocal_tolerance(%rip), %xmm2
  jp fail
  ja fail

  movdqu sentinel(%rip), %xmm0
  movss three(%rip), %xmm1
  rsqrtss %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  CHECK_UPPER_LANES
  movss result(%rip), %xmm2
  mulss result(%rip), %xmm2
  mulss three(%rip), %xmm2
  subss one(%rip), %xmm2
  andps absolute_value_mask(%rip), %xmm2
  ucomiss rsqrt_tolerance(%rip), %xmm2
  jp fail
  ja fail

  # In-place forms exercise destination/source aliasing and preserve the same
  # untouched upper lanes as the non-aliasing forms.
  movdqu inplace_three(%rip), %xmm0
  rcpss %xmm0, %xmm0
  movdqu %xmm0, result(%rip)
  CHECK_UPPER_LANES
  movss result(%rip), %xmm2
  mulss three(%rip), %xmm2
  subss one(%rip), %xmm2
  andps absolute_value_mask(%rip), %xmm2
  ucomiss reciprocal_tolerance(%rip), %xmm2
  jp fail
  ja fail

  movdqu inplace_three(%rip), %xmm0
  rsqrtss %xmm0, %xmm0
  movdqu %xmm0, result(%rip)
  CHECK_UPPER_LANES
  movss result(%rip), %xmm2
  mulss result(%rip), %xmm2
  mulss three(%rip), %xmm2
  subss one(%rip), %xmm2
  andps absolute_value_mask(%rip), %xmm2
  ucomiss rsqrt_tolerance(%rip), %xmm2
  jp fail
  ja fail

  # Zero, infinity, and NaN behavior has architecturally defined classes and
  # signs. Avoid asserting an approximate finite result bit pattern.
  CHECK_RECIP_EXACT positive_zero, 0x7f800000
  CHECK_RECIP_EXACT negative_zero, 0xff800000
  CHECK_RECIP_EXACT positive_infinity, 0x00000000
  CHECK_RECIP_EXACT negative_infinity, 0x80000000
  movdqu sentinel(%rip), %xmm0
  movd quiet_nan(%rip), %xmm1
  rcpss %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  CHECK_UPPER_LANES
  CHECK_RESULT_IS_NAN

  CHECK_RSQRT_EXACT positive_zero, 0x7f800000
  CHECK_RSQRT_EXACT positive_infinity, 0x00000000
  movdqu sentinel(%rip), %xmm0
  movd negative_one(%rip), %xmm1
  rsqrtss %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  CHECK_UPPER_LANES
  CHECK_RESULT_IS_NAN
  movdqu sentinel(%rip), %xmm0
  movd quiet_nan(%rip), %xmm1
  rsqrtss %xmm1, %xmm0
  movdqu %xmm0, result(%rip)
  CHECK_UPPER_LANES
  CHECK_RESULT_IS_NAN

  xor %edi, %edi
  jmp exit
fail:
  mov $1, %edi
exit:
  mov $60, %eax
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
