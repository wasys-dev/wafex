# SPDX-License-Identifier: MIT
# Native x86-64 oracle for carry-flag (CF) polarity after ADD, SUB, AND, TEST
# sequences corresponding to cold-edge flag replay and lazy CarryInvert normalization.
.global _start
.text

.balign 16
_start:
  # Case 1: ADD with carry-out (0xffffffff + 1 -> CF=1)
  mov $0xffffffff, %eax
  add $1, %eax
  jnc .Lfail

  # Case 2: ADD without carry-out (0x10 + 0x20 -> CF=0)
  mov $0x10, %eax
  add $0x20, %eax
  jc .Lfail

  # Case 3: SUB with borrow (1 - 2 -> CF=1)
  mov $1, %eax
  sub $2, %eax
  jnc .Lfail

  # Case 4: SUB without borrow (5 - 2 -> CF=0)
  mov $5, %eax
  sub $2, %eax
  jc .Lfail

  # Case 5: AND always clears CF (CF=0) even if prior CF=1
  stc
  mov $0xff, %eax
  and $0x0f, %eax
  jc .Lfail

  # Case 6: TEST always clears CF (CF=0) even if prior CF=1
  stc
  mov $0x80000000, %eax
  test %eax, %eax
  jc .Lfail
  jns .Lfail

  # Case 7: ADD CF=1 preserved into ADC
  mov $0xffffffff, %eax
  add $1, %eax
  mov $0, %ebx
  adc $0, %ebx
  cmp $1, %ebx
  jne .Lfail

  # Case 8: TEST CF=0 preserved into ADC
  stc
  mov $7, %eax
  test %eax, %eax
  mov $0, %ebx
  adc $0, %ebx
  cmp $0, %ebx
  jne .Lfail

  # write(1, msg, 24)
  mov $1, %eax
  mov $1, %edi
  lea msg(%rip), %rsi
  mov $24, %edx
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
  .ascii "REPLAY_CARRY_POLARITY_OK"
