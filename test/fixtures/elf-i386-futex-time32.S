# SPDX-License-Identifier: MIT
# i386 futex ABI exercise for guest-address and time32 adaptation.

.section .text
.globl _start
.type _start,@function
_start:
  # A mismatched FUTEX_WAIT value must return -EAGAIN without sleeping.
  movl $240, %eax               # futex
  movl $word_mismatch, %ebx
  movl $0x80, %ecx              # FUTEX_WAIT | FUTEX_PRIVATE_FLAG
  xorl %edx, %edx               # expected = 0; memory contains 1
  xorl %esi, %esi               # no timeout
  xorl %edi, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-11, %eax               # -EAGAIN
  jne .Lfail_compare

  # A zero-valued wait with a short time32 timeout must expire.
  movl $240, %eax
  movl $word_zero, %ebx
  movl $0x80, %ecx
  xorl %edx, %edx
  movl $timeout32, %esi
  xorl %edi, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-110, %eax              # -ETIMEDOUT
  jne .Lfail_timeout32

  # Exercise the ordinary wake path and the requeue argument path without
  # introducing a second guest thread into this ABI fixture.
  movl $240, %eax
  movl $word_zero, %ebx
  movl $0x81, %ecx              # FUTEX_WAKE | FUTEX_PRIVATE_FLAG
  movl $1, %edx
  xorl %esi, %esi
  xorl %edi, %edi
  xorl %ebp, %ebp
  int $0x80
  testl %eax, %eax
  jne .Lfail_wake

  movl $240, %eax
  movl $word_zero, %ebx
  movl $0x83, %ecx              # FUTEX_REQUEUE | FUTEX_PRIVATE_FLAG
  xorl %edx, %edx               # wake count
  xorl %esi, %esi               # requeue count (fourth argument is scalar)
  movl $word_other, %edi        # uaddr2
  xorl %ebp, %ebp               # val3
  int $0x80
  testl %eax, %eax
  jne .Lfail_requeue

  # The direct futex_time64 route uses a 16-byte timespec.
  movl $422, %eax               # futex_time64
  movl $word_zero, %ebx
  movl $0x80, %ecx
  xorl %edx, %edx
  movl $timeout64, %esi
  xorl %edi, %edi
  xorl %ebp, %ebp
  int $0x80
  cmpl $-110, %eax              # -ETIMEDOUT
  jne .Lfail_timeout64

  movl $4, %eax                 # write(1, success, success_len)
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  movl $1, %eax                 # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_compare:
  movl $11, %ebx
  jmp .Lexit_failure
.Lfail_timeout32:
  movl $12, %ebx
  jmp .Lexit_failure
.Lfail_wake:
  movl $13, %ebx
  jmp .Lexit_failure
.Lfail_requeue:
  movl $14, %ebx
  jmp .Lexit_failure
.Lfail_timeout64:
  movl $15, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .rodata
success:
  .ascii "FUTEX32_OK\n"
.set success_len, . - success

.section .data
.align 4
word_mismatch:
  .long 1
word_zero:
  .long 0
word_other:
  .long 0
timeout32:
  .long 0, 1000
timeout64:
  .quad 0, 1000

.section .note.GNU-stack,"",@progbits
