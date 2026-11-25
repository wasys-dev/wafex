# SPDX-License-Identifier: MIT
.section .text
.global _start
.type _start,@function

.macro check_status expected
  fnstsw %ax
  # C0/C2/C3 are undefined. Check TOP, C1 and the exception status bits.
  andl $0xbaff, %eax
  cmpl $\expected, %eax
  jne .Lexit
.endm

.macro check_guards width
  cmpl $0x12345678, .Lresult\width-4(%rip)
  jne .Lexit
  cmpl $0x87654321, .Lresult\width+\width/8(%rip)
  jne .Lexit
.endm

_start:
  # FIST m16 rounds +1.5 to +2 under nearest-even, leaving ST(0) on the stack.
  movl $1, %edi
  fninit
  fldt .Lone_and_half(%rip)
  fists .Lresult16(%rip)
  cmpw $2, .Lresult16(%rip)
  jne .Lexit
  check_guards 16
  check_status 0x3a20
  fstpt .Lobserved(%rip)
  movabsq $0xc000000000000000, %rax
  cmpq %rax, .Lobserved(%rip)
  jne .Lexit
  cmpw $0x3fff, .Lobserved+8(%rip)
  jne .Lexit

  # FISTP m64 accepts the exact signed minimum and pops without raising IE.
  movl $2, %edi
  fninit
  fldt .Lsigned_min(%rip)
  fistpq .Lresult64(%rip)
  movabsq $0x8000000000000000, %rax
  cmpq %rax, .Lresult64(%rip)
  jne .Lexit
  check_guards 64
  check_status 0x0000

  # FISTTP m32 truncates even when x87 is set to round toward positive infinity.
  movl $3, %edi
  fninit
  fldcw .Lround_up(%rip)
  fldt .Lone_and_half(%rip)
  fisttpl .Lresult32(%rip)
  cmpl $1, .Lresult32(%rip)
  jne .Lexit
  check_guards 32
  check_status 0x0020
  fnstcw .Lobserved(%rip)
  cmpw $0x0b7f, .Lobserved(%rip)
  jne .Lexit

  # A masked empty-source FISTP m16 stores indefinite and advances TOP.
  movl $4, %edi
  fninit
  fistps .Lresult16(%rip)
  cmpw $0x8000, .Lresult16(%rip)
  jne .Lexit
  check_guards 16
  check_status 0x0841

  xorl %edi, %edi
.Lexit:
  movl $60, %eax
  syscall
  ud2
.size _start, .-_start

.section .rodata
.balign 8
.Lone_and_half:
  .quad 0xc000000000000000
  .short 0x3fff
.Lsigned_min:
  .quad 0x8000000000000000
  .short 0xc03e
.Lround_up:
  .short 0x0b7f

.section .data
.balign 8
  .long 0x12345678
.Lresult16:
  .short 0xa5a5
  .long 0x87654321
.balign 8
  .long 0x12345678
.Lresult32:
  .long 0xa5a5a5a5
  .long 0x87654321
.balign 8
  .long 0x12345678
.Lresult64:
  .quad 0xa5a5a5a5a5a5a5a5
  .long 0x87654321

.section .bss
.balign 16
.Lobserved:
  .skip 10

.section .note.GNU-stack,"",@progbits
