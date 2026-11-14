# SPDX-License-Identifier: MIT
.global _start
.section .text
_start:
  mov $283, %eax                # __NR_timerfd_create
  mov $1, %edi                  # CLOCK_MONOTONIC
  xor %esi, %esi                # flags
  syscall
  test %rax, %rax
  js fail_create
  mov %eax, %r12d

  # Arm a long timer, then replace it with a short timer while capturing the
  # previous setting through the guest old_value pointer.
  mov $286, %eax                # __NR_timerfd_settime
  mov %r12d, %edi
  xor %esi, %esi
  lea long_timer(%rip), %rdx
  lea old_timer(%rip), %r10
  syscall
  test %rax, %rax
  js fail_set_long

  mov $286, %eax
  mov %r12d, %edi
  xor %esi, %esi
  lea short_timer(%rip), %rdx
  lea old_timer(%rip), %r10
  syscall
  test %rax, %rax
  js fail_set_short
  mov old_timer+24(%rip), %rax  # old it_value.tv_nsec
  or old_timer+16(%rip), %rax   # old it_value.tv_sec
  jz fail_old_value

  mov $287, %eax                # __NR_timerfd_gettime
  mov %r12d, %edi
  lea current_timer(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_gettime
  mov current_timer+24(%rip), %rax
  or current_timer+16(%rip), %rax
  jz fail_current_value

  # Poll until the timer expires, then consume its 64-bit expiration count.
  mov %r12d, poll_record(%rip)
  movw $1, poll_record+4(%rip)   # POLLIN
  movw $0, poll_record+6(%rip)
  mov $7, %eax                   # __NR_poll
  lea poll_record(%rip), %rdi
  mov $1, %esi
  mov $1000, %edx
  syscall
  cmp $1, %rax
  jne fail_poll
  testw $1, poll_record+6(%rip)
  jz fail_poll_events

  xor %eax, %eax                 # __NR_read
  mov %r12d, %edi
  lea expiration_count(%rip), %rsi
  mov $8, %edx
  syscall
  cmp $8, %rax
  jne fail_read
  cmpq $0, expiration_count(%rip)
  je fail_expiration_count

  mov $287, %eax
  mov %r12d, %edi
  lea current_timer(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_gettime_after_read
  mov current_timer+24(%rip), %rax
  or current_timer+16(%rip), %rax
  jnz fail_disarmed

  mov $3, %eax                   # __NR_close
  mov %r12d, %edi
  syscall

  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_create:              mov $21, %edi; jmp .Lfail
fail_set_long:            mov $22, %edi; jmp .Lfail
fail_set_short:           mov $23, %edi; jmp .Lfail
fail_old_value:           mov $24, %edi; jmp .Lfail
fail_gettime:             mov $25, %edi; jmp .Lfail
fail_current_value:       mov $26, %edi; jmp .Lfail
fail_poll:                mov $27, %edi; jmp .Lfail
fail_poll_events:         mov $28, %edi; jmp .Lfail
fail_read:                mov $29, %edi; jmp .Lfail
fail_expiration_count:    mov $30, %edi; jmp .Lfail
fail_gettime_after_read:  mov $31, %edi; jmp .Lfail
fail_disarmed:            mov $32, %edi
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
long_timer:
  .quad 0, 0, 60, 0
short_timer:
  .quad 0, 0, 0, 20000000
success_message:
  .ascii "TIMERFD_OK\n"
success_message_end:
failure_message:
  .ascii "TIMERFD_FAIL\n"
failure_message_end:

.section .bss
.balign 8
old_timer:        .zero 32
current_timer:    .zero 32
expiration_count: .zero 8
poll_record:      .zero 8

.section .note.GNU-stack,"",@progbits
