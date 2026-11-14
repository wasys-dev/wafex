# SPDX-License-Identifier: MIT
.global _start
.text

.macro CHECK_PS op, source1, source2, expected, result
  movaps \source1(%rip), %xmm0
  movaps \source2(%rip), %xmm1
  \op %xmm1, %xmm0
  movdqu %xmm0, \result(%rip)
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail
.endm

.macro CHECK_PD op, source1, source2, expected, result
  movapd \source1(%rip), %xmm0
  movapd \source2(%rip), %xmm1
  \op %xmm1, %xmm0
  movdqu %xmm0, \result(%rip)
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail
.endm

_start:
  CHECK_PS minps, f32_source1, f32_source2, f32_min_expected, f32_min_result
  CHECK_PS maxps, f32_source1, f32_source2, f32_max_expected, f32_max_result
  CHECK_PD minpd, f64_min_source1, f64_min_source2, f64_min_expected, f64_min_result
  CHECK_PD minpd, f64_nan_source1, f64_nan_source2, f64_nan_expected, f64_min_nan_result
  CHECK_PD maxpd, f64_max_source1, f64_max_source2, f64_max_expected, f64_max_result
  CHECK_PD maxpd, f64_nan_source1, f64_nan_source2, f64_nan_expected, f64_max_nan_result

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
f32_source1:
  .long 0x40000000, 0x40800000, 0x7fc11111, 0x3f800000
f32_source2:
  .long 0x40400000, 0x3f800000, 0x40a00000, 0x7fc22222
f32_min_expected:
  .long 0x40000000, 0x3f800000, 0x40a00000, 0x7fc22222
f32_max_expected:
  .long 0x40400000, 0x40800000, 0x40a00000, 0x7fc22222
f32_min_result:
  .zero 16
f32_max_result:
  .zero 16

# Equal-zero lanes verify that the second operand's sign bit wins.
f64_min_source1:
  .quad 0x4000000000000000, 0x0000000000000000
f64_min_source2:
  .quad 0x4008000000000000, 0x8000000000000000
f64_min_expected:
  .quad 0x4000000000000000, 0x8000000000000000
f64_min_result:
  .zero 16

f64_max_source1:
  .quad 0x4008000000000000, 0x8000000000000000
f64_max_source2:
  .quad 0x4000000000000000, 0x0000000000000000
f64_max_expected:
  .quad 0x4008000000000000, 0x0000000000000000
f64_max_result:
  .zero 16

f64_nan_source1:
  .quad 0x7ff8000000001111, 0x3ff0000000000000
f64_nan_source2:
  .quad 0x4008000000000000, 0x7ff8000000002222
f64_nan_expected:
  .quad 0x4008000000000000, 0x7ff8000000002222
f64_min_nan_result:
  .zero 16
f64_max_nan_result:
  .zero 16

.section .note.GNU-stack,"",@progbits
