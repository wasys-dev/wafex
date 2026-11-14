# SPDX-License-Identifier: MIT
# Build and run on x86-64 with SSE2 and AVX:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-float-integer.S -o /tmp/elf-vector-float-integer
.text
.global _start
.type _start,@function

.macro CHECK_CVTPS mode, expected
  ldmxcsr mxcsr_\mode(%rip)
  movdqu f32_round_source(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  movdqu \expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

.macro CHECK_CVTTPD expected
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_trunc_source(%rip), %xmm0
  cvttpd2dq %xmm0, %xmm1
  movdqu \expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

_start:
  # CVTPS2DQ follows all four MXCSR rounding modes.
  CHECK_CVTPS nearest, f32_nearest
  CHECK_CVTPS down, f32_down
  CHECK_CVTPS up, f32_up
  CHECK_CVTPS zero, f32_zero

  # CVTT ignores MXCSR.RC; NaNs, infinities, and values outside i32 produce
  # x86's signed-indefinite result rather than saturating.
  ldmxcsr mxcsr_up(%rip)
  movdqu f32_round_source(%rip), %xmm0
  cvttps2dq %xmm0, %xmm1
  movdqu f32_trunc_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_invalid_source(%rip), %xmm0
  cvttps2dq %xmm0, %xmm1
  movdqu f32_invalid_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # CVTPD2DQ rounds before checking the signed-i32 range. The directed cases
  # straddle both conversion bounds and distinguish rounding from truncation.
  CHECK_CVTTPD f64_trunc_expected
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_trunc_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  movdqu f64_nearest_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  ldmxcsr mxcsr_down(%rip)
  movdqu f64_trunc_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  movdqu f64_down_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  ldmxcsr mxcsr_up(%rip)
  movdqu f64_trunc_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  movdqu f64_up_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  ldmxcsr mxcsr_zero(%rip)
  movdqu f64_trunc_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  movdqu f64_zero_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # NaN and infinity always convert to the signed-indefinite i32 value.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_invalid_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  movdqu f64_invalid_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  # VEX.256 converts four doubles to four dwords. The prototype splits this
  # into two 128-bit conversions and zips each result's low 64 bits.
  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f64_ymm_source(%rip), %ymm0
  vcvtpd2dq %ymm0, %xmm1
  movdqu f64_ymm_nearest_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f64_ymm_source(%rip), %ymm0
  vcvttpd2dq %ymm0, %xmm1
  movdqu f64_ymm_trunc_expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .rodata
.p2align 4
f32_round_source:
  .long 0x3fc00000, 0xbfc00000, 0x40200000, 0xc0200000 # 1.5, -1.5, 2.5, -2.5
f32_nearest:
  .long 2, -2, 2, -2
f32_down:
  .long 1, -2, 2, -3
f32_up:
  .long 2, -1, 3, -2
f32_zero:
  .long 1, -1, 2, -2
f32_trunc_expected:
  .long 1, -1, 2, -2
f32_invalid_source:
  .long 0x7f800000, 0x7fc12345, 0x4f000000, 0xcf000000 # +inf, qNaN, +2^31, -2^31
f32_invalid_expected:
  .long 0x80000000, 0x80000000, 0x80000000, 0x80000000

f64_trunc_source:
  .double 2147483647.75, -2147483648.25
f64_trunc_expected:
  .long 2147483647, -2147483648, 0, 0
f64_nearest_expected:
  .long 0x80000000, -2147483648, 0, 0
f64_down_expected:
  .long 2147483647, 0x80000000, 0, 0
f64_up_expected:
  .long 0x80000000, -2147483648, 0, 0
f64_zero_expected:
  .long 2147483647, -2147483648, 0, 0
f64_invalid_source:
  .quad 0x7ff8000000000001, 0x7ff0000000000000 # qNaN, +inf
f64_invalid_expected:
  .long 0x80000000, 0x80000000, 0, 0

.p2align 5
f64_ymm_source:
  .double 1.5, -1.5, 2147483647.75, -2147483648.25
f64_ymm_nearest_expected:
  .long 2, -2, 0x80000000, -2147483648
f64_ymm_trunc_expected:
  .long 1, -1, 2147483647, -2147483648

.balign 4
mxcsr_nearest: .long 0x00001f80
mxcsr_down:    .long 0x00003f80
mxcsr_up:      .long 0x00005f80
mxcsr_zero:    .long 0x00007f80

.section .note.GNU-stack,"",@progbits
