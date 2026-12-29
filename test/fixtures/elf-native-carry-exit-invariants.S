# SPDX-License-Identifier: MIT
# WasmIRProbe-compatible x86-64 oracle for lazy carry-invert (PendingCarryInvert)
# normalization across syscall exits (write R11 capture + post-syscall CF).
# Uses strictly write(1) and exit(60) syscalls; auto-discovered via
# elf-native-*.S naming in scripts/check-elf-reference.sh.
.global _start
.text

.equ WRITE, 1
.equ EXIT, 60

.macro PREP_WRITE
  mov $WRITE, %eax
  mov $1, %edi
  lea tick(%rip), %rsi
  mov $1, %edx
.endm

_start:
  # Case 1: ADD (CF=1) -> syscall write(1) -> check R11.CF==1 and post-syscall CF==1
  PREP_WRITE
  mov $0xffffffff, %r8d
  add $1, %r8d
  syscall
  jnc .Lfail
  test $1, %r11
  jz .Lfail

  # Case 2: ADD (CF=0) -> syscall write(1)
  PREP_WRITE
  mov $1, %r8d
  add $1, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 3: STC; AND (CF=0) -> syscall write(1)
  PREP_WRITE
  stc
  mov $0x55, %r8d
  and $0x0f, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 4: STC; TEST (CF=0) -> syscall write(1)
  PREP_WRITE
  stc
  mov $0x55, %r8d
  test %r8d, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 5: SHL $1 (MSB=1 -> CF=1) -> syscall write(1)
  PREP_WRITE
  clc
  mov $0x80000000, %r8d
  shl $1, %r8d
  syscall
  jnc .Lfail
  test $1, %r11
  jz .Lfail

  # Case 6: SHL $1 (MSB=0 -> CF=0) -> syscall write(1)
  PREP_WRITE
  stc
  mov $0x1234, %r8d
  shl $1, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 7: ADC (CF=1) -> syscall write(1)
  PREP_WRITE
  stc
  mov $0xffffffff, %r8d
  adc $0, %r8d
  syscall
  jnc .Lfail
  test $1, %r11
  jz .Lfail

  # Case 8: ADC (CF=0) -> syscall write(1)
  PREP_WRITE
  stc
  mov $0, %r8d
  adc $0, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Case 9: SUB (borrow -> CF=1) -> syscall write(1)
  PREP_WRITE
  mov $1, %r8d
  sub $2, %r8d
  syscall
  jnc .Lfail
  test $1, %r11
  jz .Lfail

  # Case 10: SBB (no borrow -> CF=0) -> syscall write(1)
  PREP_WRITE
  stc
  mov $5, %r8d
  sbb $3, %r8d
  syscall
  jc .Lfail
  test $1, %r11
  jnz .Lfail

  # Emit deterministic completion banner via write(1).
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

.section .rodata
tick:
  .ascii "."
msg:
  .ascii "CARRY_EXIT_INVAR_OK\n"
