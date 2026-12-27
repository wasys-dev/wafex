# SPDX-License-Identifier: MIT
# Baseline x86-64 + x87 regression fixture for Z3-w341 (SoftFloat.cpp unmasked
# x87 ES/B pending exception propagation on FSCALE, FYL2X, FYL2XP1, FPATAN and
# missing denormal exception DE on FPATAN).
# Strictly uses write(1, out_buf, 58) and exit(status) syscalls only.
.text
.global _start
.type _start,@function

.macro X87_BIN_CASE out_off, op, fcw_label, st1_label, st0_label, fsw_mask
  fninit
  fldt \st1_label(%rip)
  fldt \st0_label(%rip)
  fldcw \fcw_label(%rip)
  \op
  fnstsw %ax
  fnclex
  andl $\fsw_mask, %eax
  movw %ax, out_buf+\out_off(%rip)
.endm

.macro X87_UN_CASE out_off, op, fcw_label, st0_label, fsw_mask
  fninit
  fldt \st0_label(%rip)
  fldcw \fcw_label(%rip)
  \op
  fnstsw %ax
  fnclex
  andl $\fsw_mask, %eax
  movw %ax, out_buf+\out_off(%rip)
.endm

_start:
  # Case 1: FSCALE(ST(1)=2.0, ST(0)=sNaN), FCW=0x037E (IM=0) -> IE|ES|B (0x8081)
  X87_BIN_CASE 0, fscale, fcw_unmask_im, ext80_two, ext80_snan, 0x8081
  # Case 2: FSCALE(ST(1)=32768.0, ST(0)=2^16383), FCW=0x0377 (OM=0) -> OE|ES|B (0x8088)
  X87_BIN_CASE 2, fscale, fcw_unmask_om, ext80_32768, ext80_maxpow2, 0x8088
  # Case 3: FSCALE(ST(1)=-32768.0, ST(0)=2^-16382), FCW=0x036F (UM=0) -> UE|ES|B (0x8090)
  X87_BIN_CASE 4, fscale, fcw_unmask_um, ext80_neg_32768, ext80_minnorm, 0x8090
  # Case 4: FYL2X(ST(1)=1.0, ST(0)=sNaN), FCW=0x037E (IM=0) -> IE|ES|B (0x8081)
  X87_BIN_CASE 6, fyl2x, fcw_unmask_im, ext80_one, ext80_snan, 0x8081
  # Case 5: FYL2X(ST(1)=2^16383, ST(0)=4.0), FCW=0x0377 (OM=0) -> OE|ES|B (0x8088)
  X87_BIN_CASE 8, fyl2x, fcw_unmask_om, ext80_maxpow2, ext80_four, 0x8088
  # Case 6: FYL2XP1(ST(1)=1.0, ST(0)=sNaN), FCW=0x037E (IM=0) -> IE|ES|B (0x8081)
  X87_BIN_CASE 10, fyl2xp1, fcw_unmask_im, ext80_one, ext80_snan, 0x8081
  # Case 7: FPATAN(ST(1)=1.0, ST(0)=sNaN), FCW=0x037E (IM=0) -> IE|ES|B (0x8081)
  X87_BIN_CASE 12, fpatan, fcw_unmask_im, ext80_one, ext80_snan, 0x8081
  # Case 8: FPATAN(ST(1)=+0.0, ST(0)=denorm), FCW=0x037D (DM=0) -> DE|ES|B (0x8082)
  X87_BIN_CASE 14, fpatan, fcw_unmask_dm, ext80_zero, ext80_denorm, 0x8082
  # Case 9: FPATAN(ST(1)=+0.0, ST(0)=denorm), FCW=0x037F (DM=1) -> DE (0x0002)
  X87_BIN_CASE 16, fpatan, fcw_masked, ext80_zero, ext80_denorm, 0x8082
  # Case 10: FSQRT(2.0), FCW=0x037F (masked) -> PE (0x0020)
  X87_UN_CASE 18, fsqrt, fcw_masked, ext80_two, 0x80a0
  # Case 11: FDIV(1.0, 0.0), FCW=0x037B (ZM=0) -> ZE|ES|B (0x8084)
  X87_BIN_CASE 20, fdivp, fcw_unmask_zm, ext80_zero, ext80_one, 0x8084
  # Case 12: FMUL(2^16383, 2.0), FCW=0x0377 (OM=0) -> OE|ES|B (0x8088)
  X87_BIN_CASE 22, fmulp, fcw_unmask_om, ext80_two, ext80_maxpow2, 0x8088
  # Case 13: FMUL(2^-16382, 0.5), FCW=0x036F (UM=0) -> UE|ES|B (0x8090)
  X87_BIN_CASE 24, fmulp, fcw_unmask_um, ext80_half, ext80_minnorm, 0x8090
  # Case 14: FDIV(1.0, 3.0), FCW=0x037F (masked) -> PE (0x0020)
  X87_BIN_CASE 26, fdivp, fcw_masked, ext80_three, ext80_one, 0x80a0
  # Case 15: FSIN(unnormal exp=0x403e, sig=1), FCW=0x037E (IM=0) -> IE|ES|B (0x8081), C2=0
  X87_UN_CASE 28, fsin, fcw_unmask_im, ext80_unnormal_2p63, 0x8481
  # Case 16: FSIN(2^63 normal), FCW=0x037E (IM=0) -> C2 (0x0400), IE=ES=B=0
  X87_UN_CASE 30, fsin, fcw_unmask_im, ext80_2p63, 0x8481
  # Case 17: FPREM(minnorm+1ulp, minnorm), FCW=0x036F (UM=0) -> UE|ES|B|C1 (0x8290)
  X87_BIN_CASE 32, fprem, fcw_unmask_um, ext80_minnorm, ext80_minnorm_plus1, 0xc69f
  # Case 18: FPREM(minnorm+1ulp, minnorm), FCW=0x037F (UM=1) -> C1=1, UE=0 (0x0200)
  X87_BIN_CASE 34, fprem, fcw_masked, ext80_minnorm, ext80_minnorm_plus1, 0xc69f
  # Case 19: FPREM1(minnorm+1ulp, minnorm), FCW=0x036F (UM=0) -> UE|ES|B|C1 (0x8290)
  X87_BIN_CASE 36, fprem1, fcw_unmask_um, ext80_minnorm, ext80_minnorm_plus1, 0xc69f
  # Case 20: FPREM(subnorm, 1.0), FCW=0x036F (UM=0, DM=1) -> UE|DE|ES|B (0x8092)
  X87_BIN_CASE 38, fprem, fcw_unmask_um, ext80_one, ext80_denorm, 0xc69f
  # Case 21: FPREM(subnorm, +Inf), FCW=0x036F (UM=0, DM=1) -> DE only, UE=0 (0x0002)
  X87_BIN_CASE 40, fprem, fcw_unmask_um, ext80_pinf, ext80_denorm, 0xc69f
  # Case 22: FPREM(minnorm, minnorm), FCW=0x036F (UM=0) -> exact 0, C1=1, UE=0 (0x0200)
  X87_BIN_CASE 42, fprem, fcw_unmask_um, ext80_minnorm, ext80_minnorm, 0xc69f
  # Case 23: FRNDINT(-1.5, RN=00) -> PE|C1 (0x0220)
  X87_UN_CASE 44, frndint, fcw_masked, ext80_neg1p5, 0x82a0
  # Case 24: FRNDINT(-1.5, RD=01) -> PE|C1 (0x0220)
  X87_UN_CASE 46, frndint, fcw_rd, ext80_neg1p5, 0x82a0
  # Case 25: FRNDINT(-1.5, RU=10) -> PE, C1=0 (0x0020)
  X87_UN_CASE 48, frndint, fcw_ru, ext80_neg1p5, 0x82a0
  # Case 26: FRNDINT(-1.5, RZ=11) -> PE, C1=0 (0x0020)
  X87_UN_CASE 50, frndint, fcw_rz, ext80_neg1p5, 0x82a0
  # Case 27: FMUL(2^-16382, 0.5), FCW=0x037F (UM=1) -> exact subnormal, UE=0 (0x0000)
  X87_BIN_CASE 52, fmulp, fcw_masked, ext80_half, ext80_minnorm, 0x80b0
  # Case 28: FDIV(2^-16382, 2.0), FCW=0x036F (UM=0) -> exact subnormal, UE|ES|B (0x8090)
  X87_BIN_CASE 54, fdivp, fcw_unmask_um, ext80_two, ext80_minnorm, 0x80b0
  # Case 29: FADD(denorm, denorm), FCW=0x036F (UM=0, DM=1) -> exact subnormal, UE|DE|ES|B (0x8092)
  X87_BIN_CASE 56, faddp, fcw_unmask_um, ext80_denorm, ext80_denorm, 0x80b2

  fninit

  movl $1, %eax
  movl $1, %edi
  leaq out_buf(%rip), %rsi
  movl $58, %edx
  syscall

  xorl %ecx, %ecx
  leaq out_buf(%rip), %r8
  leaq expected_buf(%rip), %r9
