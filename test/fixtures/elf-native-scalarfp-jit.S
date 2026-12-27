# SPDX-License-Identifier: MIT
# Real x86-64 ELF trigger fixture for Z3-w330 (scalar FP JIT sticky MXCSR
# IE/DE updates on 0x1f80/0x9fc0, NaN/+-0 operand selection, RFLAGS, and
# upper-lane preservation).
# Baseline x86-64 + SSE2 only (no SSE4.1/AVX/FMA/BMI2). Emits 192 deterministic
# bytes on stdout via write(1, out_buf, 192) before inline self-checks.
.text
.global _start
.type _start,@function

.macro COMI32_CASE out_off, op, mxcsr_label, lhs_label, rhs_label
  ldmxcsr \mxcsr_label(%rip)
  movss \lhs_label(%rip), %xmm0
  movss \rhs_label(%rip), %xmm1
  \op %xmm1, %xmm0
  pushfq
  popq %rcx
  andl $0x8d5, %ecx
  movl %ecx, out_buf+\out_off(%rip)
  stmxcsr out_buf+\out_off+4(%rip)
.endm

.macro COMI64_CASE out_off, op, mxcsr_label, lhs_label, rhs_label
  ldmxcsr \mxcsr_label(%rip)
  movsd \lhs_label(%rip), %xmm0
  movsd \rhs_label(%rip), %xmm1
  \op %xmm1, %xmm0
  pushfq
  popq %rcx
  andl $0x8d5, %ecx
  movl %ecx, out_buf+\out_off(%rip)
  stmxcsr out_buf+\out_off+4(%rip)
.endm

.macro CMP32_CASE out_off, op, mxcsr_label, lhs_label, rhs_label
  ldmxcsr \mxcsr_label(%rip)
  movss \lhs_label(%rip), %xmm0
  movss \rhs_label(%rip), %xmm1
  \op %xmm1, %xmm0
  movss %xmm0, out_buf+\out_off(%rip)
  stmxcsr out_buf+\out_off+4(%rip)
.endm

.macro CMP64_CASE out_off, op, mxcsr_label, lhs_label, rhs_label
  ldmxcsr \mxcsr_label(%rip)
  movsd \lhs_label(%rip), %xmm0
  movsd \rhs_label(%rip), %xmm1
  \op %xmm1, %xmm0
  movsd %xmm0, out_buf+\out_off(%rip)
  stmxcsr out_buf+\out_off+8(%rip)
.endm

.macro MINMAX32_CASE out_off, op, mxcsr_label, lhs_label, rhs_label
  ldmxcsr \mxcsr_label(%rip)
  movss \lhs_label(%rip), %xmm0
  movss \rhs_label(%rip), %xmm1
  \op %xmm1, %xmm0
  movss %xmm0, out_buf+\out_off(%rip)
  stmxcsr out_buf+\out_off+4(%rip)
.endm

