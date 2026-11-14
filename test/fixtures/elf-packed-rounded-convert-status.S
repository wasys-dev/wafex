# SPDX-License-Identifier: MIT
# Build and run on x86-64 with SSE2 and AVX:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-packed-rounded-convert-status.S -o /tmp/elf-packed-rounded-convert-status
.text
.global _start
.type _start,@function

.macro CHECK_FLAGS expected
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $\expected, %eax
  jne .Lfail
.endm

.macro CHECK_128 expected
  movdqu \expected(%rip), %xmm2
  pcmpeqd %xmm2, %xmm1
  pmovmskb %xmm1, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

.macro CHECK_256 expected
  vmovdqu %ymm1, actual_ymm(%rip)
  mov \expected+0(%rip), %eax
  cmpl %eax, actual_ymm+0(%rip)
  jne .Lfail
  mov \expected+4(%rip), %eax
  cmpl %eax, actual_ymm+4(%rip)
  jne .Lfail
  mov \expected+8(%rip), %eax
  cmpl %eax, actual_ymm+8(%rip)
  jne .Lfail
  mov \expected+12(%rip), %eax
  cmpl %eax, actual_ymm+12(%rip)
  jne .Lfail
  mov \expected+16(%rip), %eax
  cmpl %eax, actual_ymm+16(%rip)
  jne .Lfail
  mov \expected+20(%rip), %eax
  cmpl %eax, actual_ymm+20(%rip)
  jne .Lfail
  mov \expected+24(%rip), %eax
  cmpl %eax, actual_ymm+24(%rip)
  jne .Lfail
  mov \expected+28(%rip), %eax
  cmpl %eax, actual_ymm+28(%rip)
  jne .Lfail
.endm

_start:
  # CVTPS2DQ follows the four guest MXCSR rounding modes and sets PE for its
  # finite fractional lanes.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_round_source(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 f32_nearest
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_down(%rip)
  movdqu f32_round_source(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 f32_down
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_up(%rip)
  movdqu f32_round_source(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 f32_up
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_zero(%rip)
  movdqu f32_round_source(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 f32_zero
  CHECK_FLAGS 0x20

  # CVTPD2DQ also follows all four modes; the unused high half is zero.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_round_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  CHECK_128 f64_nearest
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_down(%rip)
  movdqu f64_round_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  CHECK_128 f64_down
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_up(%rip)
  movdqu f64_round_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  CHECK_128 f64_up
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_zero(%rip)
  movdqu f64_round_source(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  CHECK_128 f64_zero
  CHECK_FLAGS 0x20

  # An invalid lane contributes IE while a separate fractional lane still
  # contributes PE.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_mixed_invalid(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 f32_mixed_invalid_expected
  CHECK_FLAGS 0x21

  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_mixed_invalid(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  CHECK_128 f64_mixed_invalid_expected
  CHECK_FLAGS 0x21

  # AVX 256-bit conversions split into two 128-bit operations. The stores
  # check that the split lanes are reassembled in guest order.
  ldmxcsr mxcsr_down(%rip)
  vmovdqu f32_ymm_source(%rip), %ymm0
  vcvtps2dq %ymm0, %ymm1
  CHECK_256 f32_ymm_down_expected
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_up(%rip)
  vmovdqu f64_ymm_source(%rip), %ymm0
  vcvtpd2dq %ymm0, %xmm1
  CHECK_128 f64_ymm_up_expected
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_nearest(%rip)
  vmovdqu f64_ymm_mixed_source(%rip), %ymm0
  vcvtpd2dq %ymm0, %xmm1
  CHECK_128 f64_ymm_mixed_expected
  CHECK_FLAGS 0x21

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.section .rodata
.p2align 5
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

f64_round_source:
  .double 1.5, -2.25
f64_nearest:
  .long 2, -2, 0, 0
f64_down:
  .long 1, -3, 0, 0
f64_up:
  .long 2, -2, 0, 0
f64_zero:
  .long 1, -2, 0, 0

f32_mixed_invalid:
  .long 0x3fc00000, 0x7fc12345, 0x40400000, 0x40800000 # 1.5, qNaN, 3, 4
f32_mixed_invalid_expected:
  .long 2, 0x80000000, 3, 4
f64_mixed_invalid:
  .double 1.5
  .quad 0x7ff8000000000001
f64_mixed_invalid_expected:
  .long 2, 0x80000000, 0, 0

.p2align 5
f32_ymm_source:
  .long 0x3fc00000, 0xbfc00000, 0x40200000, 0xc0200000
  .long 0x3fc00000, 0xbfc00000, 0x40200000, 0xc0200000
f32_ymm_down_expected:
  .long 1, -2, 2, -3, 1, -2, 2, -3

f64_ymm_source:
  .double 1.5, -1.5, 2.5, -2.5
f64_ymm_up_expected:
  .long 2, -1, 3, -2
f64_ymm_mixed_source:
  .double 1.5, 2147483648.0, -2.25
  .quad 0x7ff8000000000001
f64_ymm_mixed_expected:
  .long 2, 0x80000000, -2, 0x80000000

mxcsr_nearest: .long 0x00001f80
mxcsr_down:    .long 0x00003f80
mxcsr_up:      .long 0x00005f80
mxcsr_zero:    .long 0x00007f80

.section .data
.balign 32
observed_mxcsr: .long 0
actual_ymm: .zero 32

.section .note.GNU-stack,"",@progbits