.Lcheck:
  cmpq $29, %rcx
  je .Lpass
  movzwl (%r8, %rcx, 2), %eax
  movzwl (%r9, %rcx, 2), %edx
  cmpl %edx, %eax
  jne .Lfail
  incq %rcx
  jmp .Lcheck

.Lfail:
  leal 1(%rcx), %edi
  movl $60, %eax
  syscall

.Lpass:
  xorl %edi, %edi
  movl $60, %eax
  syscall

.section .rodata
.balign 16
fcw_unmask_im:
  .word 0x037e
.balign 16
fcw_unmask_zm:
  .word 0x037b
.balign 16
fcw_unmask_dm:
  .word 0x037d
.balign 16
fcw_unmask_om:
  .word 0x0377
.balign 16
fcw_unmask_um:
  .word 0x036f
.balign 16
fcw_masked:
  .word 0x037f
.balign 16
fcw_rd:
  .word 0x077f
.balign 16
fcw_ru:
  .word 0x0b7f
.balign 16
fcw_rz:
  .word 0x0f7f
.balign 16
ext80_zero:
  .quad 0x0000000000000000
  .word 0x0000
  .zero 6
.balign 16
ext80_one:
  .quad 0x8000000000000000
  .word 0x3fff
  .zero 6
.balign 16
ext80_two:
  .quad 0x8000000000000000
  .word 0x4000
  .zero 6
