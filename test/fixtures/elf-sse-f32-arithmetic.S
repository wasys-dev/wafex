# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-sse-f32-arithmetic.S -o /tmp/elf-sse-f32-arithmetic && /tmp/elf-sse-f32-arithmetic
.text
.global _start

.macro CHECK_FLAGS expected
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro CHECK2 instruction, mode, lhs, rhs, expected, flags
  incl test_number(%rip)
  ldmxcsr \mode(%rip)
  movl \lhs(%rip), %eax
  movd %eax, %xmm0
  movl \rhs(%rip), %ecx
  movd %ecx, %xmm1
  \instruction %xmm1, %xmm0
  movd %xmm0, %eax
  cmpl $\expected, %eax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK1 instruction, mode, input, expected, flags
  incl test_number(%rip)
  ldmxcsr \mode(%rip)
  movl \input(%rip), %eax
  movd %eax, %xmm0
  \instruction %xmm0, %xmm0
  movd %xmm0, %eax
  cmpl $\expected, %eax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

_start:
  # Add/sub obey all four MXCSR rounding modes and report PE for inexact.
  CHECK2 addss, mxcsr_nearest, f32_one, f32_half_ulp, 0x3f800000, 0x20
  CHECK2 addss, mxcsr_down, f32_one, f32_half_ulp, 0x3f800000, 0x20
  CHECK2 addss, mxcsr_up, f32_one, f32_half_ulp, 0x3f800001, 0x20
  CHECK2 addss, mxcsr_zero, f32_one, f32_half_ulp, 0x3f800000, 0x20
  CHECK2 subss, mxcsr_nearest, f32_one, f32_quarter_ulp, 0x3f800000, 0x20
  CHECK2 subss, mxcsr_down, f32_one, f32_quarter_ulp, 0x3f7fffff, 0x20
  CHECK2 subss, mxcsr_up, f32_one, f32_quarter_ulp, 0x3f800000, 0x20
  CHECK2 subss, mxcsr_zero, f32_one, f32_quarter_ulp, 0x3f7fffff, 0x20
  CHECK2 addss, mxcsr_nearest, f32_one, f32_one, 0x40000000, 0

  # Multiply, divide, and square root use the requested result rounding.
  CHECK2 mulss, mxcsr_nearest, f32_onepointone, f32_onepointone, 0x3f9ae148, 0x20
  CHECK2 mulss, mxcsr_down, f32_onepointone, f32_onepointone, 0x3f9ae148, 0x20
  CHECK2 mulss, mxcsr_up, f32_onepointone, f32_onepointone, 0x3f9ae149, 0x20
  CHECK2 mulss, mxcsr_zero, f32_onepointone, f32_onepointone, 0x3f9ae148, 0x20
  CHECK2 divss, mxcsr_nearest, f32_one, f32_three, 0x3eaaaaab, 0x20
  CHECK2 divss, mxcsr_down, f32_one, f32_three, 0x3eaaaaaa, 0x20
  CHECK2 divss, mxcsr_up, f32_one, f32_three, 0x3eaaaaab, 0x20
  CHECK2 divss, mxcsr_zero, f32_one, f32_three, 0x3eaaaaaa, 0x20
  CHECK1 sqrtss, mxcsr_nearest, f32_two, 0x3fb504f3, 0x20
  CHECK1 sqrtss, mxcsr_down, f32_two, 0x3fb504f3, 0x20
  CHECK1 sqrtss, mxcsr_up, f32_two, 0x3fb504f4, 0x20
  CHECK1 sqrtss, mxcsr_zero, f32_two, 0x3fb504f3, 0x20

  # Exact cancellation preserves the x86 signed-zero rule, including RC=down.
  CHECK2 addss, mxcsr_nearest, f32_one, f32_minus_one, 0, 0
  CHECK2 addss, mxcsr_down, f32_one, f32_minus_one, 0x80000000, 0
  CHECK2 subss, mxcsr_nearest, f32_one, f32_one, 0, 0
  CHECK2 subss, mxcsr_down, f32_one, f32_one, 0x80000000, 0
  CHECK2 addss, mxcsr_nearest, f32_negzero, f32_negzero, 0x80000000, 0

  # DAZ suppresses DE and treats input subnormals as signed zero; otherwise
  # arithmetic reports DE. A NaN operand suppresses DE on this hardware.
  CHECK2 addss, mxcsr_clean, f32_tiny, f32_one, 0x3f800000, 0x22
  CHECK2 addss, mxcsr_daz, f32_tiny, f32_one, 0x3f800000, 0
  CHECK2 addss, mxcsr_clean, f32_qnan_left, f32_tiny, 0x7fc12345, 0

  # FTZ flushes even an exact subnormal result and raises UE|PE.
  CHECK2 mulss, mxcsr_clean, f32_min_normal, f32_half, 0x00400000, 0
  CHECK2 mulss, mxcsr_ftz, f32_min_normal, f32_half, 0, 0x30

  # NaN payload selection follows the destination/first source; sNaNs quiet
  # in place and set IE. Invalid non-NaN operations produce the default qNaN.
  CHECK2 addss, mxcsr_clean, f32_qnan_left, f32_qnan_right, 0x7fc12345, 0
  CHECK2 addss, mxcsr_clean, f32_snan_left, f32_one, 0x7fc12345, 1
  CHECK2 addss, mxcsr_clean, f32_qnan_left, f32_snan_right, 0x7fc12345, 1
  CHECK2 divss, mxcsr_clean, f32_zero, f32_zero, 0xffc00000, 1
  CHECK2 divss, mxcsr_clean, f32_one, f32_zero, 0x7f800000, 4
  CHECK1 sqrtss, mxcsr_clean, f32_minus_one, 0xffc00000, 1

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  movl test_number(%rip), %edi
  mov $60, %eax
  syscall

.data
.balign 4
f32_zero:
  .long 0x00000000
f32_negzero:
  .long 0x80000000
f32_one:
  .long 0x3f800000
f32_minus_one:
  .long 0xbf800000
f32_two:
  .long 0x40000000
f32_three:
  .long 0x40400000
f32_half:
  .long 0x3f000000
f32_half_ulp:
  .long 0x33800000
f32_quarter_ulp:
  .long 0x33000000
f32_onepointone:
  .long 0x3f8ccccd
f32_tiny:
  .long 0x00000001
f32_min_normal:
  .long 0x00800000
f32_qnan_left:
  .long 0x7fc12345
f32_qnan_right:
  .long 0x7fc23456
f32_snan_left:
  .long 0x7f812345
f32_snan_right:
  .long 0x7f823456

.balign 4
mxcsr_clean:
  .long 0x00001f80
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
mxcsr_result:
  .long 0
test_number:
  .long 0

.section .note.GNU-stack,"",@progbits
