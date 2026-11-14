// SPDX-License-Identifier: MIT
.global _start
.text
.macro CHECK_F32 op, left, right, control, status, expected
  ldmxcsr \control(%rip)
  movaps \left(%rip), %xmm0
  movaps \right(%rip), %xmm1
  \op %xmm1, %xmm0
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_after(%rip), %eax
  andl $0x03, %eax
  cmpl $\status, %eax
  jne fail
  movaps %xmm0, result(%rip)
  movl result+0(%rip), %eax
  cmpl \expected+0(%rip), %eax
  jne fail
  movl result+4(%rip), %eax
  cmpl \expected+4(%rip), %eax
  jne fail
  movl result+8(%rip), %eax
  cmpl \expected+8(%rip), %eax
  jne fail
  movl result+12(%rip), %eax
  cmpl \expected+12(%rip), %eax
  jne fail
.endm

.macro CHECK_F64 op, left, right, control, status, expected
  ldmxcsr \control(%rip)
  movaps \left(%rip), %xmm0
  movaps \right(%rip), %xmm1
  \op %xmm1, %xmm0
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_after(%rip), %eax
  andl $0x03, %eax
  cmpl $\status, %eax
  jne fail
  movaps %xmm0, result(%rip)
  movq result+0(%rip), %rax
  cmpq \expected+0(%rip), %rax
  jne fail
  movq result+8(%rip), %rax
  cmpq \expected+8(%rip), %rax
  jne fail
.endm

_start:
  # DAZ changes selected subnormal inputs to signed zero and suppresses DE.
  CHECK_F32 minps, f32_daz_source, f32_zero, mxcsr_daz_off, 2, f32_min_off
  CHECK_F32 minps, f32_daz_source, f32_zero, mxcsr_daz_on, 0, f32_min_on
  CHECK_F32 maxps, f32_daz_source, f32_zero, mxcsr_daz_off, 2, f32_max_off
  CHECK_F32 maxps, f32_daz_source, f32_zero, mxcsr_daz_on, 0, f32_max_on
  CHECK_F64 minpd, f64_daz_source, f64_zero, mxcsr_daz_off, 2, f64_min_off
  CHECK_F64 minpd, f64_daz_source, f64_zero, mxcsr_daz_on, 0, f64_min_on
  CHECK_F64 maxpd, f64_daz_source, f64_zero, mxcsr_daz_off, 2, f64_max_off
  CHECK_F64 maxpd, f64_daz_source, f64_zero, mxcsr_daz_on, 0, f64_max_on

  # Same-lane NaN+denormal produces IE without DE; different lanes accumulate
  # both masked status flags. Check both packed widths and MIN/MAX families.
  CHECK_F32 minps, f32_nan_cross_left, f32_nan_cross_right, mxcsr_daz_off, 3, f32_nan_cross_min_expected
  CHECK_F32 minps, f32_nan_same_left, f32_nan_same_right, mxcsr_daz_off, 1, f32_nan_same_expected
  CHECK_F32 maxps, f32_nan_cross_left, f32_nan_cross_right, mxcsr_daz_off, 3, f32_nan_cross_max_expected
  CHECK_F32 maxps, f32_nan_same_left, f32_nan_same_right, mxcsr_daz_off, 1, f32_nan_same_expected
  CHECK_F64 minpd, f64_nan_cross_left, f64_nan_cross_right, mxcsr_daz_off, 3, f64_nan_cross_min_expected
  CHECK_F64 minpd, f64_nan_same_left, f64_nan_same_right, mxcsr_daz_off, 1, f64_nan_same_expected
  CHECK_F64 maxpd, f64_nan_cross_left, f64_nan_cross_right, mxcsr_daz_off, 3, f64_nan_cross_max_expected
  CHECK_F64 maxpd, f64_nan_same_left, f64_nan_same_right, mxcsr_daz_off, 1, f64_nan_same_expected

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
mxcsr_daz_off:
  .long 0x00001f80
mxcsr_daz_on:
  .long 0x00001fc0

.balign 16
f32_daz_source:
  .long 0x80000001, 0x00000001, 0x3f800000, 0xbf800000
f32_zero:
  .long 0, 0, 0, 0
f32_min_off:
  .long 0x80000001, 0, 0, 0xbf800000
f32_min_on:
  .long 0, 0, 0, 0xbf800000
f32_max_off:
  .long 0, 0x00000001, 0x3f800000, 0
f32_max_on:
  .long 0, 0, 0x3f800000, 0

.balign 16
f64_daz_source:
  .quad 0x8000000000000001, 0x0000000000000001
f64_zero:
  .quad 0, 0
f64_min_off:
  .quad 0x8000000000000001, 0
f64_min_on:
  .quad 0, 0
f64_max_off:
  .quad 0, 0x0000000000000001
f64_max_on:
  .quad 0, 0

.balign 16
f32_nan_cross_left:
  .long 0x7fc00001, 0x00000001, 0x3f800000, 0x3f800000
f32_nan_cross_right:
  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000
f32_nan_cross_min_expected:
  .long 0x3f800000, 0x00000001, 0x3f800000, 0x3f800000
f32_nan_cross_max_expected:
  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000
f32_nan_same_left:
  .long 0x7fc00001, 0x3f800000, 0x3f800000, 0x3f800000
f32_nan_same_right:
  .long 0x00000001, 0x3f800000, 0x3f800000, 0x3f800000
f32_nan_same_expected:
  .long 0x00000001, 0x3f800000, 0x3f800000, 0x3f800000

.balign 16
f64_nan_cross_left:
  .quad 0x7ff8000000000001, 0x0000000000000001
f64_nan_cross_right:
  .quad 0x3ff0000000000000, 0x3ff0000000000000
f64_nan_cross_min_expected:
  .quad 0x3ff0000000000000, 0x0000000000000001
f64_nan_cross_max_expected:
  .quad 0x3ff0000000000000, 0x3ff0000000000000
f64_nan_same_left:
  .quad 0x7ff8000000000001, 0x3ff0000000000000
f64_nan_same_right:
  .quad 0x0000000000000001, 0x3ff0000000000000
f64_nan_same_expected:
  .quad 0x0000000000000001, 0x3ff0000000000000

.balign 16
result:
  .zero 16
mxcsr_after:
  .long 0
.section .note.GNU-stack,"",@progbits
