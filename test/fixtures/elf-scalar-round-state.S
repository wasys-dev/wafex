# SPDX-License-Identifier: MIT
# Check ROUNDSS/ROUNDSD control, precision suppression, NaN, DAZ, and lane rules.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -msse4.1 -mavx -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-round-state.S \
#   -o /tmp/elf-scalar-round-state

.section .rodata
.balign 16
f32_base:
  .long 0xdeadbeef, 0x11223344, 0x55667788, 0x99aabbcc
f32_half:
  .long 0x3fc00000, 0xaabbccdd, 0x10203040, 0x50607080
f32_qnan:
  .long 0xffc12345, 0xaabbccdd, 0x10203040, 0x50607080
f32_snan:
  .long 0xff812345, 0xaabbccdd, 0x10203040, 0x50607080
f32_subnormal:
  .long 0x80000001, 0xaabbccdd, 0x10203040, 0x50607080

f32_expect_two:
  .long 0x40000000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_one:
  .long 0x3f800000, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_qnan:
  .long 0xffc12345, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_snan:
  .long 0xffc12345, 0x11223344, 0x55667788, 0x99aabbcc
f32_expect_negzero:
  .long 0x80000000, 0x11223344, 0x55667788, 0x99aabbcc

.balign 16
f64_base:
  .quad 0xdeadbeefcafebabe, 0x1122334455667788
f64_half:
  .quad 0x3ff8000000000000, 0xaabbccddeeff0011
f64_qnan:
  .quad 0xfff8123456789abc, 0xaabbccddeeff0011
f64_snan:
  .quad 0xfff0123456789abc, 0xaabbccddeeff0011
f64_expect_two:
  .quad 0x4000000000000000, 0x1122334455667788
f64_expect_one:
  .quad 0x3ff0000000000000, 0x1122334455667788
f64_expect_qnan:
  .quad 0xfff8123456789abc, 0x1122334455667788
f64_expect_snan:
  .quad 0xfff8123456789abc, 0x1122334455667788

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
  # imm8 bit 2 selects MXCSR.RC. The tie at 1.5 distinguishes each mode.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_half(%rip), %xmm2
  vroundss $4, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_two, 0x20, 1

  ldmxcsr mxcsr_down(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_half(%rip), %xmm2
  vroundss $4, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_one, 0x20, 2

  ldmxcsr mxcsr_up(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_half(%rip), %xmm2
  vroundss $4, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_two, 0x20, 3

  ldmxcsr mxcsr_zero(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_half(%rip), %xmm2
  vroundss $4, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_one, 0x20, 4

  # Both widths use the same host RC selection and preserve Vector1's other lanes.
  ldmxcsr mxcsr_down(%rip)
  movdqu f64_base(%rip), %xmm1
  movdqu f64_half(%rip), %xmm2
  vroundsd $4, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_one, 0x20, 5

  ldmxcsr mxcsr_up(%rip)
  movdqu f64_base(%rip), %xmm1
  movdqu f64_half(%rip), %xmm2
  vroundsd $4, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_two, 0x20, 6

  # imm8 bit 3 suppresses only PE; result bits remain rounded normally.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_half(%rip), %xmm2
  vroundss $8, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_two, 0, 7

  # NaN sign/payload are preserved; sNaN is quieted and raises IE only.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_qnan(%rip), %xmm2
  vroundss $0, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_qnan, 0, 8

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_snan(%rip), %xmm2
  vroundss $8, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_snan, 1, 9

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_base(%rip), %xmm1
  movdqu f64_qnan(%rip), %xmm2
  vroundsd $0, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_qnan, 0, 10

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_base(%rip), %xmm1
  movdqu f64_snan(%rip), %xmm2
  vroundsd $8, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f64_expect_snan, 1, 11

  # DAZ treats a subnormal as signed zero without DE or PE. FTZ has no effect.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_subnormal(%rip), %xmm2
  vroundss $0, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_negzero, 0x20, 12

  ldmxcsr mxcsr_daz(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_subnormal(%rip), %xmm2
  vroundss $0, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_negzero, 0, 13

  ldmxcsr mxcsr_ftz(%rip)
  movdqu f32_base(%rip), %xmm1
  movdqu f32_subnormal(%rip), %xmm2
  vroundss $0, %xmm2, %xmm1, %xmm0
  CHECK_VECTOR f32_expect_negzero, 0x20, 14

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
