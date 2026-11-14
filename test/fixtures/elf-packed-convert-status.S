# SPDX-License-Identifier: MIT
# Build and run on x86-64 with SSE2:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-packed-convert-status.S -o /tmp/elf-packed-convert-status
.text
.global _start
.type _start,@function

.macro CHECK_CVTTPS_STATUS input, initial_mxcsr, expected_flags
  ldmxcsr \initial_mxcsr(%rip)
  movdqu \input(%rip), %xmm0
  cvttps2dq %xmm0, %xmm1
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $\expected_flags, %eax
  jne .Lfail
.endm

.macro CHECK_CVTTPD_STATUS input, initial_mxcsr, expected_flags
  ldmxcsr \initial_mxcsr(%rip)
  movdqu \input(%rip), %xmm0
  cvttpd2dq %xmm0, %xmm1
  stmxcsr observed_mxcsr(%rip)
  mov observed_mxcsr(%rip), %eax
  and $0x3f, %eax
  cmp $\expected_flags, %eax
  jne .Lfail
.endm

_start:
  # IE (bit 0) and PE (bit 5) are accumulated independently across lanes.
  CHECK_CVTTPS_STATUS f32_fractional, mxcsr_clear, 0x20
  CHECK_CVTTPS_STATUS f32_invalid, mxcsr_clear, 0x01
  CHECK_CVTTPS_STATUS f32_mixed, mxcsr_clear, 0x21

  # Existing sticky flags survive exact conversions and invalid lanes do not
  # create PE on their own.
  CHECK_CVTTPS_STATUS f32_exact, mxcsr_initial_pe, 0x20
  CHECK_CVTTPS_STATUS f32_invalid, mxcsr_initial_pe, 0x21

  # CVTTPD2DQ's truncating path checks the original f64 lanes as well.
  CHECK_CVTTPD_STATUS f64_fractional, mxcsr_clear, 0x20
  CHECK_CVTTPD_STATUS f64_invalid, mxcsr_clear, 0x01
  CHECK_CVTTPD_STATUS f64_mixed, mxcsr_clear, 0x21
  CHECK_CVTTPD_STATUS f64_exact, mxcsr_initial_ie, 0x01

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
f32_fractional:
  .long 0x3fc00000, 0xc0100000, 0x40400000, 0x40800000 # 1.5, -2.25, 3, 4
f32_invalid:
  .long 0x7fc12345, 0x7f800000, 0x4f000000, 0xcf000000 # qNaN, +inf, +2^31, -2^31
f32_mixed:
  .long 0x3fc00000, 0x7fc12345, 0x40400000, 0x40800000 # 1.5, qNaN, 3, 4
f32_exact:
  .long 0x3f800000, 0xc0000000, 0x40400000, 0x40800000 # 1, -2, 3, 4

f64_fractional:
  .double 1.5, -2.25
f64_invalid:
  .double 2147483648.5
  .quad 0x7ff8000000000001 # qNaN
f64_mixed:
  .double 1.5
  .quad 0x7ff8000000000001 # qNaN
f64_exact:
  .double 2.0, -4.0

.balign 4
mxcsr_clear:      .long 0x00001f80
mxcsr_initial_pe: .long 0x00001fa0
mxcsr_initial_ie: .long 0x00001f81

.section .data
.balign 4
observed_mxcsr:   .long 0

.section .note.GNU-stack,"",@progbits
