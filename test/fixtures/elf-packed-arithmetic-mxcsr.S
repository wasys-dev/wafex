# SPDX-License-Identifier: MIT
# Build and run the native reference on x86-64:
# clang --target=x86_64-unknown-linux-gnu -msse2 -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-packed-arithmetic-mxcsr.S \
#   -DPACKED_ARITHMETIC_UNMASKED_FAULT=0 -o /tmp/elf-packed-arithmetic-mxcsr \
#   && /tmp/elf-packed-arithmetic-mxcsr
#
# For the final #XM case, pass the address printed for
# packed_arithmetic_fault_site to run-elf.mjs as the expected fault RIP and
# check MXCSR with --expect-fault-mxcsr=0x1f05 and XMM0 with
# --expect-fault-xmm0=0x40400000400000003f80000000000000.

#ifndef PACKED_ARITHMETIC_UNMASKED_FAULT
#define PACKED_ARITHMETIC_UNMASKED_FAULT 1
#endif

.text
.global _start
.type _start,@function

.macro CHECK_FLAGS expected
  stmxcsr mxcsr_result(%rip)
  movl mxcsr_result(%rip), %eax
  andl $0x3f, %eax
  cmpl $\expected, %eax
  jne .Lfail
.endm

.macro CHECK_PS instruction, mode, lhs, rhs, expected, flags
  incl test_number(%rip)
  ldmxcsr \mode(%rip)
  movdqu \lhs(%rip), %xmm0
  movdqu \rhs(%rip), %xmm1
  \instruction %xmm1, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_PS_UNARY instruction, mode, input, expected, flags
  incl test_number(%rip)
  ldmxcsr \mode(%rip)
  movdqu \input(%rip), %xmm0
  \instruction %xmm0, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_PD instruction, mode, lhs, rhs, expected, flags
  incl test_number(%rip)
  ldmxcsr \mode(%rip)
  movdqu \lhs(%rip), %xmm0
  movdqu \rhs(%rip), %xmm1
  \instruction %xmm1, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

.macro CHECK_PD_UNARY instruction, mode, input, expected, flags
  incl test_number(%rip)
  ldmxcsr \mode(%rip)
  movdqu \input(%rip), %xmm0
  \instruction %xmm0, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm2, %xmm0
  pmovmskb %xmm0, %eax
  cmpl $0xffff, %eax
  jne .Lfail
  CHECK_FLAGS \flags
.endm

_start:
  # Packed f32 arithmetic obeys all four MXCSR rounding controls.
  CHECK_PS addps, mxcsr_nearest, f32_ones, f32_half_ulp, f32_ones, 0x20
  CHECK_PS addps, mxcsr_down, f32_ones, f32_half_ulp, f32_ones, 0x20
  CHECK_PS addps, mxcsr_up, f32_ones, f32_half_ulp, f32_next_ones, 0x20
  CHECK_PS addps, mxcsr_zero, f32_ones, f32_half_ulp, f32_ones, 0x20

  CHECK_PS subps, mxcsr_nearest, f32_ones, f32_quarter_ulp, f32_ones, 0x20
  CHECK_PS subps, mxcsr_down, f32_ones, f32_quarter_ulp, f32_prev_ones, 0x20
  CHECK_PS subps, mxcsr_up, f32_ones, f32_quarter_ulp, f32_ones, 0x20
  CHECK_PS subps, mxcsr_zero, f32_ones, f32_quarter_ulp, f32_prev_ones, 0x20

  CHECK_PS mulps, mxcsr_nearest, f32_onepointone, f32_onepointone, f32_mul_nearest, 0x20
  CHECK_PS mulps, mxcsr_down, f32_onepointone, f32_onepointone, f32_mul_nearest, 0x20
  CHECK_PS mulps, mxcsr_up, f32_onepointone, f32_onepointone, f32_mul_up, 0x20
  CHECK_PS mulps, mxcsr_zero, f32_onepointone, f32_onepointone, f32_mul_nearest, 0x20

  CHECK_PS divps, mxcsr_nearest, f32_ones, f32_threes, f32_div_nearest, 0x20
  CHECK_PS divps, mxcsr_down, f32_ones, f32_threes, f32_div_down, 0x20
  CHECK_PS divps, mxcsr_up, f32_ones, f32_threes, f32_div_nearest, 0x20
  CHECK_PS divps, mxcsr_zero, f32_ones, f32_threes, f32_div_down, 0x20

  CHECK_PS_UNARY sqrtps, mxcsr_nearest, f32_twos, f32_sqrt_nearest, 0x20
  CHECK_PS_UNARY sqrtps, mxcsr_down, f32_twos, f32_sqrt_nearest, 0x20
  CHECK_PS_UNARY sqrtps, mxcsr_up, f32_twos, f32_sqrt_up, 0x20
  CHECK_PS_UNARY sqrtps, mxcsr_zero, f32_twos, f32_sqrt_nearest, 0x20

  # The f64 vector path uses the same runtime/MXCSR handling.
  CHECK_PD addpd, mxcsr_up, f64_ones, f64_half_ulp, f64_next_ones, 0x20
  CHECK_PD divpd, mxcsr_down, f64_ones, f64_threes, f64_div_down, 0x20
  CHECK_PD_UNARY sqrtpd, mxcsr_up, f64_twos, f64_sqrt_up, 0x20

  # Per-lane status flags are unioned: one lane raises DE while another raises
  # PE. DAZ clears the input-denormal flag and turns that lane into 1.0 + 0.0.
  CHECK_PS addps, mxcsr_nearest, f32_daz_input, f32_daz_rhs, f32_daz_expected, 0x22
  CHECK_PS addps, mxcsr_daz, f32_daz_input, f32_daz_rhs, f32_daz_expected, 0x20

  # FTZ flushes an exact subnormal result and reports UE|PE.
  CHECK_PS mulps, mxcsr_ftz, f32_min_normal, f32_halves, f32_zeros, 0x30

  # Quiet NaN payloads propagate and signaling NaNs quiet while setting IE.
  CHECK_PS addps, mxcsr_nearest, f32_nan_source, f32_nan_rhs, f32_nan_expected, 1

  # Distinct lanes raise IE, ZE, and PE. The masked packed operation retains
  # all three sticky flags and produces the expected lane values.
  CHECK_PS divps, mxcsr_nearest, f32_mixed_dividend, f32_mixed_divisor, f32_mixed_div_expected, 0x25

  # IM is clear; lane 0 raises IE, lane 1 raises ZE, lane 3 raises PE. The
  # instruction faults before committing any destination lane. FEX's runner
  # checks the fault record and verifies that XMM0 remains the input vector.
