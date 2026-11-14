# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-sse-f64-arithmetic.S -o /tmp/elf-sse-f64-arithmetic && /tmp/elf-sse-f64-arithmetic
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
  movq \lhs(%rip), %rax
  movq %rax, %xmm0
  movq \rhs(%rip), %rcx
  movq %rcx, %xmm1
  \instruction %xmm1, %xmm0
  movq %xmm0, %rax
  movq \expected(%rip), %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK1 instruction, mode, input, expected, flags
  incl test_number(%rip)
  ldmxcsr \mode(%rip)
  movq \input(%rip), %rax
  movq %rax, %xmm0
  \instruction %xmm0, %xmm0
  movq %xmm0, %rax
  movq \expected(%rip), %rdx
  cmpq %rdx, %rax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

_start:
  # Scalar add and subtraction obey all four MXCSR rounding modes.
  CHECK2 addsd, mxcsr_nearest, f64_one, f64_half_ulp, f64_one, 0x20
  CHECK2 addsd, mxcsr_down, f64_one, f64_half_ulp, f64_one, 0x20
  CHECK2 addsd, mxcsr_up, f64_one, f64_half_ulp, f64_one_next, 0x20
  CHECK2 addsd, mxcsr_zero, f64_one, f64_half_ulp, f64_one, 0x20
  CHECK2 subsd, mxcsr_nearest, f64_one, f64_quarter_ulp, f64_one, 0x20
  CHECK2 subsd, mxcsr_down, f64_one, f64_quarter_ulp, f64_one_prev, 0x20
  CHECK2 subsd, mxcsr_up, f64_one, f64_quarter_ulp, f64_one, 0x20
  CHECK2 subsd, mxcsr_zero, f64_one, f64_quarter_ulp, f64_one_prev, 0x20
  CHECK2 addsd, mxcsr_nearest, f64_one, f64_one, f64_two, 0

  # Multiply, divide, and square root round once to the guest f64 result.
  CHECK2 mulsd, mxcsr_nearest, f64_onepointone, f64_onepointone, f64_mul_nearest, 0x20
  CHECK2 mulsd, mxcsr_down, f64_onepointone, f64_onepointone, f64_mul_down, 0x20
  CHECK2 mulsd, mxcsr_up, f64_onepointone, f64_onepointone, f64_mul_up, 0x20
  CHECK2 mulsd, mxcsr_zero, f64_onepointone, f64_onepointone, f64_mul_down, 0x20
  CHECK2 divsd, mxcsr_nearest, f64_one, f64_three, f64_div_down, 0x20
  CHECK2 divsd, mxcsr_down, f64_one, f64_three, f64_div_down, 0x20
  CHECK2 divsd, mxcsr_up, f64_one, f64_three, f64_div_up, 0x20
  CHECK2 divsd, mxcsr_zero, f64_one, f64_three, f64_div_down, 0x20
  CHECK1 sqrtsd, mxcsr_nearest, f64_two, f64_sqrt_up, 0x20
  CHECK1 sqrtsd, mxcsr_down, f64_two, f64_sqrt_down, 0x20
  CHECK1 sqrtsd, mxcsr_up, f64_two, f64_sqrt_up, 0x20
  CHECK1 sqrtsd, mxcsr_zero, f64_two, f64_sqrt_down, 0x20

  # Exact cancellation chooses -0 only under round-down; same-sign -0 stays -0.
  CHECK2 subsd, mxcsr_nearest, f64_one, f64_one, f64_poszero, 0
  CHECK2 subsd, mxcsr_down, f64_one, f64_one, f64_negzero, 0
  CHECK2 addsd, mxcsr_nearest, f64_negzero, f64_negzero, f64_negzero, 0

  # DAZ suppresses DE and treats input subnormals as signed zero. Without DAZ,
  # arithmetic reports DE; a NaN operand suppresses the denormal exception.
  CHECK2 addsd, mxcsr_clean, f64_tiny, f64_one, f64_one, 0x22
  CHECK2 addsd, mxcsr_daz, f64_tiny, f64_one, f64_one, 0
  CHECK2 addsd, mxcsr_clean, f64_qnan_left, f64_tiny, f64_qnan_left, 0
  CHECK2 addsd, mxcsr_clean, f64_tiny, f64_qnan_left, f64_qnan_left, 0

  # FTZ flushes an exact subnormal result and raises UE|PE when masked.
  CHECK2 mulsd, mxcsr_clean, f64_min_normal, f64_half, f64_exact_subnormal, 0
  CHECK2 mulsd, mxcsr_ftz, f64_min_normal, f64_half, f64_poszero, 0x30
  # FTZ also flushes a tiny exact product that rounds up to min-normal.
  CHECK2 mulsd, mxcsr_clean, f64_min_normal, f64_one_prev, f64_min_normal, 0x30
  CHECK2 mulsd, mxcsr_ftz, f64_min_normal, f64_one_prev, f64_poszero, 0x30

  # NaNs select the first source payload, quiet signaling inputs, and set IE
  # when either consumed source is signaling.
  CHECK2 addsd, mxcsr_clean, f64_qnan_left, f64_qnan_right, f64_qnan_left, 0
  CHECK2 addsd, mxcsr_clean, f64_snan_left, f64_qnan_right, f64_snan_left_quiet, 1
  CHECK2 addsd, mxcsr_clean, f64_qnan_left, f64_snan_right, f64_qnan_left, 1
  CHECK2 addsd, mxcsr_clean, f64_snan_left, f64_snan_right, f64_snan_left_quiet, 1
  CHECK1 sqrtsd, mxcsr_clean, f64_snan_left, f64_snan_left_quiet, 1

  # Invalid non-NaN operations produce the negative default qNaN; divide by
  # zero reports ZE. A pre-existing sticky PE bit remains set after exact work.
  CHECK2 divsd, mxcsr_clean, f64_zero, f64_zero, f64_default_qnan, 1
  CHECK2 divsd, mxcsr_clean, f64_one, f64_zero, f64_posinf, 4
  CHECK1 sqrtsd, mxcsr_clean, f64_minus_one, f64_default_qnan, 1
  CHECK2 addsd, mxcsr_precision_sticky, f64_one, f64_one, f64_two, 0x20

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  movl test_number(%rip), %edi
  mov $60, %eax
  syscall

