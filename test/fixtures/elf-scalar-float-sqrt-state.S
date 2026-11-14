# SPDX-License-Identifier: MIT
# Check scalar sqrt RC/status behavior, NaN/DAZ handling, and VEX lane copies.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-float-sqrt-state.S \
#   -o /tmp/elf-scalar-float-sqrt-state

.section .rodata
.balign 16
f32_source1:
  .long 0xdeadbeef, 0x11223344, 0x55667788, 0x99aabbcc
f32_sqrt2:
  .long 0x40000000, 0xaabbccdd, 0x10203040, 0x50607080
f32_expect_sqrt2_nearest:
  .long 0x3fb504f3, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_sqrt2_up:
  .long 0x3fb504f4, 0x11223344, 0x55667788, 0x99aabbcc
f32_negzero:
  .long 0x80000000, 0, 0, 0
f32_poszero:
  .long 0x00000000, 0, 0, 0
f32_expect_negzero:
  .long 0x80000000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_poszero:
  .long 0x00000000, 0x11223344, 0x55667788, 0x99aabbcc
f32_negative:
  .long 0xbf800000, 0, 0, 0
f32_expect_invalid:
  .long 0xffc00000, 0x11223344, 0x55667788, 0x99aabbcc
f32_qnan:
  .long 0x7fc12345, 0, 0, 0
f32_snan:
  .long 0x7f812345, 0, 0, 0
f32_expect_snan:
  .long 0x7fc12345, 0x11223344, 0x55667788, 0x99aabbcc
f32_subnormal:
  .long 1, 0, 0, 0
f32_expect_daz_zero:
  .long 0, 0x11223344, 0x55667788, 0x99aabbcc

.balign 16
f64_source1:
  .quad 0xdeadbeefcafebabe, 0x1122334455667788
f64_sqrt2:
  .quad 0x4000000000000000, 0xaabbccddeeff0011
f64_expect_sqrt2_nearest:
  .quad 0x3ff6a09e667f3bcd, 0x1122334455667788
f64_expect_sqrt2_down:
  .quad 0x3ff6a09e667f3bcc, 0x1122334455667788

mxcsr_nearest:
  .long 0x00001f80
mxcsr_up:
  .long 0x00005f80
mxcsr_down:
  .long 0x00003f80
mxcsr_daz:
  .long 0x00001fc0

.macro CHECK_STATUS expected, code
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  je .Lstatus_ok\@
  movl $\code, %edi
  jmp .Lexit
.Lstatus_ok\@:
.endm

.macro CHECK_VECTOR expected, flags, code
  movdqu \expected(%rip), %xmm3
  pcmpeqb %xmm3, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  je .Lvector_ok\@
  movl $\code, %edi
  jmp .Lexit
.Lvector_ok\@:
  CHECK_STATUS \flags, \code
.endm

.section .text
.global _start
.type _start,@function
_start:
  # VEX scalar sqrt takes the number from source2, while preserving lanes from
  # source1 even when the destination is a third register.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_sqrt2(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_sqrt2_nearest, 0x20, 1

  ldmxcsr mxcsr_up(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_sqrt2(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_sqrt2_up, 0x20, 2

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_source1(%rip), %xmm1
  movdqu f64_sqrt2(%rip), %xmm2
  vsqrtsd %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_sqrt2_nearest, 0x20, 3

  ldmxcsr mxcsr_down(%rip)
  movdqu f64_source1(%rip), %xmm1
  movdqu f64_sqrt2(%rip), %xmm2
  vsqrtsd %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_sqrt2_down, 0x20, 4

  # Signed zero is exact and keeps its sign.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_negzero(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_negzero, 0, 5

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_poszero(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_poszero, 0, 6

  # A negative finite input raises IE; a signaling NaN is quieted and raises IE.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_negative(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_invalid, 1, 7

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_snan(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_snan, 1, 8

  # A quiet NaN passes through with its payload and no new exception.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_qnan(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  movd %xmm0, %eax
  cmpl $0x7fc12345, %eax
  je .Lqnan_lane_ok
.Lqnan_bad:
  movl $9, %edi
  jmp .Lexit
.Lqnan_lane_ok:
  CHECK_STATUS 0, 9

  # Without DAZ, the same subnormal input sets DE and sqrt's inexact PE.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_subnormal(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  CHECK_STATUS 0x22, 10
  movd %xmm0, %eax
  testl %eax, %eax
  jnz .Lsubnormal_nonzero
  movl $10, %edi
  jmp .Lexit
.Lsubnormal_nonzero:

  # DAZ converts an input subnormal to signed zero before the operation.
  ldmxcsr mxcsr_daz(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f32_subnormal(%rip), %xmm2
  vsqrtss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_daz_zero, 0, 11

  xorl %edi, %edi
  jmp .Lexit
.Lexit:
  movl $60, %eax
  syscall
.size _start, .-_start

.section .data
.balign 4
mxcsr_result:
  .long 0

.section .note.GNU-stack,"",@progbits