#if PACKED_ARITHMETIC_UNMASKED_FAULT
  ldmxcsr mxcsr_invalid_unmasked(%rip)
  movdqu f32_fault_dividend(%rip), %xmm0
  movdqu f32_fault_divisor(%rip), %xmm1
.global packed_arithmetic_fault_site
packed_arithmetic_fault_site:
  divps %xmm1, %xmm0
  jmp .Lfail
#else
  xor %edi, %edi
  mov $60, %eax
  syscall
#endif

.Lsuccess:
  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  movl test_number(%rip), %edi
  mov $60, %eax
  syscall
.size _start, .-_start

.data
.balign 16
f32_ones:
  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000
f32_next_ones:
  .long 0x3f800001, 0x3f800001, 0x3f800001, 0x3f800001
f32_prev_ones:
  .long 0x3f7fffff, 0x3f7fffff, 0x3f7fffff, 0x3f7fffff
f32_half_ulp:
  .long 0x33800000, 0x33800000, 0x33800000, 0x33800000
f32_quarter_ulp:
  .long 0x33000000, 0x33000000, 0x33000000, 0x33000000
f32_onepointone:
  .long 0x3f8ccccd, 0x3f8ccccd, 0x3f8ccccd, 0x3f8ccccd
f32_mul_nearest:
  .long 0x3f9ae148, 0x3f9ae148, 0x3f9ae148, 0x3f9ae148
f32_mul_up:
  .long 0x3f9ae149, 0x3f9ae149, 0x3f9ae149, 0x3f9ae149
f32_threes:
  .long 0x40400000, 0x40400000, 0x40400000, 0x40400000
f32_div_nearest:
  .long 0x3eaaaaab, 0x3eaaaaab, 0x3eaaaaab, 0x3eaaaaab
f32_div_down:
  .long 0x3eaaaaaa, 0x3eaaaaaa, 0x3eaaaaaa, 0x3eaaaaaa
f32_twos:
  .long 0x40000000, 0x40000000, 0x40000000, 0x40000000
f32_sqrt_nearest:
  .long 0x3fb504f3, 0x3fb504f3, 0x3fb504f3, 0x3fb504f3
f32_sqrt_up:
  .long 0x3fb504f4, 0x3fb504f4, 0x3fb504f4, 0x3fb504f4
f32_daz_input:
  .long 0x00000001, 0x3f800000, 0x00000000, 0x00000000
f32_daz_rhs:
  .long 0x3f800000, 0x33800000, 0x00000000, 0x00000000
f32_daz_expected:
  .long 0x3f800000, 0x3f800000, 0x00000000, 0x00000000
f32_nan_source:
  .long 0x7fc12345, 0x7f823456, 0x40000000, 0x40400000
f32_nan_rhs:
  .long 0x3f800000, 0x3f800000, 0x40400000, 0x40800000
f32_nan_expected:
  .long 0x7fc12345, 0x7fc23456, 0x40a00000, 0x40e00000
f32_min_normal:
  .long 0x00800000, 0x00000000, 0x00000000, 0x00000000
f32_halves:
  .long 0x3f000000, 0x3f800000, 0x3f800000, 0x3f800000
f32_zeros:
  .long 0x00000000, 0x00000000, 0x00000000, 0x00000000
f32_mixed_dividend:
  .long 0x00000000, 0x3f800000, 0x3f800000, 0x3f800000
f32_mixed_divisor:
  .long 0x00000000, 0x00000000, 0x40400000, 0x40000000
f32_mixed_div_expected:
  .long 0xffc00000, 0x7f800000, 0x3eaaaaab, 0x3f000000
f32_fault_dividend:
  .long 0x00000000, 0x3f800000, 0x40000000, 0x40400000
f32_fault_divisor:
  .long 0x00000000, 0x00000000, 0x40800000, 0x40a00000

.balign 16
f64_ones:
  .quad 0x3ff0000000000000, 0x3ff0000000000000
f64_next_ones:
  .quad 0x3ff0000000000001, 0x3ff0000000000001
f64_half_ulp:
  .quad 0x3ca0000000000000, 0x3ca0000000000000
f64_threes:
  .quad 0x4008000000000000, 0x4008000000000000
f64_div_down:
  .quad 0x3fd5555555555555, 0x3fd5555555555555
f64_twos:
  .quad 0x4000000000000000, 0x4000000000000000
f64_sqrt_up:
  .quad 0x3ff6a09e667f3bcd, 0x3ff6a09e667f3bcd

.balign 4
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
mxcsr_invalid_unmasked:
  .long 0x00001f00
mxcsr_result:
  .long 0
test_number:
  .long 0

.section .note.GNU-stack,"",@progbits
