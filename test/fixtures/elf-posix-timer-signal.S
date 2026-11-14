// SPDX-License-Identifier: MIT
// Exercise the x86-64 POSIX timer signal and sigtimedwait ABI through raw syscalls.

.equ SYS_write, 1
.equ SYS_exit, 60
.equ SYS_rt_sigprocmask, 14
.equ SYS_rt_sigtimedwait, 128
.equ SYS_timer_create, 222
.equ SYS_timer_settime, 223
.equ SYS_timer_gettime, 224
.equ SYS_timer_delete, 226
.equ CLOCK_MONOTONIC, 1
.equ SIG_BLOCK, 0
.equ SIG_SETMASK, 2
.equ SIGRTMIN_X86, 34
.equ SIGRTMIN_MASK, 0x0000000200000000
.equ SIGEV_SIGNAL, 0
.equ SI_TIMER, -2

.section .data
.balign 8
signal_set:
  .quad SIGRTMIN_MASK
old_signal_set:
  .quad 0
timer_id:
  .long 0
  .long 0
timer_event:
  .quad 0x123456789abcdef0
  .long SIGRTMIN_X86
  .long SIGEV_SIGNAL
  .zero 48
timer_setting:
  .quad 0, 0, 0, 100000000       // one-shot 100 ms
wait_timeout:
  .quad 5, 0
timer_current:
  .zero 32
timer_info:
  .fill 128, 1, 0xa5

.section .rodata
success_message:
  .ascii "POSIX_TIMER_SIGNAL_OK\n"
.set success_message_len, .-success_message

.section .text
.global _start
.type _start,@function
_start:
  // Block the timer signal before creating the timer so the expiration stays
  // pending until rt_sigtimedwait consumes it.
  mov $SYS_rt_sigprocmask, %eax
  mov $SIG_BLOCK, %edi
  lea signal_set(%rip), %rsi
  lea old_signal_set(%rip), %rdx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lfail_block

  mov $SYS_timer_create, %eax
  mov $CLOCK_MONOTONIC, %edi
  lea timer_event(%rip), %rsi
  lea timer_id(%rip), %rdx
  syscall
  test %rax, %rax
  js .Lfail_create

  mov $SYS_timer_settime, %eax
  mov timer_id(%rip), %edi
  xor %esi, %esi
  lea timer_setting(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js .Lfail_settime

  mov $SYS_rt_sigtimedwait, %eax
  lea signal_set(%rip), %rdi
  lea timer_info(%rip), %rsi
  lea wait_timeout(%rip), %rdx
  mov $8, %r10d
  syscall
  cmp $SIGRTMIN_X86, %rax
  jne .Lfail_wait

  cmpl $SIGRTMIN_X86, timer_info(%rip)        // si_signo
  jne .Lfail_signo
  cmpl $0, timer_info+4(%rip)                 // si_errno
  jne .Lfail_errno
  cmpl $SI_TIMER, timer_info+8(%rip)          // si_code
  jne .Lfail_code
  mov timer_id(%rip), %eax
  cmpl %eax, timer_info+16(%rip)              // si_timerid
  jne .Lfail_timerid
  cmpl $0, timer_info+20(%rip)                // si_overrun
  jne .Lfail_overrun
  movabs $0x123456789abcdef0, %rax
  cmp %rax, timer_info+24(%rip)               // si_value.sival_ptr
  jne .Lfail_value

  mov $SYS_timer_gettime, %eax
  mov timer_id(%rip), %edi
  lea timer_current(%rip), %rsi
  syscall
  test %rax, %rax
  js .Lfail_gettime
  mov timer_current(%rip), %rax
  or timer_current+8(%rip), %rax
  or timer_current+16(%rip), %rax
  or timer_current+24(%rip), %rax
  jnz .Lfail_not_expired

  mov $SYS_timer_delete, %eax
  mov timer_id(%rip), %edi
  syscall
  test %rax, %rax
  js .Lfail_delete

  // A deleted timer ID must no longer name a live kernel timer.
  mov $SYS_timer_gettime, %eax
  mov timer_id(%rip), %edi
  lea timer_current(%rip), %rsi
  syscall
  cmp $-22, %rax
  jne .Lfail_still_exists

  // Restore the original signal mask after the one-shot signal was consumed.
  mov $SYS_rt_sigprocmask, %eax
  mov $SIG_SETMASK, %edi
  lea old_signal_set(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lfail_restore

  mov $SYS_write, %eax
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_len, %edx
  syscall
  cmp $success_message_len, %rax
  jne .Lfail_write
  mov $7, %edi
  jmp .Lexit

.Lfail_block:         mov $21, %edi; jmp .Lexit
.Lfail_create:        mov $22, %edi; jmp .Lexit
.Lfail_settime:       mov $23, %edi; jmp .Lexit
.Lfail_wait:          mov $24, %edi; jmp .Lexit
.Lfail_signo:         mov $25, %edi; jmp .Lexit
.Lfail_errno:         mov $26, %edi; jmp .Lexit
.Lfail_code:          mov $27, %edi; jmp .Lexit
.Lfail_timerid:       mov $28, %edi; jmp .Lexit
.Lfail_overrun:       mov $29, %edi; jmp .Lexit
.Lfail_value:         mov $30, %edi; jmp .Lexit
.Lfail_gettime:       mov $31, %edi; jmp .Lexit
.Lfail_not_expired:   mov $32, %edi; jmp .Lexit
.Lfail_delete:        mov $33, %edi; jmp .Lexit
.Lfail_still_exists:  mov $34, %edi; jmp .Lexit
.Lfail_restore:       mov $35, %edi; jmp .Lexit
.Lfail_write:         mov $36, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
  ud2

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
