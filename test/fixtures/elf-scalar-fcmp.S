# SPDX-License-Identifier: MIT
# Exercise all FloatCompareOp predicates for ordered and unordered cmpss/cmpsd
# inputs. Upper lanes in Vector1 use distinctive bit patterns and must survive.
.section .rodata
.balign 16
f32_finite_lhs:
  .long 0x40000000, 0x89abcdef, 0x01234567, 0xdeadbeef
f32_finite_rhs:
  .long 0x40400000, 0x76543210, 0xfedcba98, 0x13579bdf
f32_nan_lhs:
  .long 0x7fc12345, 0x89abcdef, 0x01234567, 0xdeadbeef
f32_nan_rhs:
  .long 0x7fc54321, 0x76543210, 0xfedcba98, 0x13579bdf

.balign 16
f64_finite_lhs:
  .quad 0x4000000000000000, 0x1122334455667788
f64_finite_rhs:
  .quad 0x4008000000000000, 0x8877665544332211
f64_nan_lhs:
  .quad 0x7ff8000000001234, 0x1122334455667788
f64_nan_rhs:
  .quad 0x7ff8000000005678, 0x8877665544332211

.section .data
.balign 16
output:
  .zero 576

.macro CMPSS_SET lhs, rhs, base
  movups \lhs(%rip), %xmm0
  movups \rhs(%rip), %xmm1
  cmpss $0, %xmm1, %xmm0
  movups %xmm0, output+\base+0(%rip)
  movups \lhs(%rip), %xmm0
  movups \rhs(%rip), %xmm1
  cmpss $1, %xmm1, %xmm0
  movups %xmm0, output+\base+16(%rip)
  movups \lhs(%rip), %xmm0
  movups \rhs(%rip), %xmm1
  cmpss $2, %xmm1, %xmm0
  movups %xmm0, output+\base+32(%rip)
  movups \lhs(%rip), %xmm0
  movups \rhs(%rip), %xmm1
  cmpss $3, %xmm1, %xmm0
  movups %xmm0, output+\base+48(%rip)
  movups \lhs(%rip), %xmm0
  movups \rhs(%rip), %xmm1
  cmpss $4, %xmm1, %xmm0
  movups %xmm0, output+\base+64(%rip)
  movups \lhs(%rip), %xmm0
  movups \rhs(%rip), %xmm1
  cmpss $7, %xmm1, %xmm0
  movups %xmm0, output+\base+80(%rip)
.endm

.macro CMPSD_SET lhs, rhs, base
  movupd \lhs(%rip), %xmm0
  movupd \rhs(%rip), %xmm1
  cmpsd $0, %xmm1, %xmm0
  movupd %xmm0, output+\base+0(%rip)
  movupd \lhs(%rip), %xmm0
  movupd \rhs(%rip), %xmm1
  cmpsd $1, %xmm1, %xmm0
  movupd %xmm0, output+\base+16(%rip)
  movupd \lhs(%rip), %xmm0
  movupd \rhs(%rip), %xmm1
  cmpsd $2, %xmm1, %xmm0
  movupd %xmm0, output+\base+32(%rip)
  movupd \lhs(%rip), %xmm0
  movupd \rhs(%rip), %xmm1
  cmpsd $3, %xmm1, %xmm0
  movupd %xmm0, output+\base+48(%rip)
  movupd \lhs(%rip), %xmm0
  movupd \rhs(%rip), %xmm1
  cmpsd $4, %xmm1, %xmm0
  movupd %xmm0, output+\base+64(%rip)
  movupd \lhs(%rip), %xmm0
  movupd \rhs(%rip), %xmm1
  cmpsd $7, %xmm1, %xmm0
  movupd %xmm0, output+\base+80(%rip)
.endm

.section .text
.global _start
.type _start,@function
_start:
  CMPSS_SET f32_finite_lhs, f32_finite_rhs, 0
  CMPSS_SET f32_nan_lhs, f32_finite_rhs, 96
  CMPSS_SET f32_finite_lhs, f32_nan_rhs, 192
  CMPSD_SET f64_finite_lhs, f64_finite_rhs, 288
  CMPSD_SET f64_nan_lhs, f64_finite_rhs, 384
  CMPSD_SET f64_finite_lhs, f64_nan_rhs, 480

  mov $1, %eax
  mov $1, %edi
  lea output(%rip), %rsi
  mov $576, %edx
  syscall
  mov $60, %eax
  xor %edi, %edi
  syscall
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
