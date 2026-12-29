# SPDX-License-Identifier: MIT
# Regression fixture for SSE HADDPS/HADDPD sticky MXCSR exception flags under
# 0x1F80 (default) and 0x9FC0 (FTZ+DAZ+RNE). Uses no AVX/FMA/SSE4.1.
# Exit code 0 = all cases pass; 1..8 = failing case number.
.section .rodata
.balign 16
mxcsr_1f80:
  .long 0x1f80
mxcsr_9fc0:
  .long 0x9fc0

.balign 16
f32_inexact_a:
  .long 0x3f800000, 0x33800000, 0x3f800000, 0x3f800000 # 1.0, 2^-24, 1.0, 1.0
.balign 16
f32_zero:
  .long 0x00000000, 0x00000000, 0x00000000, 0x00000000
.balign 16
f32_snan_a:
  .long 0x7f812345, 0x3f800000, 0x40000000, 0x40400000 # sNaN, 1.0, 2.0, 3.0
.balign 16
f32_ovf_a:
  .long 0x7f000000, 0x7f000000, 0x3f800000, 0x3f800000 # 2^127, 2^127, 1.0, 1.0
.balign 16
f32_sub_a:
  .long 0x00000001, 0x00000000, 0x3f800000, 0x3f800000 # min subnorm, +0.0, 1.0, 1.0

.balign 16
f64_inexact_a:
  .quad 0x3ff0000000000000, 0x3ca0000000000000 # 1.0, 2^-53
.balign 16
f64_zero:
  .quad 0x0000000000000000, 0x0000000000000000
.balign 16
f64_snan_a:
  .quad 0x7ff0000000000001, 0x3ff0000000000000 # sNaN, 1.0

.section .data
.balign 16
observed_mxcsr:
  .long 0
.balign 16
observed_vec:
  .zero 16

.section .text
.global _start
.type _start,@function

.macro CHECK_FLAGS expected, err
  stmxcsr observed_mxcsr(%rip)
  movl observed_mxcsr(%rip), %ecx
  andl $0x3f, %ecx
  cmpl $\expected, %ecx
  jne .Lfail_\err
.endm

_start:
  # Case 1: haddps (0x1F80) 1.0 + 2^-24 -> 1.0f, PE (0x20)
  ldmxcsr mxcsr_1f80(%rip)
  movaps f32_inexact_a(%rip), %xmm0
  movaps f32_zero(%rip), %xmm1
  haddps %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  cmpl $0x3f800000, observed_vec(%rip)
  jne .Lfail_1
  CHECK_FLAGS 0x20, 1

  # Case 2: haddps (0x9FC0) 1.0 + 2^-24 -> 1.0f, PE (0x20)
  ldmxcsr mxcsr_9fc0(%rip)
  movaps f32_inexact_a(%rip), %xmm0
  movaps f32_zero(%rip), %xmm1
  haddps %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  cmpl $0x3f800000, observed_vec(%rip)
  jne .Lfail_2
  CHECK_FLAGS 0x20, 2

  # Case 3: haddps (0x1F80) sNaN + 1.0 -> qNaN, IE (0x01)
  ldmxcsr mxcsr_1f80(%rip)
  movaps f32_snan_a(%rip), %xmm0
  movaps f32_zero(%rip), %xmm1
  haddps %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  movl observed_vec(%rip), %eax
  andl $0x7fc00000, %eax
  cmpl $0x7fc00000, %eax
  jne .Lfail_3
  CHECK_FLAGS 0x01, 3

  # Case 4: haddps (0x9FC0) sNaN + 1.0 -> qNaN, IE (0x01)
  ldmxcsr mxcsr_9fc0(%rip)
  movaps f32_snan_a(%rip), %xmm0
  movaps f32_zero(%rip), %xmm1
  haddps %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  movl observed_vec(%rip), %eax
  andl $0x7fc00000, %eax
  cmpl $0x7fc00000, %eax
  jne .Lfail_4
  CHECK_FLAGS 0x01, 4

  # Case 5: haddps (0x9FC0) 2^127 + 2^127 -> +Inf, OE|PE (0x28)
  ldmxcsr mxcsr_9fc0(%rip)
  movaps f32_ovf_a(%rip), %xmm0
  movaps f32_zero(%rip), %xmm1
  haddps %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  cmpl $0x7f800000, observed_vec(%rip)
  jne .Lfail_5
  CHECK_FLAGS 0x28, 5

  # Case 6: haddps (0x1F80) min_subnorm + 0.0 -> min_subnorm, DE (0x02)
  ldmxcsr mxcsr_1f80(%rip)
  movaps f32_sub_a(%rip), %xmm0
  movaps f32_zero(%rip), %xmm1
  haddps %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  cmpl $0x00000001, observed_vec(%rip)
  jne .Lfail_6
  CHECK_FLAGS 0x02, 6

  # Case 7: haddpd (0x1F80) 1.0 + 2^-53 -> 1.0, PE (0x20)
  ldmxcsr mxcsr_1f80(%rip)
  movapd f64_inexact_a(%rip), %xmm0
  movapd f64_zero(%rip), %xmm1
  haddpd %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  movabs $0x3ff0000000000000, %rax
  cmpq %rax, observed_vec(%rip)
  jne .Lfail_7
  CHECK_FLAGS 0x20, 7

  # Case 8: haddpd (0x9FC0) sNaN + 1.0 -> qNaN, IE (0x01)
  ldmxcsr mxcsr_9fc0(%rip)
  movapd f64_snan_a(%rip), %xmm0
  movapd f64_zero(%rip), %xmm1
  haddpd %xmm1, %xmm0
  movdqa %xmm0, observed_vec(%rip)
  movabs $0x7ff8000000000000, %rax
  movq observed_vec(%rip), %rdx
  andq %rax, %rdx
  cmpq %rax, %rdx
  jne .Lfail_8
  CHECK_FLAGS 0x01, 8

  xorl %edi, %edi
  jmp .Lexit

.irp n, 1,2,3,4,5,6,7,8
.Lfail_\n:
  movl $\n, %edi
  jmp .Lexit
.endr

.Lexit:
  movl $60, %eax
  syscall
.section .note.GNU-stack,"",@progbits
