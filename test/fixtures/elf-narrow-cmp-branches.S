# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start,@function

.macro expect jump, failure
  \jump .Lpass\@
  xorl %edi, %edi
  movl $\failure, %edi
  jmp .Lexit
.Lpass\@:
.endm

_start:
  movq .Lbyte_min(%rip), %rax
  movq .Lbyte_max(%rip), %rbx
  movq .Lbyte_min_other(%rip), %rcx

  # The equal operands differ above bit 7. The boundary pair reverses order
  # when interpreted as signed rather than unsigned.
  cmpb %cl, %al
  expect je, 1
  cmpb %bl, %al
  expect jne, 2
  cmpb %bl, %al
  expect jl, 3
  cmpb %bl, %al
  expect ja, 4
  cmpb $-1, %al
  expect jl, 5
  cmpb $0x80, %al
  expect je, 6

  clc
  cmpb %al, %bl
  expect jne, 7
  expect jc, 8

  movq .Lword_min(%rip), %rax
  movq .Lword_max(%rip), %rbx
  movq .Lword_min_other(%rip), %rcx
  cmpw %cx, %ax
  expect je, 9
  cmpw %bx, %ax
  expect jne, 10
  cmpw %bx, %ax
  expect jl, 11
  cmpw %bx, %ax
  expect ja, 12
  cmpw $-1, %ax
  expect jl, 13
  cmpw $0x8000, %ax
  expect je, 14

  stc
  cmpw %bx, %ax
  expect jne, 15
  expect jnc, 16

  movl $1, %eax
  movl $1, %edi
  leaq .Lok_message(%rip), %rsi
  movl $.Lok_length, %edx
  syscall
  cmpq $.Lok_length, %rax
  expect je, 17
  xorl %edi, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .rodata
.p2align 3
.Lbyte_min:
  .quad 0x1234567887654380
.Lbyte_max:
  .quad 0xdeadbeef0123457f
.Lbyte_min_other:
  .quad 0xcafe000000000080
.Lword_min:
  .quad 0x1234567887658000
.Lword_max:
  .quad 0xdeadbeef01237fff
.Lword_min_other:
  .quad 0xcafe000000008000
.Lok_message:
  .ascii "NARROW_CMP_BRANCHES_OK\n"
.set .Lok_length, .-.Lok_message

.section .note.GNU-stack,"",@progbits
