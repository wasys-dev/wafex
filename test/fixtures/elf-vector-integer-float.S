# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-vector-integer-float.S -o /tmp/elf-vector-integer-float && /tmp/elf-vector-integer-float
.text
.global _start

.macro CHECK_CVTDQ2PS mode, expected
  ldmxcsr \mode(%rip)
  cvtdq2ps f32_input(%rip), %xmm0
  movdqu \expected(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr mxcsr_result(%rip)
  testl $0x20, mxcsr_result(%rip)
  jz .Lfail
.endm

_start:
  # CVTDQ2PS follows all four MXCSR rounding modes and sets sticky PE for inexact lanes.
  CHECK_CVTDQ2PS mxcsr_nearest, f32_nearest
  CHECK_CVTDQ2PS mxcsr_down, f32_down
  CHECK_CVTDQ2PS mxcsr_up, f32_up
  CHECK_CVTDQ2PS mxcsr_zero, f32_zero

  # Exact conversions do not set PE when the flag starts clear.
  ldmxcsr mxcsr_nearest(%rip)
  cvtdq2ps f32_exact_input(%rip), %xmm0
  movdqu f32_exact_result(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr mxcsr_result(%rip)
  testl $0x20, mxcsr_result(%rip)
  jnz .Lfail

  # CVTDQ2PD converts two low signed dwords to exact f64 lanes.
  cvtdq2pd f64_input_i32(%rip), %xmm0
  movdqu f64_exact_result(%rip), %xmm1
  pcmpeqb %xmm1, %xmm0
  pmovmskb %xmm0, %eax
  cmp $0xffff, %eax
  jne .Lfail
  stmxcsr mxcsr_result(%rip)
  testl $0x20, mxcsr_result(%rip)
  jnz .Lfail

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
f32_input:
  .long 16777217, -16777217, 2147483647, -2147483648
f32_nearest:
  .long 0x4b800000, 0xcb800000, 0x4f000000, 0xcf000000
f32_down:
  .long 0x4b800000, 0xcb800001, 0x4effffff, 0xcf000000
f32_up:
  .long 0x4b800001, 0xcb800000, 0x4f000000, 0xcf000000
f32_zero:
  .long 0x4b800000, 0xcb800000, 0x4effffff, 0xcf000000

f32_exact_input:
  .long 1, -2, 0, 4
f32_exact_result:
  .long 0x3f800000, 0xc0000000, 0x00000000, 0x40800000

.balign 8
f64_input_i32:
  .long 2147483647, -2147483648
f64_exact_result:
  .quad 0x41dfffffffc00000, 0xc1e0000000000000

.balign 4
mxcsr_nearest:
  .long 0x00001f80
mxcsr_down:
  .long 0x00003f80
mxcsr_up:
  .long 0x00005f80
mxcsr_zero:
  .long 0x00007f80
mxcsr_result:
  .long 0

.section .note.GNU-stack,"",@progbits
