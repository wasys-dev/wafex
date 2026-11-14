// SPDX-License-Identifier: MIT
// Check that x87 control words loaded directly or from saved FPU state have
// the same architecturally normalized value as native x86.
.section .text
.global _start
.type _start,@function
_start:
  // FLDCW: reserved bits are discarded and fixed bit 6 is set.
  fldcw cw_zero(%rip)
  fnstcw observed(%rip)
  cmpw $0x0040, observed(%rip)
  jne fail

  fldcw cw_all_ones(%rip)
  fnstcw observed(%rip)
  cmpw $0x1f7f, observed(%rip)
  jne fail

  fldcw cw_pc_zero(%rip)
  fnstcw observed(%rip)
  cmpw $0x0340, observed(%rip)
  jne fail

  fldcw cw_valid(%rip)
  fnstcw observed(%rip)
  cmpw $0x037f, observed(%rip)
  jne fail

  // FXRSTOR: first capture a valid image, then poison only its FCW.
  fxsave64 fx_image(%rip)
  movw $0xffff, fx_image(%rip)
  fxrstor64 fx_image(%rip)
  fnstcw observed(%rip)
  cmpw $0x1f7f, observed(%rip)
  jne fail

  // FRSTOR: FNSAVE's legacy environment begins with the 16-bit FCW.
  fnsave fr_image(%rip)
  movw $0x0000, fr_image(%rip)
  frstor fr_image(%rip)
  fnstcw observed(%rip)
  cmpw $0x0040, observed(%rip)
  jne fail

  mov $1, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_end-success, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall

fail:
  mov $60, %eax
  mov $1, %edi
  syscall

.section .rodata
.balign 2
cw_zero:       .word 0x0000
cw_all_ones:   .word 0xffff
cw_pc_zero:    .word 0x0300
cw_valid:      .word 0x037f
success:       .ascii "X87_CONTROL_WORD_OK\n"
success_end:

.section .bss
.balign 16
observed:      .skip 2
.balign 16
fx_image:      .skip 512
.balign 16
fr_image:      .skip 108
