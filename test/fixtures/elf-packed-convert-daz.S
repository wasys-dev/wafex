# SPDX-License-Identifier: MIT
# Build and run on x86-64 with SSE2 and AVX:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-packed-convert-daz.S -o /tmp/elf-packed-convert-daz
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

.macro CHECK_DAZ expected
  mov observed_mxcsr(%rip), %eax
  and $0x40, %eax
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
  # Without DAZ, subnormal-to-integer conversions produce zero and set PE on
  # this host. No denormal-operand flag is raised by these conversions.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f32_subnormals(%rip), %xmm0
  cvttps2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_daz_nearest(%rip)
  movdqu f32_subnormals(%rip), %xmm0
  cvttps2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0
  CHECK_DAZ 0x40

  # Rounded f32 conversion also sees signed zeros after DAZ under all RC modes.
  ldmxcsr mxcsr_daz_nearest(%rip)
  movdqu f32_subnormals(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0
  CHECK_DAZ 0x40

  ldmxcsr mxcsr_daz_down(%rip)
  movdqu f32_subnormals(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0

  ldmxcsr mxcsr_daz_up(%rip)
  movdqu f32_subnormals(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0

  ldmxcsr mxcsr_daz_zero(%rip)
  movdqu f32_subnormals(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0

  # DAZ only suppresses the subnormal lane's PE. A separate normal fractional
  # lane still sets PE, and the DAZ control bit remains unchanged.
  ldmxcsr mxcsr_daz_nearest(%rip)
  movdqu f32_mixed(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 f32_mixed_expected
  CHECK_FLAGS 0x20
  CHECK_DAZ 0x40

  # An invalid lane sets IE; the DAZ-adjusted subnormal lane adds no PE.
  ldmxcsr mxcsr_daz_nearest(%rip)
  movdqu f32_subnormal_invalid(%rip), %xmm0
  cvtps2dq %xmm0, %xmm1
  CHECK_128 f32_subnormal_invalid_expected
  CHECK_FLAGS 0x01

  # Existing sticky PE is preserved while DAZ suppresses new precision flags.
  ldmxcsr mxcsr_daz_pe(%rip)
  movdqu f32_subnormals(%rip), %xmm0
  cvttps2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0x20

  # The f64 conversion uses the same DAZ behavior and keeps the output's high
  # half zero. Without DAZ it records PE; with DAZ it records no new status.
  ldmxcsr mxcsr_nearest(%rip)
  movdqu f64_subnormals(%rip), %xmm0
  cvttpd2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0x20

  ldmxcsr mxcsr_daz_nearest(%rip)
  movdqu f64_subnormals(%rip), %xmm0
  cvttpd2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0
  CHECK_DAZ 0x40

  ldmxcsr mxcsr_daz_up(%rip)
  movdqu f64_subnormals(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0

  ldmxcsr mxcsr_daz_nearest(%rip)
  movdqu f64_mixed(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  CHECK_128 f64_mixed_expected
  CHECK_FLAGS 0x20
  CHECK_DAZ 0x40

  ldmxcsr mxcsr_daz_nearest(%rip)
  movdqu f64_subnormal_invalid(%rip), %xmm0
  cvtpd2dq %xmm0, %xmm1
  CHECK_128 f64_subnormal_invalid_expected
  CHECK_FLAGS 0x01

  # AVX 256-bit split conversions must apply DAZ independently to both halves.
  ldmxcsr mxcsr_daz_nearest(%rip)
  vmovdqu f32_ymm_subnormals(%rip), %ymm0
  vcvtps2dq %ymm0, %ymm1
  CHECK_256 i32_zeros_ymm
  CHECK_FLAGS 0
  CHECK_DAZ 0x40

  ldmxcsr mxcsr_daz_nearest(%rip)
  vmovdqu f64_ymm_subnormals(%rip), %ymm0
  vcvtpd2dq %ymm0, %xmm1
  CHECK_128 i32_zeros
  CHECK_FLAGS 0
  CHECK_DAZ 0x40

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
f32_subnormals:
  .long 0x00000001, 0x80000001, 0x00400000, 0x80400000
f32_mixed:
  .long 0x00000001, 0x3fc00000, 0x40400000, 0x40800000 # subnormal, 1.5, 3, 4
f32_mixed_expected:
  .long 0, 2, 3, 4
f32_subnormal_invalid:
  .long 0x00000001, 0x7fc12345, 0x40400000, 0x40800000
f32_subnormal_invalid_expected:
  .long 0, 0x80000000, 3, 4
f64_subnormals:
  .quad 0x0000000000000001, 0x8000000000000001
f64_mixed:
  .quad 0x0000000000000001
  .double 1.5
f64_mixed_expected:
  .long 0, 2, 0, 0
f64_subnormal_invalid:
  .quad 0x0000000000000001, 0x7ff8000000000001
f64_subnormal_invalid_expected:
  .long 0, 0x80000000, 0, 0

.p2align 5
f32_ymm_subnormals:
  .long 0x00000001, 0x80000001, 0x00400000, 0x80400000
  .long 0x00000002, 0x80000002, 0x00200000, 0x80200000
f64_ymm_subnormals:
  .quad 0x0000000000000001, 0x8000000000000001
  .quad 0x0000000000000002, 0x8000000000000002

i32_zeros: .long 0, 0, 0, 0
i32_zeros_ymm:
  .long 0, 0, 0, 0, 0, 0, 0, 0

mxcsr_nearest:    .long 0x00001f80
mxcsr_daz_nearest:.long 0x00001fc0
mxcsr_daz_down:   .long 0x00003fc0
mxcsr_daz_up:     .long 0x00005fc0
mxcsr_daz_zero:   .long 0x00007fc0
mxcsr_daz_pe:     .long 0x00001fe0

.section .data
.balign 32
observed_mxcsr: .long 0
actual_ymm: .zero 32

.section .note.GNU-stack,"",@progbits
