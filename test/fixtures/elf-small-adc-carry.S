# SPDX-License-Identifier: MIT
# Exercise 8/16-bit ADC carry-in selection and result carry/overflow.
# Build natively with:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none test/fixtures/elf-small-adc-carry.S \
#   -o /tmp/elf-small-adc-carry

.macro CHECK8 initial, carry, immediate, expected, expected_cf, expected_of, code
  movb $\initial, %al
  .if \carry
    stc
  .else
    clc
  .endif
  adcb $\immediate, %al
  setc %dl
  seto %cl
  cmpb $\expected, %al
  jne .Lcheck8_fail\@
  cmpb $\expected_cf, %dl
  jne .Lcheck8_fail\@
  cmpb $\expected_of, %cl
  jne .Lcheck8_fail\@
  jmp .Lcheck8_done\@
.Lcheck8_fail\@:
  movl $\code, %edi
  jmp .Lexit
.Lcheck8_done\@:
.endm

.macro CHECK16 initial, carry, immediate, expected, expected_cf, expected_of, code
  movw $\initial, %ax
  .if \carry
    stc
  .else
    clc
  .endif
  adcw $\immediate, %ax
  setc %dl
  seto %cl
  cmpw $\expected, %ax
  jne .Lcheck16_fail\@
  cmpb $\expected_cf, %dl
  jne .Lcheck16_fail\@
  cmpb $\expected_of, %cl
  jne .Lcheck16_fail\@
  jmp .Lcheck16_done\@
.Lcheck16_fail\@:
  movl $\code, %edi
  jmp .Lexit
.Lcheck16_done\@:
.endm

.section .text
.global _start
.type _start,@function
_start:
  CHECK8 0x12, 0, 0, 0x12, 0, 0, 1
  CHECK8 0x12, 1, 0, 0x13, 0, 0, 2
  CHECK8 0x00, 1, 0xff, 0x00, 1, 0, 3
  CHECK8 0x7f, 1, 0x00, 0x80, 0, 1, 4

  CHECK16 0x1234, 0, 0, 0x1234, 0, 0, 5
  CHECK16 0x1234, 1, 0, 0x1235, 0, 0, 6
  CHECK16 0x0000, 1, 0xffff, 0x0000, 1, 0, 7
  CHECK16 0x7fff, 1, 0x0000, 0x8000, 0, 1, 8

  xor %edi, %edi
.Lexit:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
