# SPDX-License-Identifier: MIT
# Build and run on x86-64 with SSE4.1:
# clang --target=x86_64-unknown-linux-gnu -msse4.1 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-scalar-round.S -o /tmp/elf-scalar-round && /tmp/elf-scalar-round
.text
.global _start

.macro CHECK_ROUNDSS mode, source, expected
  movdqu vector1_f32(%rip), %xmm0
  movdqu \source(%rip), %xmm1
  roundss $\mode, %xmm1, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

.macro CHECK_ROUNDSD mode, source, expected
  movdqu vector1_f64(%rip), %xmm0
  movdqu \source(%rip), %xmm1
  roundsd $\mode, %xmm1, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
.endm

_start:
  # Explicit nearest-even, down, up, and truncate; all upper lanes come from Vector1.
  CHECK_ROUNDSS 0x8, f32_positive_half, f32_positive_nearest
  CHECK_ROUNDSS 0x9, f32_positive_half, f32_positive_down
  CHECK_ROUNDSS 0xa, f32_positive_half, f32_positive_up
  CHECK_ROUNDSS 0xb, f32_positive_half, f32_positive_trunc
  CHECK_ROUNDSD 0x8, f64_negative_half, f64_negative_nearest
  CHECK_ROUNDSD 0x9, f64_negative_half, f64_negative_down
  CHECK_ROUNDSD 0xa, f64_negative_half, f64_negative_up
  CHECK_ROUNDSD 0xb, f64_negative_half, f64_negative_trunc

  # Host mode follows MXCSR.RC. Bit 3 suppresses precision exceptions as with ROUNDSS/ROUNDSD.
  ldmxcsr mxcsr_down(%rip)
  CHECK_ROUNDSS 0xc, f32_positive_half, f32_positive_down
  CHECK_ROUNDSD 0xc, f64_negative_half, f64_negative_down
  ldmxcsr mxcsr_up(%rip)
  CHECK_ROUNDSS 0xc, f32_positive_half, f32_positive_up
  CHECK_ROUNDSD 0xc, f64_negative_half, f64_negative_up

  # Integral rounding preserves signed zero, infinities, and quiet-NaN payload bits on x86.
  CHECK_ROUNDSS 0x8, f32_positive_zero, f32_positive_zero_result
  CHECK_ROUNDSS 0x8, f32_negative_zero, f32_negative_zero_result
  CHECK_ROUNDSS 0x8, f32_positive_inf, f32_positive_inf_result
  CHECK_ROUNDSS 0x8, f32_negative_inf, f32_negative_inf_result
  CHECK_ROUNDSS 0x8, f32_qnan, f32_qnan_result
  CHECK_ROUNDSD 0x8, f64_positive_zero, f64_positive_zero_result
  CHECK_ROUNDSD 0x8, f64_negative_zero, f64_negative_zero_result
  CHECK_ROUNDSD 0x8, f64_positive_inf, f64_positive_inf_result
  CHECK_ROUNDSD 0x8, f64_negative_inf, f64_negative_inf_result
  CHECK_ROUNDSD 0x8, f64_qnan, f64_qnan_result

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
vector1_f32:
  .long 0x42f60000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_positive_half:
  .long 0x3fc00000, 0, 0, 0
f32_positive_nearest:
  .long 0x40000000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_positive_down:
  .long 0x3f800000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_positive_up:
  .long 0x40000000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_positive_trunc:
  .long 0x3f800000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_positive_zero:
  .long 0x00000000, 0, 0, 0
f32_positive_zero_result:
  .long 0x00000000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_negative_zero:
  .long 0x80000000, 0, 0, 0
f32_negative_zero_result:
  .long 0x80000000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_positive_inf:
  .long 0x7f800000, 0, 0, 0
f32_positive_inf_result:
  .long 0x7f800000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_negative_inf:
  .long 0xff800000, 0, 0, 0
f32_negative_inf_result:
  .long 0xff800000, 0xc1100000, 0x3f000000, 0xbfc00000
f32_qnan:
  .long 0x7fc12345, 0, 0, 0
f32_qnan_result:
  .long 0x7fc12345, 0xc1100000, 0x3f000000, 0xbfc00000

.balign 16
vector1_f64:
  .quad 0x4014000000000000, 0xc01c000000000000
f64_negative_half:
  .quad 0xc004000000000000, 0
f64_negative_nearest:
  .quad 0xc000000000000000, 0xc01c000000000000
f64_negative_down:
  .quad 0xc008000000000000, 0xc01c000000000000
f64_negative_up:
  .quad 0xc000000000000000, 0xc01c000000000000
f64_negative_trunc:
  .quad 0xc000000000000000, 0xc01c000000000000
f64_positive_zero:
  .quad 0x0000000000000000, 0
f64_positive_zero_result:
  .quad 0x0000000000000000, 0xc01c000000000000
f64_negative_zero:
  .quad 0x8000000000000000, 0
f64_negative_zero_result:
  .quad 0x8000000000000000, 0xc01c000000000000
f64_positive_inf:
  .quad 0x7ff0000000000000, 0
f64_positive_inf_result:
  .quad 0x7ff0000000000000, 0xc01c000000000000
f64_negative_inf:
  .quad 0xfff0000000000000, 0
f64_negative_inf_result:
  .quad 0xfff0000000000000, 0xc01c000000000000
f64_qnan:
  .quad 0x7ff8123456789abc, 0
f64_qnan_result:
  .quad 0x7ff8123456789abc, 0xc01c000000000000

.balign 4
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80

.section .note.GNU-stack,"",@progbits
