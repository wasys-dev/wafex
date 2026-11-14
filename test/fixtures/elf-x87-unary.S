# SPDX-License-Identifier: MIT
.global _start
.text
_start:
  fldcw x87_control_word(%rip)

  fldt x87_four(%rip)
  fsqrt
  fstpt sqrt_result(%rip)
  movabs $0x8000000000000000, %rax
  cmp sqrt_result(%rip), %rax
  jne fail
  cmpw $0x4000, sqrt_result+8(%rip)
  jne fail

  fldt x87_positive_two_point_five(%rip)
  frndint
  fstpt positive_round_result(%rip)
  movabs $0x8000000000000000, %rax
  cmp positive_round_result(%rip), %rax
  jne fail
  cmpw $0x4000, positive_round_result+8(%rip)
  jne fail

  fldt x87_negative_two_point_five(%rip)
  frndint
  fstpt negative_round_result(%rip)
  movabs $0x8000000000000000, %rax
  cmp negative_round_result(%rip), %rax
  jne fail
  cmpw $0xc000, negative_round_result+8(%rip)
  jne fail

  xor %edi, %edi
  jmp done
fail:
  mov $1, %edi
done:
  mov $60, %eax
  syscall

.data
.balign 16
x87_control_word:
  .word 0x037f
x87_four:
  .quad 0x8000000000000000
  .word 0x4001
x87_positive_two_point_five:
  .quad 0xa000000000000000
  .word 0x4000
x87_negative_two_point_five:
  .quad 0xa000000000000000
  .word 0xc000
sqrt_result:
  .zero 10
positive_round_result:
  .zero 10
negative_round_result:
  .zero 10

.section .note.GNU-stack,"",@progbits