.data
.balign 8
f64_zero: .quad 0x0000000000000000
f64_poszero: .quad 0x0000000000000000
f64_negzero: .quad 0x8000000000000000
f64_one: .quad 0x3ff0000000000000
f64_one_next: .quad 0x3ff0000000000001
f64_one_prev: .quad 0x3fefffffffffffff
f64_two: .quad 0x4000000000000000
f64_three: .quad 0x4008000000000000
f64_minus_one: .quad 0xbff0000000000000
f64_half: .quad 0x3fe0000000000000
f64_half_ulp: .quad 0x3ca0000000000000
f64_quarter_ulp: .quad 0x3c90000000000000
f64_onepointone: .quad 0x3ff199999999999a
f64_mul_nearest: .quad 0x3ff35c28f5c28f5d
f64_mul_down: .quad 0x3ff35c28f5c28f5d
f64_mul_up: .quad 0x3ff35c28f5c28f5e
f64_div_down: .quad 0x3fd5555555555555
f64_div_up: .quad 0x3fd5555555555556
f64_sqrt_down: .quad 0x3ff6a09e667f3bcc
f64_sqrt_up: .quad 0x3ff6a09e667f3bcd
f64_tiny: .quad 0x0000000000000001
f64_min_normal: .quad 0x0010000000000000
f64_exact_subnormal: .quad 0x0008000000000000
f64_qnan_left: .quad 0x7ff8000000001111
f64_qnan_right: .quad 0x7ff8000000002222
f64_snan_left: .quad 0x7ff0000000003333
f64_snan_left_quiet: .quad 0x7ff8000000003333
f64_snan_right: .quad 0x7ff0000000004444
f64_default_qnan: .quad 0xfff8000000000000
f64_posinf: .quad 0x7ff0000000000000

.balign 4
mxcsr_clean: .long 0x00001f80
mxcsr_nearest: .long 0x00001f80
mxcsr_down: .long 0x00003f80
mxcsr_up: .long 0x00005f80
mxcsr_zero: .long 0x00007f80
mxcsr_daz: .long 0x00001fc0
mxcsr_ftz: .long 0x00009f80
mxcsr_precision_sticky: .long 0x00001fa0
mxcsr_result: .long 0
test_number: .long 0

.section .note.GNU-stack,"",@progbits
