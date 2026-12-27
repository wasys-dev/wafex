# SPDX-License-Identifier: MIT
# Real x86-64 ELF trigger fixture for wafex#8 (scalar FP edge soundness):
#   - SSEFloat32.cpp: tiny-before-rounding mulss with MXCSR FTZ=1 (0x9f80 /
#     0x9fc0) and FTZ=0 (0x1f80), masked traps only so native Linux never
#     raises SIGFPE. FLT_MIN * (1 - 2^-24) = 2^-126 - 2^-150 rounds up to
#     FLT_MIN under RNE yet flushes to signed zero with UE|PE (0x30) when
#     FTZ=1. Dumps both result u32 and full stmxcsr u32.
#   - SoftFloatUnary.cpp (EvalX87TrigValue): baseline x87 fsin/fcos/fptan on
#     +0.0, -0.0, and 2^63 (out-of-range unmodified input). Note: x87 PE/UE/DE/
#     C2 status bits are not compared against WasmIRProbe here because
#     SoftFloatQuery.h only propagates X87FLAG_IE_LOC.
# Baseline x86-64 + SSE2 + x87 only (no AVX/FMA/BMI2). Emits 128 deterministic
# bytes on stdout via write(1, out_buf, 128) for byte-for-byte cmp.
.text
.global _start
.type _start,@function

.macro MULSS_CASE out_off, mxcsr_label, lhs_label, rhs_label
  ldmxcsr \mxcsr_label(%rip)
  movss \lhs_label(%rip), %xmm0
  movss \rhs_label(%rip), %xmm1
  mulss %xmm1, %xmm0
  movss %xmm0, out_buf+\out_off(%rip)
  stmxcsr out_buf+\out_off+4(%rip)
.endm

