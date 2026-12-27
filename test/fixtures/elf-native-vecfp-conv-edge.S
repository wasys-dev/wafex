# SPDX-License-Identifier: MIT
# WasmIRProbe-compatible x86-64 + SSE2 oracle for VectorFloatConvertOps:
#   - cvtpd2ps near FLT_MAX / 2^128 across all 4 MXCSR rounding modes (OE/PE)
#   - cvtpd2ps negative/positive subnormal under RD/RU (UE/PE)
#   - cvtpd2ps negative FLT_MAX + 0.5 ulp under RU/RZ (PE only, OE=0)
#   - cvtps2pd NaN payload + sign widening
#   - cvtsd2ss / cvtss2sd upper-lane preservation and Src == Dst aliasing
# Uses strictly write(1/2) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming in scripts/check-elf-reference.sh.
.global _start
.text

.equ WRITE, 1
.equ EXIT, 60

.macro CHECK_CASE id, got_reg, exp_imm
  movabs $\exp_imm, %rcx
  cmp %rcx, \got_reg
  je 1f
  mov $\id, %r12d
  mov \got_reg, %r13
  mov %rcx, %r14
  jmp .Lfail
1:
.endm

.macro TEST_CVTPD2PS id, mxcsr_val, in_label, exp_bits, exp_flags
  ldmxcsr default_mxcsr(%rip)
  movl $\mxcsr_val, cur_mxcsr(%rip)
  ldmxcsr cur_mxcsr(%rip)
  movdqu \in_label(%rip), %xmm0
  cvtpd2ps %xmm0, %xmm1
  stmxcsr cur_mxcsr(%rip)
  movd %xmm1, %eax
  CHECK_CASE \id, %rax, \exp_bits
  mov cur_mxcsr(%rip), %eax
  and $0x3f, %eax
  CHECK_CASE (\id + 100), %rax, \exp_flags
.endm

_start:
  # FLT_MAX exact across RC=0..3
  TEST_CVTPD2PS 1, 0x1f80, pd_flt_max, 0x7f7fffff, 0x00
  TEST_CVTPD2PS 2, 0x3f80, pd_flt_max, 0x7f7fffff, 0x00
  TEST_CVTPD2PS 3, 0x5f80, pd_flt_max, 0x7f7fffff, 0x00
  TEST_CVTPD2PS 4, 0x7f80, pd_flt_max, 0x7f7fffff, 0x00

  # FLT_MAX + 0.5 ulp across RC=0..3
  TEST_CVTPD2PS 5, 0x1f80, pd_flt_max_h, 0x7f800000, 0x28
  TEST_CVTPD2PS 6, 0x3f80, pd_flt_max_h, 0x7f7fffff, 0x20
  TEST_CVTPD2PS 7, 0x5f80, pd_flt_max_h, 0x7f800000, 0x28
  TEST_CVTPD2PS 8, 0x7f80, pd_flt_max_h, 0x7f7fffff, 0x20

  # 2^128 across RC=0..3 (OE=1 even when RD/RZ returns FLT_MAX)
  TEST_CVTPD2PS 9,  0x1f80, pd_2p128, 0x7f800000, 0x28
  TEST_CVTPD2PS 10, 0x3f80, pd_2p128, 0x7f7fffff, 0x28
  TEST_CVTPD2PS 11, 0x5f80, pd_2p128, 0x7f800000, 0x28
  TEST_CVTPD2PS 12, 0x7f80, pd_2p128, 0x7f7fffff, 0x28

  # Tiny subnormals under RD/RU (UE|PE = 0x30)
  TEST_CVTPD2PS 13, 0x3f80, pd_neg_tiny, 0x80000001, 0x30
  TEST_CVTPD2PS 14, 0x5f80, pd_pos_tiny, 0x00000001, 0x30

  # Negative FLT_MAX + 0.5 ulp under RU/RZ (PE only, OE=0)
  TEST_CVTPD2PS 15, 0x5f80, pd_neg_flt_max_h, 0xff7fffff, 0x20
  TEST_CVTPD2PS 16, 0x7f80, pd_neg_flt_max_h, 0xff7fffff, 0x20

  # cvtps2pd NaN payload + sign widening (Src == Dst alias)
  ldmxcsr default_mxcsr(%rip)
  movdqu ps_neg_qnan(%rip), %xmm0
  cvtps2pd %xmm0, %xmm0
  movq %xmm0, %rax
  CHECK_CASE 17, %rax, 0xfff82468a0000000

  # cvtsd2ss upper-lane preservation + Src == Dst alias
  ldmxcsr default_mxcsr(%rip)
  movdqu lane_guard(%rip), %xmm1
  movsd pd_one_half(%rip), %xmm0
  cvtsd2ss %xmm0, %xmm1
  movd %xmm1, %eax
  CHECK_CASE 18, %rax, 0x3f000000
  movdqu %xmm1, out_buf(%rip)
  mov out_buf+8(%rip), %rax
  CHECK_CASE 19, %rax, 0xfeedfacecafebabe

  # cvtss2sd upper-lane preservation
  ldmxcsr default_mxcsr(%rip)
  movdqu lane_guard(%rip), %xmm2
  movss f32_two(%rip), %xmm3
  cvtss2sd %xmm3, %xmm2
  movq %xmm2, %rax
  CHECK_CASE 20, %rax, 0x4000000000000000
  movdqu %xmm2, out_buf(%rip)
  mov out_buf+8(%rip), %rax
  CHECK_CASE 21, %rax, 0xfeedfacecafebabe

  ldmxcsr default_mxcsr(%rip)
  mov $WRITE, %rax
  mov $1, %rdi
  lea ok_msg(%rip), %rsi
  mov $19, %rdx
  syscall
  xor %edi, %edi
  mov $EXIT, %eax
  syscall

