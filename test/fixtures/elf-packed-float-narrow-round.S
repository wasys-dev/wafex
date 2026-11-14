# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-packed-float-narrow-round.S -o /tmp/elf-packed-float-narrow-round && /tmp/elf-packed-float-narrow-round
.text
.global _start
.type _start,@function

.macro CHECK_MODE mxcsr, expected
  ldmxcsr \mxcsr(%rip)
  movupd halfway_pd(%rip), %xmm0
  # Source and destination alias to exercise the post-RA-safe lowering.
  cvtpd2ps %xmm0, %xmm0
  movdqu \expected(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $0x20, %eax
  jne .Lfail
.endm

.macro CHECK_OVERFLOW_MODE mxcsr, input, expected, flags
  ldmxcsr \mxcsr(%rip)
  movupd \input(%rip), %xmm0
  cvtpd2ps %xmm0, %xmm0
  movdqu \expected(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $\flags, %eax
  jne .Lfail
.endm

_start:
  # The inputs are exactly halfway between adjacent f32 values. Directed
  # rounding differs for positive and negative lanes; each mode raises PE.
  CHECK_MODE mxcsr_nearest, result_nearest
  CHECK_MODE mxcsr_down, result_down
  CHECK_MODE mxcsr_up, result_up
  CHECK_MODE mxcsr_zero, result_zero

  # Just above +/-FLT_MAX, directed rounding away from zero selects infinity
  # and OE; rounding toward zero selects max-finite with PE only.
  CHECK_OVERFLOW_MODE mxcsr_nearest, near_overflow_pd, near_overflow_nearest, 0x20
  CHECK_OVERFLOW_MODE mxcsr_down, near_overflow_pd, near_overflow_down, 0x28
  CHECK_OVERFLOW_MODE mxcsr_up, near_overflow_pd, near_overflow_up, 0x28
  CHECK_OVERFLOW_MODE mxcsr_zero, near_overflow_pd, near_overflow_zero, 0x20

  # Beyond the nearest overflow midpoint but below 2^128, toward-zero still
  # returns max-finite without OE; the away-from-zero modes return infinity.
  CHECK_OVERFLOW_MODE mxcsr_nearest, midpoint_above_pd, exponent_overflow_nearest, 0x28
  CHECK_OVERFLOW_MODE mxcsr_down, midpoint_above_pd, exponent_overflow_down, 0x28
  CHECK_OVERFLOW_MODE mxcsr_up, midpoint_above_pd, exponent_overflow_up, 0x28
  CHECK_OVERFLOW_MODE mxcsr_zero, midpoint_above_pd, near_overflow_zero, 0x20

  # At +/-2^128 and larger magnitudes, toward-zero returns max-finite but
  # still sets OE. (The result bits alone are insufficient to infer OE.)
  CHECK_OVERFLOW_MODE mxcsr_nearest, exponent_overflow_pd, exponent_overflow_nearest, 0x28
  CHECK_OVERFLOW_MODE mxcsr_down, exponent_overflow_pd, exponent_overflow_down, 0x28
  CHECK_OVERFLOW_MODE mxcsr_up, exponent_overflow_pd, exponent_overflow_up, 0x28
  CHECK_OVERFLOW_MODE mxcsr_zero, exponent_overflow_pd, exponent_overflow_zero, 0x28
  CHECK_OVERFLOW_MODE mxcsr_nearest, large_exponent_overflow_pd, exponent_overflow_nearest, 0x28
  CHECK_OVERFLOW_MODE mxcsr_down, large_exponent_overflow_pd, exponent_overflow_down, 0x28
  CHECK_OVERFLOW_MODE mxcsr_up, large_exponent_overflow_pd, exponent_overflow_up, 0x28
  CHECK_OVERFLOW_MODE mxcsr_zero, large_exponent_overflow_pd, exponent_overflow_zero, 0x28

  # Exact finite values preserve a clear PE status.
  ldmxcsr mxcsr_nearest(%rip)
  movupd exact_pd(%rip), %xmm0
  cvtpd2ps %xmm0, %xmm0
  movdqu result_exact(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  testl $0x20, observed_mxcsr(%rip)
  jnz .Lfail

  # NaN payload narrowing keeps the sign and high payload bits; signalling
  # NaNs are quieted and set IE without setting PE.
  ldmxcsr mxcsr_nearest(%rip)
  movupd nan_pd(%rip), %xmm0
  cvtpd2ps %xmm0, %xmm0
  movdqu result_nan(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $0x01, %eax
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
halfway_pd:
  .quad 0x3ff0000010000000, 0xbff0000010000000
near_overflow_pd:
  .quad 0x47efffffe0000001, 0xc7efffffe0000001
midpoint_above_pd:
  .quad 0x47effffff0000001, 0xc7effffff0000001
exponent_overflow_pd:
  .quad 0x47f0000000000000, 0xc7f0000000000000
large_exponent_overflow_pd:
  .quad 0x4c70000000000000, 0xcc70000000000000
exact_pd:
  .quad 0x3ff0000000000000, 0xc000000000000000
nan_pd:
  .quad 0x7ff0123456789abc, 0xfff8123456789abc

.p2align 4
result_nearest:
  .long 0x3f800000, 0xbf800000, 0, 0
result_down:
  .long 0x3f800000, 0xbf800001, 0, 0
result_up:
  .long 0x3f800001, 0xbf800000, 0, 0
result_zero:
  .long 0x3f800000, 0xbf800000, 0, 0
near_overflow_nearest:
  .long 0x7f7fffff, 0xff7fffff, 0, 0
near_overflow_down:
  .long 0x7f7fffff, 0xff800000, 0, 0
near_overflow_up:
  .long 0x7f800000, 0xff7fffff, 0, 0
near_overflow_zero:
  .long 0x7f7fffff, 0xff7fffff, 0, 0
exponent_overflow_nearest:
  .long 0x7f800000, 0xff800000, 0, 0
exponent_overflow_down:
  .long 0x7f7fffff, 0xff800000, 0, 0
exponent_overflow_up:
  .long 0x7f800000, 0xff7fffff, 0, 0
exponent_overflow_zero:
  .long 0x7f7fffff, 0xff7fffff, 0, 0
result_exact:
  .long 0x3f800000, 0xc0000000, 0, 0
result_nan:
  .long 0x7fc091a2, 0xffc091a2, 0, 0

.balign 4
mxcsr_nearest:
  .long 0x00001f80
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80
mxcsr_zero:
  .long 0x00007f80
.section .note.GNU-stack,"",@progbits

.data
.balign 4
observed_mxcsr:
  .long 0
