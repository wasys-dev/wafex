# SPDX-License-Identifier: MIT
# Native x86-64 oracle for lazy carry-invert (PendingCarryInvert) tracking across
# ADC/SBB, FCMP (UCOMISD), ShiftFlags (SHL), RotateFlags (ROL), and StoreNZCV (SAHF)
# followed by flag-preserving exiting ops (CPUID/RDTSC).
.global _start
.text

.balign 16
_start:
  # Case 1: STC; SBB without borrow (5 - 3 - 1 = 1, CF=0) -> CPUID must preserve CF=0
  stc
  mov $5, %r8d
  mov $3, %r9d
  sbb %r9d, %r8d
  cmp $1, %r8d
  jne .Lfail
  stc
  mov $5, %r8d
  mov $3, %r9d
  mov $0, %eax
  sbb %r9d, %r8d
  cpuid
  jc .Lfail

  # Case 2: STC; SBB without borrow (CF=0) -> RDTSC must preserve CF=0
  stc
  mov $5, %r8d
  mov $3, %r9d
  sbb %r9d, %r8d
  rdtsc
  jc .Lfail

  # Case 3: CLC; SBB with borrow (1 - 2 - 0 = -1, CF=1) -> CPUID must preserve CF=1
  clc
  mov $1, %r8d
  mov $2, %r9d
  mov $0, %eax
  sbb %r9d, %r8d
  cpuid
  jnc .Lfail

  # Case 4: ADD (CF=1) -> ADC (0 + 0 + 1 = 1, CF=0) -> CPUID must preserve CF=0
  mov $0xffffffff, %r8d
  mov $0, %r9d
  mov $0, %eax
  add $1, %r8d
  adc $0, %r9d
  cpuid
  jc .Lfail
  cmp $1, %r9d
  jne .Lfail

  # Case 5: ADD (CF=1) -> ADC (0xffffffff + 0 + 1 = 0, CF=1) -> RDTSC must preserve CF=1
  mov $0xffffffff, %r8d
  mov $0xffffffff, %r9d
  add $1, %r8d
  adc $0, %r9d
  rdtsc
  jnc .Lfail
  test %r9d, %r9d
  jne .Lfail

  # Case 6: ADD (CF=1) -> UCOMISD (equal -> CF=0) -> CPUID must preserve CF=0
  pxor %xmm0, %xmm0
  mov $0xffffffff, %r8d
  mov $0, %eax
  add $1, %r8d
  ucomisd %xmm0, %xmm0
  cpuid
  jc .Lfail

  # Case 7: STC; SHL $1 (MSB=0 -> CF=0) -> CPUID must preserve CF=0
  stc
  mov $0x1234, %r8d
  mov $0, %eax
  shl $1, %r8d
  cpuid
  jc .Lfail

  # Case 8: STC; ROL $1 (MSB=0 -> CF=0) -> RDTSC must preserve CF=0
  stc
  mov $0x1234, %r8d
  rol $1, %r8d
  rdtsc
  jc .Lfail

  # Case 9: ADD (CF=1) -> SAHF (AH=0 -> CF=0) -> CPUID must preserve CF=0
  mov $0xffffffff, %r8d
  mov $0, %eax
  add $1, %r8d
  sahf
  cpuid
  jc .Lfail

  # Case 10: ADD (CF=0) -> SAHF (AH=1 -> CF=1) -> RDTSC must preserve CF=1
  mov $0, %r8d
  mov $0x0100, %eax
  add $1, %r8d
  sahf
  rdtsc
  jnc .Lfail

  # Case 11: SUB (CF=1) -> SBB (0 - 0 - 1 = -1, CF=1) -> CPUID must preserve CF=1
  mov $0, %r8d
  mov $0, %r9d
  mov $0, %eax
  sub $1, %r8d
  sbb $0, %r9d
  cpuid
  jnc .Lfail
  cmp $0xffffffff, %r9d
  jne .Lfail

  # Case 12: ADD (CF=1) -> SUB (CF=0) -> SBB (5 - 0 - 0 = 5, CF=0) -> RDTSC must preserve CF=0
  mov $0xffffffff, %r8d
  add $1, %r8d
  mov $2, %r8d
  sub $1, %r8d
  mov $5, %r9d
  sbb $0, %r9d
  rdtsc
  jc .Lfail
  cmp $5, %r9d
  jne .Lfail

  # write(1, msg, 20)
  mov $1, %eax
  mov $1, %edi
  lea msg(%rip), %rsi
  mov $20, %edx
  syscall
  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.section .rodata
.balign 16
msg:
  .ascii "CARRY_ARITH_TRACK_OK"