_start:
  # --- 1. SSEFloat32: tiny-before-rounding FTZ + sign + controls ---
  # Case 1 (+0): FLT_MIN * (1 - 2^-24) with FTZ=1 (0x9f80) -> +0.0f, 0x9fb0.
  # Unpatched origin/main SSEFloat32.cpp returned 0x00800000 (FLT_MIN)!
  MULSS_CASE 0,  mxcsr_ftz,     f32_pos_flt_min, f32_one_minus_ulp
  # Case 2 (+8): -FLT_MIN * (1 - 2^-24) with FTZ=1 (0x9f80) -> -0.0f, 0x9fb0.
  MULSS_CASE 8,  mxcsr_ftz,     f32_neg_flt_min, f32_one_minus_ulp
  # Case 3 (+16): FLT_MIN * (1 - 2^-24) with FTZ=1|DAZ=1 (0x9fc0) -> +0.0f, 0x9ff0.
  MULSS_CASE 16, mxcsr_ftz_daz, f32_pos_flt_min, f32_one_minus_ulp
  # Case 4 (+24): FLT_MIN * (1 - 2^-24) with FTZ=0 (0x1f80) -> +FLT_MIN, 0x1fb0.
  MULSS_CASE 24, mxcsr_clean,   f32_pos_flt_min, f32_one_minus_ulp
  # Case 5 (+32): exact normal control FLT_MIN * 1.0f with FTZ=1 -> +FLT_MIN, 0x9f80.
  MULSS_CASE 32, mxcsr_ftz,     f32_pos_flt_min, f32_one
  # Case 6 (+40): exact subnormal control FLT_MIN * 0.5f with FTZ=1 -> +0.0f, 0x9fb0.
  MULSS_CASE 40, mxcsr_ftz,     f32_pos_flt_min, f32_half

  # Case 7 (+48, 16 bytes): upper-lane preservation on scalar mulss with FTZ=1.
  ldmxcsr mxcsr_ftz(%rip)
  movdqu xmm_lane_seed(%rip), %xmm0
  movss f32_one_minus_ulp(%rip), %xmm1
  mulss %xmm1, %xmm0
  movdqu %xmm0, out_buf+48(%rip)

  # --- 2. SoftFloatUnary (EvalX87TrigValue): baseline x87 fsin/fcos/fptan ---
  fninit
  fldcw x87_fcw_masked(%rip)

  # Case 8 (+64, 10 B): fsin(+0.0) -> +0.0.
  fldz
  fsin
  fstpt out_buf+64(%rip)

  # Case 9 (+74, 10 B): fsin(-0.0) -> -0.0.
  fldt x87_neg_zero(%rip)
  fsin
  fstpt out_buf+74(%rip)

  # Case 10 (+84, 10 B): fcos(+0.0) -> +1.0.
  fldz
  fcos
  fstpt out_buf+84(%rip)

  # Case 11 (+94, 10 B): fptan(+0.0) pushes 1.0 above +0.0.
  fldz
  fptan
  fstp %st(0)
  fstpt out_buf+94(%rip)

  # Case 12 (+104, 10 B): fsin(2^63) leaves source unmodified.
  fldt x87_2pow63(%rip)
  fsin
  fstpt out_buf+104(%rip)

  # Case 13 (+114, 10 B): fcos(2^63) leaves source unmodified.
  fldt x87_2pow63(%rip)
  fcos
  fstpt out_buf+114(%rip)

  # Emit all 128 deterministic bytes (bytes 124..127 remain 0) before self-checks.
  movl $1, %eax
  movl $1, %edi
  leaq out_buf(%rip), %rsi
  movl $128, %edx
  syscall
  cmpq $128, %rax
  jne .Lfail

  # Inline self-checks against exact expected 128-byte buffer.
  leaq out_buf(%rip), %rsi
  leaq expected_buf(%rip), %rdi
  movl $16, %ecx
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
  .long 0x00000000, 0x00009fb0  # Case 1: +FLT_MIN * (1-2^-24), FTZ=1
  .long 0x80000000, 0x00009fb0  # Case 2: -FLT_MIN * (1-2^-24), FTZ=1
  .long 0x00000000, 0x00009ff0  # Case 3: +FLT_MIN * (1-2^-24), FTZ=1|DAZ=1
  .long 0x00800000, 0x00001fb0  # Case 4: +FLT_MIN * (1-2^-24), FTZ=0
  .long 0x00800000, 0x00009f80  # Case 5: +FLT_MIN * 1.0f, FTZ=1
  .long 0x00000000, 0x00009fb0  # Case 6: +FLT_MIN * 0.5f, FTZ=1
  .long 0x00000000, 0x11223344, 0x55667788, 0x99aabbcc  # Case 7: lane preservation
  .quad 0x0000000000000000
  .word 0x0000                  # Case 8: fsin(+0.0)
  .quad 0x0000000000000000
  .word 0x8000                  # Case 9: fsin(-0.0)
  .quad 0x8000000000000000
  .word 0x3fff                  # Case 10: fcos(+0.0)
  .quad 0x0000000000000000
  .word 0x0000                  # Case 11: fptan(+0.0)
  .quad 0x8000000000000000
  .word 0x403e                  # Case 12: fsin(2^63)
  .quad 0x8000000000000000
  .word 0x403e                  # Case 13: fcos(2^63)
  .long 0x00000000              # deterministic tail padding

.data
.balign 16
xmm_lane_seed:     .long 0x00800000, 0x11223344, 0x55667788, 0x99aabbcc
mxcsr_clean:       .long 0x00001f80
mxcsr_ftz:         .long 0x00009f80
mxcsr_ftz_daz:     .long 0x00009fc0
f32_pos_flt_min:   .long 0x00800000
f32_neg_flt_min:   .long 0x80800000
f32_one_minus_ulp: .long 0x3f7fffff
f32_one:           .long 0x3f800000
f32_half:          .long 0x3f000000
.balign 16
x87_fcw_masked:    .word 0x037f
.balign 16
x87_neg_zero:      .quad 0x0000000000000000
                   .word 0x8000
.balign 16
x87_2pow63:        .quad 0x8000000000000000
                   .word 0x403e
.balign 16
out_buf:           .zero 128

.section .note.GNU-stack,"",@progbits
