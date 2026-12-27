# SPDX-License-Identifier: MIT
# WasmIRProbe-compatible x86-64 + SSE2 oracle verifying that post-pass
# WasmGuestOptPass MulAdd fusion (OP_WASMFLOATMULADD / OP_WASMVECTORFLOATMULADD)
# still triggers WafexSSEFloat32 / WafexSSEFloat64 imports in WasmIRProbe.
# Contains ZERO unfused mul/add pairs so unpatched WasmIRProbe omits both
# SSE float imports and fails RequireSSEFloatImport.
# Uses strictly write(1) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming in scripts/check-elf-reference.sh.
.global _start
.text

.equ WRITE, 1
.equ EXIT, 60

_start:
  # Case 1: scalar f32 fused mul-add: 4.0 + (1.5 * 2.0) = 7.0 (0x40e00000)
  movss f32_a(%rip), %xmm0
  mulss f32_b(%rip), %xmm0
  movss f32_c(%rip), %xmm1
  addss %xmm0, %xmm1
  movd %xmm1, %eax
  cmp $0x40e00000, %eax
  jne .Lfail

  # Case 2: scalar f32 fused mul-sub: 4.0 - (1.5 * 2.0) = 1.0 (0x3f800000)
  movss f32_a(%rip), %xmm0
  mulss f32_b(%rip), %xmm0
  movss f32_c(%rip), %xmm1
  subss %xmm0, %xmm1
  movd %xmm1, %eax
  cmp $0x3f800000, %eax
  jne .Lfail

  # Case 3: scalar f64 fused mul-add: 4.0 + (1.5 * 2.0) = 7.0 (0x401c000000000000)
  movsd f64_a(%rip), %xmm0
  mulsd f64_b(%rip), %xmm0
  movsd f64_c(%rip), %xmm1
  addsd %xmm0, %xmm1
  movq %xmm1, %rax
  movabs $0x401c000000000000, %rcx
  cmp %rcx, %rax
  jne .Lfail

  # Case 4: scalar f64 fused mul-sub: 4.0 - (1.5 * 2.0) = 1.0 (0x3ff0000000000000)
  movsd f64_a(%rip), %xmm0
  mulsd f64_b(%rip), %xmm0
  movsd f64_c(%rip), %xmm1
  subsd %xmm0, %xmm1
  movq %xmm1, %rax
  movabs $0x3ff0000000000000, %rcx
  cmp %rcx, %rax
  jne .Lfail

  # Case 5: packed f32x4 fused mul-add
  movdqu ps_a(%rip), %xmm0
  movdqu ps_b(%rip), %xmm2
  mulps %xmm2, %xmm0
  movdqu ps_c(%rip), %xmm1
  addps %xmm0, %xmm1
  movdqu %xmm1, out_buf(%rip)
  lea out_buf(%rip), %rsi
  lea ps_add_exp(%rip), %rdi
  mov $0, %ecx
.Lcheck_ps_add:
  mov (%rsi,%rcx,4), %eax
  cmp (%rdi,%rcx,4), %eax
  jne .Lfail
  inc %ecx
  cmp $4, %ecx
  jne .Lcheck_ps_add

  # Case 6: packed f32x4 fused mul-sub
  movdqu ps_a(%rip), %xmm0
  movdqu ps_b(%rip), %xmm2
  mulps %xmm2, %xmm0
  movdqu ps_c(%rip), %xmm1
  subps %xmm0, %xmm1
  movdqu %xmm1, out_buf(%rip)
  lea out_buf(%rip), %rsi
  lea ps_sub_exp(%rip), %rdi
  mov $0, %ecx
.Lcheck_ps_sub:
  mov (%rsi,%rcx,4), %eax
  cmp (%rdi,%rcx,4), %eax
  jne .Lfail
  inc %ecx
  cmp $4, %ecx
  jne .Lcheck_ps_sub

  # Case 7: packed f64x2 fused mul-add
  movdqu pd_a(%rip), %xmm0
  movdqu pd_b(%rip), %xmm2
  mulpd %xmm2, %xmm0
  movdqu pd_c(%rip), %xmm1
  addpd %xmm0, %xmm1
  movdqu %xmm1, out_buf(%rip)
  mov out_buf(%rip), %rax
  cmp pd_add_exp(%rip), %rax
  jne .Lfail
  mov out_buf+8(%rip), %rax
  cmp pd_add_exp+8(%rip), %rax
  jne .Lfail

  # Case 8: packed f64x2 fused mul-sub
  movdqu pd_a(%rip), %xmm0
  movdqu pd_b(%rip), %xmm2
  mulpd %xmm2, %xmm0
  movdqu pd_c(%rip), %xmm1
  subpd %xmm0, %xmm1
  movdqu %xmm1, out_buf(%rip)
  mov out_buf(%rip), %rax
  cmp pd_sub_exp(%rip), %rax
  jne .Lfail
  mov out_buf+8(%rip), %rax
  cmp pd_sub_exp+8(%rip), %rax
  jne .Lfail

  mov $WRITE, %eax
  mov $1, %edi
  lea msg(%rip), %rsi
  mov $22, %edx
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
out_buf:
  .skip 16

.section .rodata
.balign 16
f32_a:
  .long 0x3fc00000 # 1.5f
f32_b:
  .long 0x40000000 # 2.0f
f32_c:
  .long 0x40800000 # 4.0f
f64_a:
  .quad 0x3ff8000000000000 # 1.5
f64_b:
  .quad 0x4000000000000000 # 2.0
f64_c:
  .quad 0x4010000000000000 # 4.0

.balign 16
ps_a:
  .long 0x3fc00000, 0xc0200000, 0x40400000, 0xbf800000 # 1.5, -2.5, 3.0, -1.0
ps_b:
  .long 0x40000000, 0x40400000, 0xbf000000, 0x40800000 # 2.0, 3.0, -0.5, 4.0
ps_c:
  .long 0x40800000, 0x3f000000, 0x40000000, 0x40a00000 # 4.0, 0.5, 2.0, 5.0
ps_add_exp:
  .long 0x40e00000, 0xc0e00000, 0x3f000000, 0x3f800000 # 7.0, -7.0, 0.5, 1.0
ps_sub_exp:
  .long 0x3f800000, 0x41000000, 0x40600000, 0x41100000 # 1.0, 8.0, 3.5, 9.0

.balign 16
pd_a:
  .quad 0x3ff8000000000000, 0xc004000000000000 # 1.5, -2.5
pd_b:
  .quad 0x4000000000000000, 0x4008000000000000 # 2.0, 3.0
pd_c:
  .quad 0x4010000000000000, 0x3fe0000000000000 # 4.0, 0.5
pd_add_exp:
  .quad 0x401c000000000000, 0xc01c000000000000 # 7.0, -7.0
pd_sub_exp:
  .quad 0x3ff0000000000000, 0x4020000000000000 # 1.0, 8.0

msg:
  .ascii "MULADD_SSE_IMPORTS_OK\n"
