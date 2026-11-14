# SPDX-License-Identifier: MIT
.global _start
.section .text
_start:
  # x86-64 sigevent64: sigval, signo, notify, then the kernel notify union.
  mov $222, %eax                # __NR_timer_create
  mov $1, %edi                  # CLOCK_MONOTONIC
  lea sigevent_none(%rip), %rsi
  lea timer_id(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_create

  mov $223, %eax                # __NR_timer_settime
  mov timer_id(%rip), %edi
  xor %esi, %esi                 # relative time
  lea timer_setting(%rip), %rdx
  xor %r10d, %r10d               # old_value = NULL
  syscall
  test %rax, %rax
  js fail_settime

  mov $35, %eax                  # __NR_nanosleep
  lea sleep_time(%rip), %rdi
  xor %esi, %esi                 # rem = NULL
  syscall
  test %rax, %rax
  js fail_sleep

  mov $224, %eax                # __NR_timer_gettime
  mov timer_id(%rip), %edi
  lea timer_current(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_gettime
  mov timer_current+16(%rip), %rax
  or timer_current+24(%rip), %rax
  jnz fail_not_expired

  mov $225, %eax                # __NR_timer_getoverrun
  mov timer_id(%rip), %edi
  syscall
  test %rax, %rax
  js fail_getoverrun
  test %eax, %eax
  jne fail_overrun

  mov $226, %eax                # __NR_timer_delete
  mov timer_id(%rip), %edi
  syscall
  test %rax, %rax
  js fail_delete

  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_create:      mov $21, %edi; jmp .Lfail
fail_settime:     mov $22, %edi; jmp .Lfail
fail_sleep:       mov $23, %edi; jmp .Lfail
fail_gettime:     mov $24, %edi; jmp .Lfail
fail_not_expired: mov $25, %edi; jmp .Lfail
fail_getoverrun:  mov $26, %edi; jmp .Lfail
fail_overrun:     mov $27, %edi; jmp .Lfail
fail_delete:      mov $28, %edi
.Lfail:
  mov %edi, %r13d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r13d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
.p2align 3
sigevent_none:
  .quad 0                       # opaque sigval bits
  .long 0                       # sigev_signo
  .long 1                       # SIGEV_NONE
  .zero 48
timer_setting:
  .quad 0, 0, 0, 20000000       # interval={0,0}, value={0,20ms}
sleep_time:
  .quad 0, 50000000             # wait 50ms for the one-shot timer
success_message:
  .ascii "POSIX_TIMER_OK\n"
success_message_end:
failure_message:
  .ascii "POSIX_TIMER_FAIL\n"
failure_message_end:

.section .bss
.balign 8
timer_id:      .long 0
timer_current: .zero 32

.section .note.GNU-stack,"",@progbits
