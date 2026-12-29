# SPDX-License-Identifier: MIT
# WasmIRProbe-compatible x86-64 + SSE2 oracle verifying that WasmGuestOptPass
# MulAdd fusion (OP_WASMFLOATMULADD / OP_WASMVECTORFLOATMULADD):
#   1. Does NOT hoist mulss/mulsd/mulps/mulpd across ldmxcsr (rounding mode)
#      or stmxcsr (sticky PE flag observation).
#   2. Does NOT swap packed addps/addpd operands (preserving first-operand NaN
#      payload propagation).
# Uses strictly write(1) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming in scripts/check-elf-reference.sh.
.global _start
.text

.equ WRITE, 1
.equ EXIT, 60

_start:
  # Case 1: mulss under RN (0x1F80), then ldmxcsr RU (0x5F80), then addss 0.0f.
  # Exact product (1+2^-23)*(1+3*2^-23) = 1+4*2^-23+3*2^-46.
  # RN gives 0x3f800004; hoisting mulss past ldmxcsr(RU) would give 0x3f800005.
  ldmxcsr mxcsr_rn(%rip)
  movss f32_a(%rip), %xmm0
  mulss f32_b(%rip), %xmm0
  ldmxcsr mxcsr_ru(%rip)
  movss f32_zero(%rip), %xmm1
  addss %xmm0, %xmm1
  movd %xmm1, %eax
  cmp $0x3f800004, %eax
  jne .Lfail

  # Case 2: mulss (inexact, sets PE=0x20), then stmxcsr, then addss 0.0f.
  # Moving mulss past stmxcsr would observe PE=0 instead of PE=0x20.
  ldmxcsr mxcsr_rn(%rip)
  movss f32_a(%rip), %xmm0
  mulss f32_b(%rip), %xmm0
  stmxcsr saved_mxcsr(%rip)
  movss f32_zero(%rip), %xmm1
  addss %xmm0, %xmm1
  mov saved_mxcsr(%rip), %eax
  test $0x20, %eax
  jz .Lfail

  # Case 3: mulsd under RN, then ldmxcsr RU, then addsd 0.0.
  # Exact product (1+2^-52)*(1+3*2^-52) = 1+4*2^-52+3*2^-104.
  # RN gives 0x3ff0000000000004; RU would give 0x3ff0000000000005.
  ldmxcsr mxcsr_rn(%rip)
  movsd f64_a(%rip), %xmm0
  mulsd f64_b(%rip), %xmm0
  ldmxcsr mxcsr_ru(%rip)
  movsd f64_zero(%rip), %xmm1
  addsd %xmm0, %xmm1
  movq %xmm1, %rax
  movabs $0x3ff0000000000004, %rcx
  cmp %rcx, %rax
  jne .Lfail

  # Case 4: mulsd (inexact, sets PE=0x20), then stmxcsr, then addsd 0.0.
  ldmxcsr mxcsr_rn(%rip)
  movsd f64_a(%rip), %xmm0
  mulsd f64_b(%rip), %xmm0
  stmxcsr saved_mxcsr(%rip)
  movsd f64_zero(%rip), %xmm1
  addsd %xmm0, %xmm1
  mov saved_mxcsr(%rip), %eax
  test $0x20, %eax
  jz .Lfail

  # Case 5: packed addps NaN payload order: addps src=qnan_c, dst=mul(qnan_a, 1.0f).
  # x86 SSE returns first operand (dst=mul -> qnan_a=0x7fc00123), not qnan_c=0x7fc00456.
  ldmxcsr mxcsr_rn(%rip)
  movdqu ps_qnan_a(%rip), %xmm0
  movdqu ps_one(%rip), %xmm2
  mulps %xmm2, %xmm0
  movdqu ps_qnan_c(%rip), %xmm1
  addps %xmm1, %xmm0
  movd %xmm0, %eax
  cmp $0x7fc00123, %eax
  jne .Lfail

  # Case 6: packed addpd NaN payload order: addpd src=qnan_c, dst=mul(qnan_a, 1.0).
  # x86 SSE returns first operand (dst=mul -> 0x7ff8000000000123).
  ldmxcsr mxcsr_rn(%rip)
  movdqu pd_qnan_a(%rip), %xmm0
  movdqu pd_one(%rip), %xmm2
  mulpd %xmm2, %xmm0
  movdqu pd_qnan_c(%rip), %xmm1
  addpd %xmm1, %xmm0
  movq %xmm0, %rax
  movabs $0x7ff8000000000123, %rcx
  cmp %rcx, %rax
  jne .Lfail

  # Case 7: packed mulps under RN, then ldmxcsr RU, then addps 0.0f.
  ldmxcsr mxcsr_rn(%rip)
  movdqu ps_a(%rip), %xmm0
  movdqu ps_b(%rip), %xmm2
  mulps %xmm2, %xmm0
  ldmxcsr mxcsr_ru(%rip)
  movdqu ps_zero(%rip), %xmm1
  addps %xmm0, %xmm1
  movd %xmm1, %eax
  cmp $0x3f800004, %eax
  jne .Lfail

  # Case 8: packed mulpd (inexact, sets PE=0x20), then stmxcsr, then addpd 0.0.
  ldmxcsr mxcsr_rn(%rip)
  movdqu pd_a(%rip), %xmm0
  movdqu pd_b(%rip), %xmm2
  mulpd %xmm2, %xmm0
  stmxcsr saved_mxcsr(%rip)
  movdqu pd_zero(%rip), %xmm1
  addpd %xmm0, %xmm1
  mov saved_mxcsr(%rip), %eax
  test $0x20, %eax
  jz .Lfail

  # Restore default MXCSR before exit.
  ldmxcsr mxcsr_rn(%rip)

  mov $WRITE, %eax
  mov $1, %edi
  lea msg(%rip), %rsi
  mov $20, %edx
  syscall
  xor %edi, %edi
  mov $EXIT, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $EXIT, %eax
  syscall

.section .bss
.balign 16
saved_mxcsr:
  .long 0

.section .rodata
.balign 16
mxcsr_rn:
  .long 0x1f80
mxcsr_ru:
  .long 0x5f80
f32_a:
  .long 0x3f800001
f32_b:
  .long 0x3f800003
f32_zero:
  .long 0x00000000
f64_a:
  .quad 0x3ff0000000000001
f64_b:
  .quad 0x3ff0000000000003
f64_zero:
  .quad 0x0000000000000000

.balign 16
ps_a:
  .long 0x3f800001, 0x3f800001, 0x3f800001, 0x3f800001
ps_b:
  .long 0x3f800003, 0x3f800003, 0x3f800003, 0x3f800003
ps_zero:
  .long 0, 0, 0, 0
ps_one:
  .long 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000
ps_qnan_a:
  .long 0x7fc00123, 0x7fc00123, 0x7fc00123, 0x7fc00123
ps_qnan_c:
  .long 0x7fc00456, 0x7fc00456, 0x7fc00456, 0x7fc00456

.balign 16
pd_a:
  .quad 0x3ff0000000000001, 0x3ff0000000000001
pd_b:
  .quad 0x3ff0000000000003, 0x3ff0000000000003
pd_zero:
  .quad 0, 0
pd_one:
  .quad 0x3ff0000000000000, 0x3ff0000000000000
pd_qnan_a:
  .quad 0x7ff8000000000123, 0x7ff8000000000123
pd_qnan_c:
  .quad 0x7ff8000000000456, 0x7ff8000000000456

msg:
  .ascii "MULADD_MXCSR_NAN_OK\n"