_start:
  # --- 1. FloatConditionOps (COMISS/UCOMISS/COMISD/UCOMISD) ---
  # Case 1 (+0): comiss qNaN, 1.0 under 0x1f80 -> ZF|PF|CF=0x45, MXCSR=0x1f81 (IE=1).
  COMI32_CASE 0,  comiss,  mxcsr_clean,   f32_qnan, f32_one
  # Case 2 (+8): ucomiss qNaN, 1.0 under 0x1f80 -> 0x45, 0x1f80 (IE=0).
  COMI32_CASE 8,  ucomiss, mxcsr_clean,   f32_qnan, f32_one
  # Case 3 (+16): ucomiss sNaN, 1.0 under 0x1f80 -> 0x45, 0x1f81 (IE=1).
  COMI32_CASE 16, ucomiss, mxcsr_clean,   f32_snan, f32_one
  # Case 4 (+24): comisd qNaN, 1.0 under 0x9fc0 -> 0x45, 0x9fc1 (IE=1).
  COMI64_CASE 24, comisd,  mxcsr_ftz_daz, f64_qnan, f64_one
  # Case 5 (+32): ucomiss tiny, +0.0 under 0x1f80 -> 0x00, 0x1f82 (DE=1).
  COMI32_CASE 32, ucomiss, mxcsr_clean,   f32_tiny, f32_pos_zero
  # Case 6 (+40): ucomiss tiny, +0.0 under 0x9fc0 -> 0x40 (DAZ eq), 0x9fc0 (DE=0).
  COMI32_CASE 40, ucomiss, mxcsr_ftz_daz, f32_tiny, f32_pos_zero
  # Case 7 (+48): comiss qNaN, tiny under 0x1f80 -> 0x45, 0x1f81 (NaN suppresses DE).
  COMI32_CASE 48, comiss,  mxcsr_clean,   f32_qnan, f32_tiny

  # --- 2. ScalarFloatCompareOps (CMPSS/CMPSD) ---
  # Case 8 (+56): cmpltss qNaN, 1.0 (signaling) under 0x1f80 -> 0, 0x1f81 (IE=1).
  CMP32_CASE 56, cmpltss, mxcsr_clean,   f32_qnan, f32_one
  # Case 9 (+64): cmpeqss sNaN, 1.0 (quiet) under 0x1f80 -> 0, 0x1f81 (IE=1).
  CMP32_CASE 64, cmpeqss, mxcsr_clean,   f32_snan, f32_one
  # Case 10 (+72): cmpeqss qNaN, 1.0 (quiet) under 0x1f80 -> 0, 0x1f80 (IE=0).
  CMP32_CASE 72, cmpeqss, mxcsr_clean,   f32_qnan, f32_one
  # Case 11 (+80): cmpltss qNaN, 1.0 (signaling) under 0x9fc0 -> 0, 0x9fc1 (IE=1).
  CMP32_CASE 80, cmpltss, mxcsr_ftz_daz, f32_qnan, f32_one
  # Case 12 (+88, 12B + 4B pad): cmpeqsd f64_tiny, +0.0 under 0x1f80 -> 0, 0x1f82 (DE=1).
  CMP64_CASE 88, cmpeqsd, mxcsr_clean,   f64_tiny, f64_pos_zero

  # --- 3. ScalarFloatMinMaxOps (MINSS/MAXSS/MAXSD) ---
  # Case 13 (+104): minss qNaN, 1.0 under 0x1f80 -> 1.0 (2nd op), 0x1f81 (IE=1).
  MINMAX32_CASE 104, minss, mxcsr_clean,   f32_qnan,     f32_one
  # Case 14 (+112): maxss 1.0, sNaN under 0x1f80 -> sNaN (2nd op), 0x1f81 (IE=1).
  MINMAX32_CASE 112, maxss, mxcsr_clean,   f32_one,      f32_snan
  # Case 15 (+120): minss +0.0, -0.0 under 0x1f80 -> -0.0 (2nd op), 0x1f80.
  MINMAX32_CASE 120, minss, mxcsr_clean,   f32_pos_zero, f32_neg_zero
  # Case 16 (+128): minss -0.0, +0.0 under 0x1f80 -> +0.0 (2nd op), 0x1f80.
  MINMAX32_CASE 128, minss, mxcsr_clean,   f32_neg_zero, f32_pos_zero
  # Case 17 (+136): minss +0.0, -tiny under 0x1f80 -> -tiny, 0x1f82 (DE=1).
  MINMAX32_CASE 136, minss, mxcsr_clean,   f32_pos_zero, f32_neg_tiny
  # Case 18 (+144): minss +0.0, -tiny under 0x9fc0 -> -0.0 (DAZ), 0x9fc0 (DE=0).
  MINMAX32_CASE 144, minss, mxcsr_ftz_daz, f32_pos_zero, f32_neg_tiny

  # Case 19 (+152, 16B): maxsd f64_qnan, 1.0 under 0x9fc0 -> 1.0 (2nd op), 0x9fc1 (IE=1).
  ldmxcsr mxcsr_ftz_daz(%rip)
  movsd f64_qnan(%rip), %xmm0
  movsd f64_one(%rip), %xmm1
  maxsd %xmm1, %xmm0
  movsd %xmm0, out_buf+152(%rip)
  stmxcsr out_buf+160(%rip)

  # Case 20 (+168, 16B): scalar minss upper-lane preservation with qNaN, 1.0.
  ldmxcsr mxcsr_clean(%rip)
  movdqu xmm_seed_qnan(%rip), %xmm0
  movss f32_one(%rip), %xmm1
  minss %xmm1, %xmm0
  movdqu %xmm0, out_buf+168(%rip)
  stmxcsr out_buf+184(%rip)

  # Emit all 192 deterministic bytes (tail 188..191 stays 0) before inline checks.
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
  .long 0x00000045, 0x00001f81  # Case 1: comiss qNaN, 1.0 (0x1f80)
  .long 0x00000045, 0x00001f80  # Case 2: ucomiss qNaN, 1.0 (0x1f80)
  .long 0x00000045, 0x00001f81  # Case 3: ucomiss sNaN, 1.0 (0x1f80)
  .long 0x00000045, 0x00009fc1  # Case 4: comisd qNaN, 1.0 (0x9fc0)
  .long 0x00000000, 0x00001f82  # Case 5: ucomiss tiny, +0.0 (0x1f80)
  .long 0x00000040, 0x00009fc0  # Case 6: ucomiss tiny, +0.0 (0x9fc0)
  .long 0x00000045, 0x00001f81  # Case 7: comiss qNaN, tiny (0x1f80)
  .long 0x00000000, 0x00001f81  # Case 8: cmpltss qNaN, 1.0 (0x1f80)
  .long 0x00000000, 0x00001f81  # Case 9: cmpeqss sNaN, 1.0 (0x1f80)
  .long 0x00000000, 0x00001f80  # Case 10: cmpeqss qNaN, 1.0 (0x1f80)
  .long 0x00000000, 0x00009fc1  # Case 11: cmpltss qNaN, 1.0 (0x9fc0)
  .quad 0x0000000000000000      # Case 12: cmpeqsd f64_tiny, +0.0 (0x1f80)
  .long 0x00001f82, 0x00000000
  .long 0x3f800000, 0x00001f81  # Case 13: minss qNaN, 1.0 (0x1f80)
  .long 0x7f812345, 0x00001f81  # Case 14: maxss 1.0, sNaN (0x1f80)
  .long 0x80000000, 0x00001f80  # Case 15: minss +0.0, -0.0 (0x1f80)
  .long 0x00000000, 0x00001f80  # Case 16: minss -0.0, +0.0 (0x1f80)
  .long 0x80000001, 0x00001f82  # Case 17: minss +0.0, -tiny (0x1f80)
  .long 0x80000000, 0x00009fc0  # Case 18: minss +0.0, -tiny (0x9fc0)
  .quad 0x3ff0000000000000      # Case 19: maxsd f64_qnan, 1.0 (0x9fc0)
  .long 0x00009fc1, 0x00000000
  .long 0x3f800000, 0x11223344, 0x55667788, 0x99aabbcc  # Case 20: upper lanes
  .long 0x00001f81, 0x00000000

.data
.balign 16
xmm_seed_qnan: .long 0x7fc12345, 0x11223344, 0x55667788, 0x99aabbcc
mxcsr_clean:   .long 0x00001f80
mxcsr_ftz_daz: .long 0x00009fc0
f32_pos_zero:  .long 0x00000000
f32_neg_zero:  .long 0x80000000
f32_one:       .long 0x3f800000
f32_tiny:      .long 0x00000001
f32_neg_tiny:  .long 0x80000001
f32_qnan:      .long 0x7fc12345
f32_snan:      .long 0x7f812345
.balign 16
f64_pos_zero:  .quad 0x0000000000000000
f64_one:       .quad 0x3ff0000000000000
f64_tiny:      .quad 0x0000000000000001
f64_qnan:      .quad 0x7ff8123456789abc
.balign 16
out_buf:       .zero 192

.section .note.GNU-stack,"",@progbits
