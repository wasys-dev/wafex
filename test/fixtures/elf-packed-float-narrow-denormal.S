# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-packed-float-narrow-denormal.S -o /tmp/elf-packed-float-narrow-denormal && /tmp/elf-packed-float-narrow-denormal
.text
.global _start
.type _start,@function

.macro CHECK_NARROW input, mxcsr, expected, flags
  ldmxcsr \mxcsr(%rip)
  movupd \input(%rip), %xmm0
  # Source and destination alias to exercise the post-RA snapshot.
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
  # f64 subnormal inputs set DE|UE|PE when DAZ is clear. Directed rounding
  # may produce a signed f32 min-subnormal; FTZ flushes it back to signed zero.
  CHECK_NARROW f64_subnormal_pd, mxcsr_clean, signed_zero_ps, 0x32
  CHECK_NARROW f64_subnormal_pd, mxcsr_down, down_subnormal_ps, 0x32
  CHECK_NARROW f64_subnormal_pd, mxcsr_up, up_subnormal_ps, 0x32
  CHECK_NARROW f64_subnormal_pd, mxcsr_zero, signed_zero_ps, 0x32
  CHECK_NARROW f64_subnormal_pd, mxcsr_ftz_down, signed_zero_ps, 0x32
  CHECK_NARROW f64_subnormal_pd, mxcsr_ftz_up, signed_zero_ps, 0x32
  CHECK_NARROW f64_subnormal_pd, mxcsr_daz, signed_zero_ps, 0x00
  CHECK_NARROW f64_subnormal_pd, mxcsr_daz_ftz, signed_zero_ps, 0x00

  # An exact f32 subnormal normally raises no flags. FTZ flushes it and sets
  # UE|PE even though the pre-flush conversion was exact.
  CHECK_NARROW exact_f32_subnormal_pd, mxcsr_clean, exact_subnormal_ps, 0x00
  CHECK_NARROW exact_f32_subnormal_pd, mxcsr_ftz, signed_zero_ps, 0x30

  # Inexact tiny values raise UE|PE; FTZ makes both rounded subnormal lanes 0.
  CHECK_NARROW inexact_tiny_pd, mxcsr_clean, inexact_tiny_nearest_ps, 0x30
  CHECK_NARROW inexact_tiny_pd, mxcsr_ftz, signed_zero_ps, 0x30

  # This input rounds to min-normal in nearest mode, but FTZ still flushes it
  # because the exact source is below min-normal. Exact min-normal stays intact.
  CHECK_NARROW below_min_normal_pd, mxcsr_clean, below_min_normal_nearest_ps, 0x30
  CHECK_NARROW below_min_normal_pd, mxcsr_ftz, signed_zero_ps, 0x30
  CHECK_NARROW exact_min_normal_pd, mxcsr_ftz, exact_min_normal_ps, 0x00

  # NaN flags and denormal/underflow flags accumulate across lanes. DAZ affects
  # only the denormal lane and suppresses its DE|UE|PE contribution.
  CHECK_NARROW qnan_denormal_pd, mxcsr_clean, qnan_denormal_ps, 0x32
  CHECK_NARROW qnan_denormal_pd, mxcsr_daz, qnan_zero_ps, 0x00
  CHECK_NARROW snan_denormal_pd, mxcsr_clean, snan_denormal_ps, 0x33
  CHECK_NARROW snan_denormal_pd, mxcsr_daz, snan_zero_ps, 0x01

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
f64_subnormal_pd:
  .quad 0x0000000000000001, 0x8000000000000001
exact_f32_subnormal_pd:
  .quad 0x36a0000000000000, 0xb6a0000000000000
inexact_tiny_pd:
  .quad 0x36a8000000000000, 0xb6a8000000000000
below_min_normal_pd:
  .quad 0x380fffffe0000000, 0xb80fffffe0000000
exact_min_normal_pd:
  .quad 0x3810000000000000, 0xb810000000000000
qnan_denormal_pd:
  .quad 0x7ff8123456789abc, 0x0000000000000001
snan_denormal_pd:
  .quad 0x7ff0123456789abc, 0x0000000000000001

.p2align 4
signed_zero_ps:
  .long 0x00000000, 0x80000000, 0, 0
down_subnormal_ps:
  .long 0x00000000, 0x80000001, 0, 0
up_subnormal_ps:
  .long 0x00000001, 0x80000000, 0, 0
exact_subnormal_ps:
  .long 0x00000001, 0x80000001, 0, 0
inexact_tiny_nearest_ps:
  .long 0x00000002, 0x80000002, 0, 0
below_min_normal_nearest_ps:
  .long 0x00800000, 0x80800000, 0, 0
exact_min_normal_ps:
  .long 0x00800000, 0x80800000, 0, 0
qnan_denormal_ps:
  .long 0x7fc091a2, 0x00000000, 0, 0
qnan_zero_ps:
  .long 0x7fc091a2, 0x00000000, 0, 0
snan_denormal_ps:
  .long 0x7fc091a2, 0x00000000, 0, 0
snan_zero_ps:
  .long 0x7fc091a2, 0x00000000, 0, 0

.balign 4
mxcsr_clean:
  .long 0x00001f80
mxcsr_daz:
  .long 0x00001fc0
mxcsr_ftz:
  .long 0x00009f80
mxcsr_daz_ftz:
  .long 0x00009fc0
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80
mxcsr_zero:
  .long 0x00007f80
mxcsr_ftz_down:
  .long 0x0000bf80
mxcsr_ftz_up:
  .long 0x0000df80

.section .note.GNU-stack,"",@progbits

.data
.balign 4
observed_mxcsr:
  .long 0