.balign 16
ext80_four:
  .quad 0x8000000000000000
  .word 0x4001
  .zero 6
.balign 16
ext80_32768:
  .quad 0x8000000000000000
  .word 0x400e
  .zero 6
.balign 16
ext80_neg_32768:
  .quad 0x8000000000000000
  .word 0xc00e
  .zero 6
.balign 16
ext80_maxpow2:
  .quad 0x8000000000000000
  .word 0x7ffe
  .zero 6
.balign 16
ext80_minnorm:
  .quad 0x8000000000000000
  .word 0x0001
  .zero 6
.balign 16
ext80_denorm:
  .quad 0x0000000000000001
  .word 0x0000
  .zero 6
.balign 16
ext80_snan:
  .quad 0x8000000000000001
  .word 0x7fff
  .zero 6
.balign 16
.balign 16
ext80_half:
  .quad 0x8000000000000000
  .word 0x3ffe
  .zero 6
.balign 16
ext80_three:
  .quad 0xc000000000000000
  .word 0x4000
  .zero 6
.balign 16
ext80_2p63:
  .quad 0x8000000000000000
  .word 0x403e
  .zero 6
.balign 16
ext80_unnormal_2p63:
  .quad 0x0000000000000001
  .word 0x403e
  .zero 6
.balign 16
.balign 16
ext80_minnorm_plus1:
  .quad 0x8000000000000001
  .word 0x0001
  .zero 6
.balign 16
ext80_pinf:
  .quad 0x8000000000000000
  .word 0x7fff
  .zero 6
.balign 16
ext80_neg1p5:
  .quad 0xc000000000000000
  .word 0xbfff
  .zero 6
.balign 16
expected_buf:
  .word 0x8081, 0x8088, 0x8090, 0x8081, 0x8088, 0x8081, 0x8081, 0x8082, 0x0002
  .word 0x0020, 0x8084, 0x8088, 0x8090, 0x0020, 0x8081, 0x0400
  .word 0x8290, 0x0200, 0x8290, 0x8092, 0x0002, 0x0200
  .word 0x0220, 0x0220, 0x0020, 0x0020
  .word 0x0000, 0x8090, 0x8092

.data
.balign 16
out_buf:
  .zero 58

.section .note.GNU-stack,"",@progbits
