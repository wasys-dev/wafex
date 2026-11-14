// SPDX-License-Identifier: MIT
.global _start
.text
_start:
  fldcw x87_nearest(%rip)

  fbld packed_18_digit(%rip)
  fbstp packed_18_result(%rip)
  movabs $0x3456789012345678, %rax
  cmpq packed_18_result(%rip), %rax
  jne fail
  cmpw $0x0012, packed_18_result+8(%rip)
  jne fail

  fnclex
  fbld packed_max_valid(%rip)
  fbstp packed_max_result(%rip)
  movabs $0x9999999999999999, %rax
  cmpq packed_max_result(%rip), %rax
  jne fail
  cmpw $0x0099, packed_max_result+8(%rip)
  jne fail
  fnstsw %ax
  testw $0x0001, %ax
  jne fail

  fbld packed_positive_zero(%rip)
  fbstp positive_zero_result(%rip)
  cmpq $0, positive_zero_result(%rip)
  jne fail
  cmpw $0, positive_zero_result+8(%rip)
  jne fail

  fbld packed_negative_zero(%rip)
  fbstp negative_zero_result(%rip)
  cmpq $0, negative_zero_result(%rip)
  jne fail
  cmpw $0x8000, negative_zero_result+8(%rip)
  jne fail

  fbld packed_negative_value(%rip)
  fbstp negative_value_result(%rip)
  movabs $0x0000000123456789, %rax
  cmpq negative_value_result(%rip), %rax
  jne fail
  cmpw $0x8000, negative_value_result+8(%rip)
  jne fail

  fldcw x87_nearest(%rip)
  fldt x87_positive_two_point_five(%rip)
  fbstp rounded_positive_result(%rip)
  cmpq $2, rounded_positive_result(%rip)
  jne fail
  cmpw $0, rounded_positive_result+8(%rip)
  jne fail

  fldt x87_negative_two_point_five(%rip)
  fbstp rounded_negative_result(%rip)
  cmpq $2, rounded_negative_result(%rip)
  jne fail
  cmpw $0x8000, rounded_negative_result+8(%rip)
  jne fail

  fldcw x87_round_up(%rip)
  fldt x87_positive_two_point_two_five(%rip)
  fbstp round_up_result(%rip)
  cmpq $3, round_up_result(%rip)
  jne fail
  cmpw $0, round_up_result+8(%rip)
  jne fail

  fldcw x87_round_down(%rip)
  fldt x87_negative_two_point_two_five(%rip)
  fbstp round_down_result(%rip)
  cmpq $3, round_down_result(%rip)
  jne fail
  cmpw $0x8000, round_down_result+8(%rip)
  jne fail

  fnclex
  fldt x87_one_e18(%rip)
  fbstp out_of_range_result(%rip)
  movabs $0xc000000000000000, %rax
  cmpq out_of_range_result(%rip), %rax
  jne fail
  cmpw $0xffff, out_of_range_result+8(%rip)
  jne fail
  fnstsw %ax
  testw $0x0001, %ax
  jz fail

  fnclex
  fldt x87_positive_infinity(%rip)
  fbstp infinity_result(%rip)
  movabs $0xc000000000000000, %rax
  cmpq infinity_result(%rip), %rax
  jne fail
  cmpw $0xffff, infinity_result+8(%rip)
  jne fail
  fnstsw %ax
  testw $0x0001, %ax
  jz fail

  fnclex
  fldt x87_quiet_nan(%rip)
  fbstp quiet_nan_result(%rip)
  movabs $0xc000000000000000, %rax
  cmpq quiet_nan_result(%rip), %rax
  jne fail
  cmpw $0xffff, quiet_nan_result+8(%rip)
  jne fail
  fnstsw %ax
  testw $0x0001, %ax
  jz fail

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
x87_nearest:
  .word 0x037f
x87_round_up:
  .word 0x0b7f
x87_round_down:
  .word 0x077f
x87_positive_two_point_five:
  .quad 0xa000000000000000
  .word 0x4000
x87_negative_two_point_five:
  .quad 0xa000000000000000
  .word 0xc000
x87_positive_two_point_two_five:
  .quad 0x9000000000000000
  .word 0x4000
x87_negative_two_point_two_five:
  .quad 0x9000000000000000
  .word 0xc000
x87_one_e18:
  .quad 0xde0b6b3a76400000
  .word 0x403a
x87_positive_infinity:
  .quad 0x8000000000000000
  .word 0x7fff
x87_quiet_nan:
  .quad 0xc000000000000000
  .word 0x7fff
packed_18_digit:
  .byte 0x78, 0x56, 0x34, 0x12, 0x90, 0x78, 0x56, 0x34, 0x12, 0x00
packed_max_valid:
  .fill 9, 1, 0x99
  .byte 0x00
packed_positive_zero:
  .zero 10
packed_negative_zero:
  .zero 9
  .byte 0x80
packed_negative_value:
  .byte 0x89, 0x67, 0x45, 0x23, 0x01, 0x00, 0x00, 0x00, 0x00, 0x80
packed_18_result:
  .zero 10
positive_zero_result:
  .zero 10
negative_zero_result:
  .zero 10
negative_value_result:
  .zero 10
rounded_positive_result:
  .zero 10
rounded_negative_result:
  .zero 10
round_up_result:
  .zero 10
round_down_result:
  .zero 10
packed_max_result:
  .zero 10
out_of_range_result:
  .zero 10
infinity_result:
  .zero 10
quiet_nan_result:
  .zero 10

.section .note.GNU-stack,"",@progbits
