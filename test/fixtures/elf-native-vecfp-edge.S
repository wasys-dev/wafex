# SPDX-License-Identifier: MIT
# Real x86-64 ELF trigger fixture for Z3-w332 (packed vector FP soundness):
#   - VectorFloatOps.cpp: mulps tiny-before-rounding FTZ + UE|PE under 0x9f80,
#     0x9fc0 (catches unpatched origin/main returning FLT_MIN instead of 0.0!),
#     and 0x1f80.
#   - VectorFloatMinMaxOps.cpp: minps/maxps/minpd NaN/+-0 2nd-operand selection
#     and per-lane sticky IE|DE (0x1f80) / IE (0x9fc0, DAZ suppresses DE).
#   - VectorFloatCompareOps.cpp: cmpltps/cmpeqps/cmpltpd signaling vs quiet NaN
#     sticky IE|DE (0x1f80) / IE (0x9fc0).
# Baseline x86-64 + SSE2 only (no SSE4.1/AVX/FMA/BMI2). Emits 192 deterministic
# bytes on stdout via write(1, out_buf, 192) before inline self-checks.
.text
.global _start
.type _start,@function

.macro VEC_BIN_CASE out_off, op, mxcsr_label, lhs_label, rhs_label
  ldmxcsr \mxcsr_label(%rip)
  movdqu \lhs_label(%rip), %xmm0
  movdqu \rhs_label(%rip), %xmm1
  \op %xmm1, %xmm0
  movdqu %xmm0, out_buf+\out_off(%rip)
  stmxcsr out_buf+\out_off+16(%rip)
.endm

_start:
  # Case 1 (+0, 20B): mulps tiny-before-rounding under FTZ=1 (0x9f80) -> [+0,-0,+FLT_MIN,+0], 0x9fb0.
  VEC_BIN_CASE 0,   mulps,   mxcsr_ftz,     ps_mul_lhs,    ps_mul_rhs
  # Case 2 (+20, 20B): mulps tiny-before-rounding under FTZ|DAZ (0x9fc0) -> [+0,-0,+FLT_MIN,+0], 0x9ff0.
  VEC_BIN_CASE 20,  mulps,   mxcsr_ftz_daz, ps_mul_lhs,    ps_mul_rhs
  # Case 3 (+40, 20B): mulps tiny-before-rounding under FTZ=0 (0x1f80) -> [+FLT_MIN,-FLT_MIN,+FLT_MIN,0x00400000], 0x1fb0.
  VEC_BIN_CASE 40,  mulps,   mxcsr_clean,   ps_mul_lhs,    ps_mul_rhs

  # Case 4 (+60, 20B): minps under 0x1f80 -> [1.0, -0.0, +0.0, -tiny], 0x1f83 (IE|DE).
  VEC_BIN_CASE 60,  minps,   mxcsr_clean,   ps_min_lhs,    ps_min_rhs
  # Case 5 (+80, 20B): maxps under 0x9fc0 -> [sNaN, 2.0, -0.0, +0.0], 0x9fc1 (IE=1, DE=0).
  VEC_BIN_CASE 80,  maxps,   mxcsr_ftz_daz, ps_max_lhs,    ps_max_rhs
  # Case 6 (+100, 20B): minpd under 0x1f80 -> [1.0, -f64_tiny], 0x1f83 (IE|DE).
  VEC_BIN_CASE 100, minpd,   mxcsr_clean,   pd_lhs,        pd_rhs

  # Case 7 (+120, 20B): cmpltps (signaling) under 0x1f80 -> [0, -1, 0, 0], 0x1f83 (IE|DE).
  VEC_BIN_CASE 120, cmpltps, mxcsr_clean,   ps_cmplt_lhs,  ps_cmplt_rhs
  # Case 8 (+140, 20B): cmpeqps (quiet) under 0x1f80 -> [0, 0, -1, 0], 0x1f83 (IE|DE).
  VEC_BIN_CASE 140, cmpeqps, mxcsr_clean,   ps_cmpeq_lhs,  ps_cmpeq_rhs
  # Case 9 (+160, 20B): cmpltpd (signaling) under 0x9fc0 -> [0, 0], 0x9fc1 (IE=1, DE=0).
  VEC_BIN_CASE 160, cmpltpd, mxcsr_ftz_daz, pd_lhs,        pd_rhs

  # Emit all 192 deterministic bytes (tail 180..191 stays 0) before inline checks.
  movl $1, %eax
  movl $1, %edi
  leaq out_buf(%rip), %rsi
  movl $192, %edx
  syscall
  cmpq $192, %rax
  jne .Lfail

  leaq out_buf(%rip), %rsi
  leaq expected_buf(%rip), %rdi
  movl $24, %ecx