.Lfail:
  lea fail_buf+10(%rip), %rdi
  mov %r12, %rax
  call .Lfmt_hex64
  lea fail_buf+31(%rip), %rdi
  mov %r13, %rax
  call .Lfmt_hex64
  lea fail_buf+52(%rip), %rdi
  mov %r14, %rax
  call .Lfmt_hex64
  mov $WRITE, %rax
  mov $2, %rdi
  lea fail_buf(%rip), %rsi
  mov $69, %rdx
  syscall
  mov %r12d, %edi
  mov $EXIT, %eax
  syscall

.Lfmt_hex64:
  mov $16, %ecx
.Lhex_loop:
  rol $4, %rax
  mov %eax, %edx
  and $0xf, %edx
  lea hex_digits(%rip), %rsi
  movzbl (%rsi,%rdx,1), %edx
  mov %dl, (%rdi)
  inc %rdi
  dec %ecx
  jnz .Lhex_loop
  ret

.section .data
.balign 16
fail_buf:
  .ascii "FAIL case=0000000000000000 got=0000000000000000 exp=0000000000000000\n"

.section .bss
.balign 16
cur_mxcsr:
  .long 0
out_buf:
  .skip 16

.section .rodata
hex_digits:
  .ascii "0123456789abcdef"
ok_msg:
  .ascii "VECFP_CONV_EDGE_OK\n"
.balign 16
default_mxcsr:
  .long 0x1f80
f32_two:
  .long 0x40000000
pd_one_half:
  .quad 0x3fe0000000000000, 0
.balign 16
pd_flt_max:
  .quad 0x47efffffe0000000, 0
pd_flt_max_h:
  .quad 0x47effffff0000000, 0
pd_2p128:
  .quad 0x47f0000000000000, 0
pd_neg_tiny:
  .quad 0xb690000000000000, 0
pd_pos_tiny:
  .quad 0x3690000000000000, 0
pd_neg_flt_max_h:
  .quad 0xc7effffff0000000, 0
ps_neg_qnan:
  .long 0xffc12345, 0, 0, 0
lane_guard:
  .quad 0x0123456789abcdef, 0xfeedfacecafebabe
