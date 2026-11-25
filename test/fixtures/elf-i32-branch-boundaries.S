# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start,@function

.macro expect jump, failure
  \jump .Lpass\@
  movl $\failure, %edi
  jmp .Lexit
.Lpass\@:
.endm

_start:
  movq .Lmin(%rip), %rax
  movq .Lmax(%rip), %rbx
  movq .Lsame_min(%rip), %rcx

  # Each comparison sees only the low dword, despite different high dwords.
  cmpl %ecx, %eax
  expect je, 1
  cmpl %ebx, %eax
  expect jne, 2
  cmpl %ebx, %eax
  expect jl, 3
  cmpl %eax, %ebx
  expect jg, 4
  cmpl %ecx, %eax
  expect jge, 5
  cmpl %ecx, %eax
  expect jle, 6
  cmpl %ebx, %eax
  expect ja, 7
  cmpl %eax, %ebx
  expect jb, 8
  cmpl %ecx, %eax
  expect jae, 9
  cmpl %ecx, %eax
  expect jbe, 10

  # Subtraction wraps in the low dword before checking sign and overflow.
  cmpl %ebx, %eax
  expect jo, 11
  cmpl %ebx, %eax
  expect jns, 12
  cmpl %eax, %ebx
  expect jo, 13
  cmpl %eax, %ebx
  expect js, 14
  cmpl %ecx, %eax
  expect jno, 15
  cmpl %ecx, %eax
  expect jns, 16

  testl $0x80000000, %eax
  expect jnz, 17
  testl $0x80000000, %ebx
  expect jz, 18

  # The same values still distinguish the full-width comparison path.
  cmpq %rcx, %rax
  expect jne, 19
  cmpq %rbx, %rax
  expect jg, 20

  movl $1, %eax
  movl $1, %edi
  leaq .Lok_message(%rip), %rsi
  movl $.Lok_length, %edx
  syscall
  cmpl $.Lok_length, %eax
  expect je, 21
  xorl %edi, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .rodata
.p2align 3
.Lmin:
  .quad 0x1234567880000000
.Lmax:
  .quad 0xdeadbeef7fffffff
.Lsame_min:
  .quad 0xcafe000080000000
.Lok_message:
  .ascii "I32_BRANCH_BOUNDARIES_OK\n"
.set .Lok_length, .-.Lok_message
