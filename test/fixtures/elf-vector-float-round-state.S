# SPDX-License-Identifier: MIT
# Check packed ROUNDPS/ROUNDPD MXCSR, NaN, DAZ, and precision suppression.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -mavx -msse4.1 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-float-round-state.S \
#   -o /tmp/elf-vector-float-round-state

.section .rodata
.balign 16
f32_values:
  .long 0x3fc00000, 0xbfc00000, 0x40000000, 0xc0100000 # 1.5,-1.5,2,-2.25
f32_expect_nearest:
  .long 0x40000000, 0xc0000000, 0x40000000, 0xc0000000
f32_expect_down:
  .long 0x3f800000, 0xc0000000, 0x40000000, 0xc0400000
f32_expect_up:
  .long 0x40000000, 0xbf800000, 0x40000000, 0xc0000000
f32_expect_zero:
  .long 0x3f800000, 0xbf800000, 0x40000000, 0xc0000000
f32_expect_nan:
  .long 0xffc12345, 0xffc12345, 0x40000000, 0x40000000
f32_nan_values:
  .long 0xff812345, 0xffc12345, 0x3fc00000, 0x40000000
f32_denormals:
  .long 0x80000001, 0x00000001, 0x00000003, 0x80000002
f32_expect_signed_zero:
  .long 0x80000000, 0x00000000, 0x00000000, 0x80000000

.balign 16
f64_values:
  .quad 0x3ff8000000000000, 0xbff8000000000000 # 1.5,-1.5
f64_expect_nearest:
  .quad 0x4000000000000000, 0xc000000000000000
f64_expect_down:
  .quad 0x3ff0000000000000, 0xc000000000000000
f64_expect_up:
  .quad 0x4000000000000000, 0xbff0000000000000
f64_expect_zero:
  .quad 0x3ff0000000000000, 0xbff0000000000000
f64_nan_values:
  .quad 0xfff0123456789abc, 0xfff8123456789abc
f64_expect_nan:
  .quad 0xfff8123456789abc, 0xfff8123456789abc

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
  # In-place source/destination alias is a common post-RA allocation.
  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f32_values(%rip), %xmm0
  vroundps $4, %xmm0, %xmm0
  CHECK_VECTOR f32_expect_nearest, 0x20, 16

  # imm8 bit 2 selects MXCSR.RC. All four f32 modes set PE on fractional lanes.
  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f32_values(%rip), %xmm2
  vroundps $4, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_nearest, 0x20, 1

  ldmxcsr mxcsr_down(%rip)
  vmovdqu f32_values(%rip), %xmm2
  vroundps $4, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_down, 0x20, 2

  ldmxcsr mxcsr_up(%rip)
  vmovdqu f32_values(%rip), %xmm2
  vroundps $4, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_up, 0x20, 3

  ldmxcsr mxcsr_zero(%rip)
  vmovdqu f32_values(%rip), %xmm2
  vroundps $4, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_zero, 0x20, 4

  # ROUNDPD follows the same RC control for both active lanes.
  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f64_values(%rip), %xmm2
  vroundpd $4, %xmm2, %xmm0
  CHECK_VECTOR f64_expect_nearest, 0x20, 5

  ldmxcsr mxcsr_down(%rip)
  vmovdqu f64_values(%rip), %xmm2
  vroundpd $4, %xmm2, %xmm0
  CHECK_VECTOR f64_expect_down, 0x20, 6

  ldmxcsr mxcsr_up(%rip)
  vmovdqu f64_values(%rip), %xmm2
  vroundpd $4, %xmm2, %xmm0
  CHECK_VECTOR f64_expect_up, 0x20, 7

  ldmxcsr mxcsr_zero(%rip)
  vmovdqu f64_values(%rip), %xmm2
  vroundpd $4, %xmm2, %xmm0
  CHECK_VECTOR f64_expect_zero, 0x20, 15

  # imm8 bit 3 suppresses PE without changing the rounded result.
  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f32_values(%rip), %xmm2
  vroundps $12, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_nearest, 0, 8

  # sNaN is quieted with sign/payload preserved; qNaN passes through unchanged.
  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f32_nan_values(%rip), %xmm2
  vroundps $0, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_nan, 0x21, 9

  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f32_nan_values(%rip), %xmm2
  vroundps $8, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_nan, 1, 10

  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f64_nan_values(%rip), %xmm2
  vroundpd $0, %xmm2, %xmm0
  CHECK_VECTOR f64_expect_nan, 1, 11

  # Subnormals round to signed zero without DE; DAZ suppresses PE and FTZ has no effect.
  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f32_denormals(%rip), %xmm2
  vroundps $0, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_signed_zero, 0x20, 12

  ldmxcsr mxcsr_daz(%rip)
  vmovdqu f32_denormals(%rip), %xmm2
  vroundps $0, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_signed_zero, 0, 13

  ldmxcsr mxcsr_ftz(%rip)
  vmovdqu f32_denormals(%rip), %xmm2
  vroundps $0, %xmm2, %xmm0
  CHECK_VECTOR f32_expect_signed_zero, 0x20, 14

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