.Lcheck_loop:
  movq (%rsi), %rax
  cmpq (%rdi), %rax
  jne .Lfail
  addq $8, %rsi
  addq $8, %rdi
  decl %ecx
  jnz .Lcheck_loop

  xorl %edi, %edi
  jmp .Lexit
.Lfail:
  movl $1, %edi
.Lexit:
  movl $60, %eax
  syscall
.size _start, .-_start

.section .rodata
.balign 16
expected_buf:
  # Case 1 (+0): mulps 0x9f80
  .long 0x00000000, 0x80000000, 0x00800000, 0x00000000, 0x00009fb0
  # Case 2 (+20): mulps 0x9fc0
  .long 0x00000000, 0x80000000, 0x00800000, 0x00000000, 0x00009ff0
  # Case 3 (+40): mulps 0x1f80
  .long 0x00800000, 0x80800000, 0x00800000, 0x00400000, 0x00001fb0
  # Case 4 (+60): minps 0x1f80
  .long 0x3f800000, 0x80000000, 0x00000000, 0x80000001, 0x00001f83
  # Case 5 (+80): maxps 0x9fc0
  .long 0x7f812345, 0x40000000, 0x80000000, 0x00000000, 0x00009fc1
  # Case 6 (+100): minpd 0x1f80
  .quad 0x3ff0000000000000, 0x8000000000000001
  .long 0x00001f83
  # Case 7 (+120): cmpltps 0x1f80
  .long 0x00000000, 0xffffffff, 0x00000000, 0x00000000, 0x00001f83
  # Case 8 (+140): cmpeqps 0x1f80
  .long 0x00000000, 0x00000000, 0xffffffff, 0x00000000, 0x00001f83
  # Case 9 (+160): cmpltpd 0x9fc0
  .quad 0x0000000000000000, 0x0000000000000000
  .long 0x00009fc1
  # Tail (+180..191): deterministic zeros
  .long 0, 0, 0

.data
.balign 16
mxcsr_clean:   .long 0x00001f80
mxcsr_ftz:     .long 0x00009f80
mxcsr_ftz_daz: .long 0x00009fc0
.balign 16
ps_mul_lhs:    .long 0x00800000, 0x80800000, 0x00800000, 0x00800000
ps_mul_rhs:    .long 0x3f7fffff, 0x3f7fffff, 0x3f800000, 0x3f000000
ps_min_lhs:    .long 0x7fc12345, 0x00000000, 0x80000000, 0x00000000
ps_min_rhs:    .long 0x3f800000, 0x80000000, 0x00000000, 0x80000001
ps_max_lhs:    .long 0x3f800000, 0x7fc12345, 0x00000000, 0x80000001
ps_max_rhs:    .long 0x7f812345, 0x40000000, 0x80000000, 0x00000000
pd_lhs:        .quad 0x7ff8123456789abc, 0x0000000000000000
pd_rhs:        .quad 0x3ff0000000000000, 0x8000000000000001
ps_cmplt_lhs:  .long 0x7fc12345, 0x3f800000, 0x40000000, 0x00000000
ps_cmplt_rhs:  .long 0x3f800000, 0x40000000, 0x3f800000, 0x80000001
ps_cmpeq_lhs:  .long 0x7f812345, 0x7fc12345, 0x3f800000, 0x00000000
ps_cmpeq_rhs:  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x80000001
.balign 16
out_buf:       .zero 192

.section .note.GNU-stack,"",@progbits
