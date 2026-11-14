# SPDX-License-Identifier: MIT
# Check scalar CVTSS2SD/CVTSD2SS against guest MXCSR, payload, and lane rules.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-float-width-state.S \
#   -o /tmp/elf-scalar-float-width-state

.section .rodata
.balign 16
f32_source1:
  .long 0xdeadbeef, 0x11223344, 0x55667788, 0x99aabbcc
f64_source1:
  .quad 0xdeadbeefcafebabe, 0x1122334455667788

f64_half_pos:
  .quad 0x3ff0000010000000, 0xaabbccddeeff0011 # 1 + 2^-24, halfway to next f32
f64_half_neg:
  .quad 0xbff0000010000000, 0xaabbccddeeff0011
f64_snan:
  .quad 0x7ff0000000000001, 0xaabbccddeeff0011
f64_qnan:
  .quad 0x7ff8000000000000, 0xaabbccddeeff0011
f64_max:
  .quad 0x7fefffffffffffff, 0xaabbccddeeff0011
f64_tiny:
  .quad 0x3690000000000000, 0xaabbccddeeff0011 # 2^-150
f64_f32_minsub:
  .quad 0x36a0000000000000, 0xaabbccddeeff0011 # 2^-149

f32_source_finite:
  .long 0x3f800000, 0xaabbccdd, 0x10203040, 0x50607080
f32_snan:
  .long 0x7f812345, 0xaabbccdd, 0x10203040, 0x50607080
f32_qnan:
  .long 0x7fc12345, 0xaabbccdd, 0x10203040, 0x50607080
f32_subnormal:
  .long 1, 0xaabbccdd, 0x10203040, 0x50607080

f32_expect_pos_nearest:
  .long 0x3f800000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_pos_up:
  .long 0x3f800001, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_neg_down:
  .long 0xbf800001, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_snan:
  .long 0x7fc00000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_qnan:
  .long 0x7fc00000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_overflow:
  .long 0x7f800000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_underflow:
  .long 0x00000000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_tiny:
  .long 0x00000001, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_daz_zero:
  .long 0x00000000, 0x11223344, 0x55667788, 0x99aabbcc

.balign 16
f64_expect_snan:
  .quad 0x7ff82468a0000000, 0x1122334455667788
f64_expect_qnan:
  .quad 0x7ff82468a0000000, 0x1122334455667788
f64_expect_subnormal:
  .quad 0x36a0000000000000, 0x1122334455667788
f64_expect_daz_zero:
  .quad 0x0000000000000000, 0x1122334455667788

mxcsr_nearest:
  .long 0x00001f80
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80
mxcsr_zero:
  .long 0x00007f80
mxcsr_daz:
  .long 0x00001fc0
mxcsr_ftz:
  .long 0x00009f80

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
  # CVTSD2SS uses all four MXCSR rounding modes and preserves Vector1 high lanes.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_half_pos(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_pos_nearest, 0x20, 1

  ldmxcsr mxcsr_down(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_half_pos(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_pos_nearest, 0x20, 2

  ldmxcsr mxcsr_up(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_half_pos(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_pos_up, 0x20, 3

  ldmxcsr mxcsr_zero(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_half_pos(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_pos_nearest, 0x20, 4

  # Downward rounding of the negative halfway case distinguishes floor from zero.
  ldmxcsr mxcsr_down(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_half_neg(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_neg_down, 0x20, 5

  # NaN payload bits are transferred; sNaN raises IE while qNaN does not.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_snan(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_snan, 1, 6

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_qnan(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_qnan, 0, 7

  # Overflow and underflow report OE|PE and UE|PE respectively.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_max(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_overflow, 0x28, 8

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_tiny(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_underflow, 0x30, 9

  # FTZ flushes an exactly representable f32 subnormal and sets UE|PE.
  ldmxcsr mxcsr_ftz(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_f32_minsub(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_underflow, 0x30, 10

  # Without FTZ the same exact value remains a subnormal with no new flags.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_source1(%rip), %xmm1
  movdqu f64_f32_minsub(%rip), %xmm2
  vcvtsd2ss %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_tiny, 0, 11

  # CVTSS2SD preserves the f32 NaN payload in f64 and quiets sNaN.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_source1(%rip), %xmm1
  movdqu f32_snan(%rip), %xmm2
  vcvtss2sd %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_snan, 1, 12

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_source1(%rip), %xmm1
  movdqu f32_qnan(%rip), %xmm2
  vcvtss2sd %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_qnan, 0, 13

  # A f32 subnormal is exact when widened; DE is suppressed by DAZ.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_source1(%rip), %xmm1
  movdqu f32_subnormal(%rip), %xmm2
  vcvtss2sd %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_subnormal, 0x02, 14

  ldmxcsr mxcsr_daz(%rip)
  movdqu f64_source1(%rip), %xmm1
  movdqu f32_subnormal(%rip), %xmm2
  vcvtss2sd %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_daz_zero, 0, 15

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
