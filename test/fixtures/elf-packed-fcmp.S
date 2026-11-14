# SPDX-License-Identifier: MIT
.global _start
.text

.macro CHECK_PS imm, expected
  movaps f32_a(%rip), %xmm0
  movaps f32_b(%rip), %xmm1
  cmpps $\imm, %xmm1, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail
.endm

.macro CHECK_PS_SWAP imm, expected
  movaps f32_b(%rip), %xmm0
  movaps f32_a(%rip), %xmm1
  cmpps $\imm, %xmm1, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail
.endm

.macro CHECK_PD imm, expected
  movapd f64_a(%rip), %xmm0
  movapd f64_b(%rip), %xmm1
  cmppd $\imm, %xmm1, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail
.endm

.macro CHECK_PD_SWAP imm, expected
  movapd f64_b(%rip), %xmm0
  movapd f64_a(%rip), %xmm1
  cmppd $\imm, %xmm1, %xmm0
  movdqu \expected(%rip), %xmm2
  pcmpeqb %xmm0, %xmm2
  pmovmskb %xmm2, %eax
  cmp $0xffff, %eax
  jne fail
.endm

_start:
  CHECK_PS 0, expected_f32_eq
  CHECK_PS 4, expected_f32_neq
  CHECK_PS 1, expected_f32_lt
  CHECK_PS_SWAP 1, expected_f32_gt
  CHECK_PS 2, expected_f32_le
  CHECK_PS 7, expected_f32_ord
  CHECK_PS 3, expected_f32_uno

  CHECK_PD 0, expected_f64_eq
  CHECK_PD 4, expected_f64_neq
  CHECK_PD 1, expected_f64_lt
  CHECK_PD_SWAP 1, expected_f64_gt
  CHECK_PD 2, expected_f64_le
  CHECK_PD 7, expected_f64_ord
  CHECK_PD 3, expected_f64_uno

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
f32_a:
  .long 0x3f800000, 0x40000000, 0x7fc00000, 0xc0800000
f32_b:
  .long 0x3f800000, 0x40400000, 0x00000000, 0xc0a00000
expected_f32_eq:
  .long -1, 0, 0, 0
expected_f32_neq:
  .long 0, -1, -1, -1
expected_f32_lt:
  .long 0, -1, 0, 0
expected_f32_gt:
  .long 0, 0, 0, -1
expected_f32_le:
  .long -1, -1, 0, 0
expected_f32_ord:
  .long -1, -1, 0, -1
expected_f32_uno:
  .long 0, 0, -1, 0

f64_a:
  .quad 0x4000000000000000, 0x7ff8000000000000
f64_b:
  .quad 0x4008000000000000, 0x3ff0000000000000
expected_f64_eq:
  .quad 0, 0
expected_f64_neq:
  .quad -1, -1
expected_f64_lt:
  .quad -1, 0
expected_f64_gt:
  .quad 0, 0
expected_f64_le:
  .quad -1, 0
expected_f64_ord:
  .quad -1, 0
expected_f64_uno:
  .quad 0, -1
.section .note.GNU-stack,"",@progbits
