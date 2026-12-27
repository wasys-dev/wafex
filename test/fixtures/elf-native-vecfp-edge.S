# SPDX-License-Identifier: MIT
# Real x86-64 ELF trigger fixture for Z3-w332 (packed vector FP soundness):
#   - VectorFloatOps.cpp: mulps tiny-before-rounding FTZ + UE|PE under 0x9f80,
#     0x9fc0 (catches unpatched origin/main returning FLT_MIN instead of 0.0!),
#     and 0x1f80.
#   - VectorFloatMinMaxOps.cpp: minps/maxps/minpd NaN/+-0 2nd-operand selection
#     and per-lane sticky IE|DE (0x1f80) / IE (0x9fc0, DAZ suppresses DE).
#   - VectorFloatCompareOps.cpp: cmpltps/cmpeqps/cmpltpd signaling vs quiet NaN
#     sticky IE|DE (0x1f80) / IE (0x9fc0).
# Baseline x86-64 + SSE2 only (no SSE4.1/AVX/FMA/BMI2). Emits 400 deterministic
# bytes on stdout via write(1, out_buf, 400) before inline self-checks.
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

  # Case 10 (+180, 20B): mulps FLT_MIN*FLT_MIN -> +0.0f under 0x9fc0, UE|PE (0x9ff0).
  VEC_BIN_CASE 180, mulps,   mxcsr_ftz_daz, ps_flt_min,    ps_flt_min
  # Case 11 (+200, 20B): mulps FLT_MIN*FLT_MIN -> +0.0f under 0x1f80, UE|PE (0x1fb0).
  VEC_BIN_CASE 200, mulps,   mxcsr_clean,   ps_flt_min,    ps_flt_min
  # Case 12 (+220, 20B): mulpd DBL_MIN*DBL_MIN -> +0.0 under 0x9fc0, UE|PE (0x9ff0).
  VEC_BIN_CASE 220, mulpd,   mxcsr_ftz_daz, pd_dbl_min,    pd_dbl_min
  # Case 13 (+240, 20B): mulpd DBL_MIN*DBL_MIN -> +0.0 under 0x1f80, UE|PE (0x1fb0).
  VEC_BIN_CASE 240, mulpd,   mxcsr_clean,   pd_dbl_min,    pd_dbl_min
  # Case 14 (+260, 20B): mulps FLT_MAX*2.0f -> +Inf under 0x1f80, OE|PE (0x1fa8).
  VEC_BIN_CASE 260, mulps,   mxcsr_clean,   ps_flt_max,    ps_two
  # Case 15 (+280, 20B): mulps FLT_MAX*2.0f -> +Inf under 0x9fc0, OE|PE (0x9fe8).
  VEC_BIN_CASE 280, mulps,   mxcsr_ftz_daz, ps_flt_max,    ps_two
  # Case 16 (+300, 20B): addps 1.0f+2^-24f -> 1.0f under 0x1f80, PE (0x1fa0).
  VEC_BIN_CASE 300, addps,   mxcsr_clean,   ps_one,        ps_half_ulp
  # Case 17 (+320, 20B): addps 1.0f+2^-24f -> 1.0f under 0x9fc0, PE (0x9fe0).
  VEC_BIN_CASE 320, addps,   mxcsr_ftz_daz, ps_one,        ps_half_ulp
  # Case 18 (+340, 20B): divps [1/3, 1/0, 0/0, 2/1] under 0x1f80, IE|ZE|PE (0x1fa5).
  VEC_BIN_CASE 340, divps,   mxcsr_clean,   ps_div_lhs,    ps_div_rhs
  # Case 19 (+360, 20B): divps [1/3, 1/0, 0/0, 2/1] under 0x9fc0, IE|ZE|PE (0x9fe5).
  VEC_BIN_CASE 360, divps,   mxcsr_ftz_daz, ps_div_lhs,    ps_div_rhs
  # Case 20 (+380, 20B): subps [Inf-Inf, 1-1, 0-0, 4-2] under 0x1f80, IE (0x1f81).
  VEC_BIN_CASE 380, subps,   mxcsr_clean,   ps_sub_lhs,    ps_sub_rhs

  # Emit all 400 deterministic bytes before inline checks.
  movl $1, %eax
  movl $1, %edi
  leaq out_buf(%rip), %rsi
  movl $400, %edx
  syscall
  cmpq $400, %rax
  jne .Lfail

  leaq out_buf(%rip), %rsi
  leaq expected_buf(%rip), %rdi
  movl $50, %ecx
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
  # Case 10 (+180): mulps FLT_MIN*FLT_MIN 0x9fc0
  .long 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00009ff0
  # Case 11 (+200): mulps FLT_MIN*FLT_MIN 0x1f80
  .long 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00001fb0
  # Case 12 (+220): mulpd DBL_MIN*DBL_MIN 0x9fc0
  .quad 0x0000000000000000, 0x0000000000000000
  .long 0x00009ff0
  # Case 13 (+240): mulpd DBL_MIN*DBL_MIN 0x1f80
  .quad 0x0000000000000000, 0x0000000000000000
  .long 0x00001fb0
  # Case 14 (+260): mulps FLT_MAX*2.0f 0x1f80
  .long 0x7f800000, 0x7f800000, 0x7f800000, 0x7f800000, 0x00001fa8
  # Case 15 (+280): mulps FLT_MAX*2.0f 0x9fc0
  .long 0x7f800000, 0x7f800000, 0x7f800000, 0x7f800000, 0x00009fe8
  # Case 16 (+300): addps 1.0f+2^-24f 0x1f80
  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000, 0x00001fa0
  # Case 17 (+320): addps 1.0f+2^-24f 0x9fc0
  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000, 0x00009fe0
  # Case 18 (+340): divps [1/3, 1/0, 0/0, 2/1] 0x1f80
  .long 0x3eaaaaab, 0x7f800000, 0xffc00000, 0x40000000, 0x00001fa5
  # Case 19 (+360): divps [1/3, 1/0, 0/0, 2/1] 0x9fc0
  .long 0x3eaaaaab, 0x7f800000, 0xffc00000, 0x40000000, 0x00009fe5
  # Case 20 (+380): subps [Inf-Inf, 1-1, 0-0, 4-2] 0x1f80
  .long 0xffc00000, 0x00000000, 0x00000000, 0x40000000, 0x00001f81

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
ps_flt_min:    .long 0x00800000, 0x00800000, 0x00800000, 0x00800000
pd_dbl_min:    .quad 0x0010000000000000, 0x0010000000000000
ps_flt_max:    .long 0x7f7fffff, 0x7f7fffff, 0x7f7fffff, 0x7f7fffff
ps_two:        .long 0x40000000, 0x40000000, 0x40000000, 0x40000000
ps_one:        .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000
ps_half_ulp:   .long 0x33800000, 0x33800000, 0x33800000, 0x33800000
ps_div_lhs:    .long 0x3f800000, 0x3f800000, 0x00000000, 0x40000000
ps_div_rhs:    .long 0x40400000, 0x00000000, 0x00000000, 0x3f800000
ps_sub_lhs:    .long 0x7f800000, 0x3f800000, 0x00000000, 0x40800000
ps_sub_rhs:    .long 0x7f800000, 0x3f800000, 0x00000000, 0x40000000
.balign 16
out_buf:       .zero 400

.section .note.GNU-stack,"",@progbits
