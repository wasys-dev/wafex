# SPDX-License-Identifier: MIT
.global _start
.text

.macro CHECK_FILD64 Control, Source, Result
  fldcw \Control(%rip)
  fildq \Source(%rip)
  fstpl result(%rip)
  movabs $\Result, %rax
  cmpq result(%rip), %rax
  jne .Lfail
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_before(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
.endm

_start:
  fninit
  stmxcsr mxcsr_before(%rip)

  # x87 conversion follows FCW even when SSE uses a different MXCSR mode.
  fldcw x87_down(%rip)
  movl mxcsr_before(%rip), %eax
  andl $~0x6000, %eax
  orl $0x4000, %eax
  movl %eax, mxcsr_up(%rip)
  ldmxcsr mxcsr_up(%rip)
  fildq positive_inexact(%rip)
  fstpl result(%rip)
  movabs $0x4340000000000000, %rax
  cmpq result(%rip), %rax
  jne .Lfail
  stmxcsr mxcsr_after(%rip)
  movl mxcsr_up(%rip), %eax
  cmpl mxcsr_after(%rip), %eax
  jne .Lfail
  ldmxcsr mxcsr_before(%rip)

  # FILD of values just beyond the binary64 integer precision follows FCW.RC.
  CHECK_FILD64 x87_nearest, positive_inexact, 0x4340000000000000
  CHECK_FILD64 x87_down, positive_inexact, 0x4340000000000000
  CHECK_FILD64 x87_up, positive_inexact, 0x4340000000000001
  CHECK_FILD64 x87_zero, positive_inexact, 0x4340000000000000

  CHECK_FILD64 x87_nearest, negative_inexact, 0xc340000000000000
  CHECK_FILD64 x87_down, negative_inexact, 0xc340000000000001
  CHECK_FILD64 x87_up, negative_inexact, 0xc340000000000000
  CHECK_FILD64 x87_zero, negative_inexact, 0xc340000000000000

  # The signed endpoints exercise the full i64 source range.
  CHECK_FILD64 x87_nearest, positive_max, 0x43e0000000000000
  CHECK_FILD64 x87_down, positive_max, 0x43dfffffffffffff
  CHECK_FILD64 x87_up, positive_max, 0x43e0000000000000
  CHECK_FILD64 x87_zero, positive_max, 0x43dfffffffffffff
  CHECK_FILD64 x87_nearest, negative_min, 0xc3e0000000000000

  xor %edi, %edi
  mov $60, %eax
  syscall

.Lfail:
  mov $1, %edi
  mov $60, %eax
  syscall

.data
.balign 16
x87_nearest:
  .word 0x037f
x87_down:
  .word 0x077f
x87_up:
  .word 0x0b7f
x87_zero:
  .word 0x0f7f
.balign 8
positive_inexact:
  .quad 9007199254740993
negative_inexact:
  .quad -9007199254740993
positive_max:
  .quad 0x7fffffffffffffff
negative_min:
  .quad 0x8000000000000000
result:
  .quad 0
mxcsr_before:
  .long 0
mxcsr_after:
  .long 0
mxcsr_up:
  .long 0

.section .note.GNU-stack,"",@progbits
