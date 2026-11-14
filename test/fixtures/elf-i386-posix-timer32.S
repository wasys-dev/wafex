// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-posix-timer32.S \
//     -o /tmp/elf-i386-posix-timer32
// Exercises i386 sigevent (64 bytes) and old_itimerspec (16 bytes) layouts.

.section .text
.global _start
.type _start,@function
_start:
  # timer_create(CLOCK_MONOTONIC, SIGEV_NONE, &timer_id)
  movl $259, %eax                    # __NR_timer_create
  movl $1, %ebx                      # CLOCK_MONOTONIC
  movl $sigevent_none, %ecx
  movl $timer_id, %edx
  int $0x80
  testl %eax, %eax
  jne fail_create

  # Arm a one-shot timer five seconds out; old value must be zero.
  movl $260, %eax                    # __NR_timer_settime
  movl timer_id, %ebx
  xorl %ecx, %ecx                    # relative time
  movl $setting, %edx
  movl $old_value, %esi
  int $0x80
  testl %eax, %eax
  jne fail_settime
  cmpl $0, old_value
  jne fail_old_value
  cmpl $0, old_value+4
  jne fail_old_value
  cmpl $0, old_value+8
  jne fail_old_value
  cmpl $0, old_value+12
  jne fail_old_value

  # The queried record has two 32-bit timespecs.
  movl $261, %eax                    # __NR_timer_gettime
  movl timer_id, %ebx
  movl $current_value, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_gettime
  movl current_value+8, %eax         # it_value.tv_sec
  testl %eax, %eax
  jg current_is_positive
  cmpl $0, %eax
  jne fail_gettime
  cmpl $0, current_value+12          # it_value.tv_nsec
  jle fail_gettime
current_is_positive:
  cmpl $5, current_value+8
  jg fail_gettime

  movl $262, %eax                    # __NR_timer_getoverrun
  movl timer_id, %ebx
  int $0x80
  testl %eax, %eax
  js fail_getoverrun
  testl %eax, %eax
  jne fail_getoverrun

  # Disarm and verify settime returned the prior active value.
  movl $260, %eax
  movl timer_id, %ebx
  xorl %ecx, %ecx
  movl $disarmed, %edx
  movl $old_value, %esi
  int $0x80
  testl %eax, %eax
  jne fail_disarm
  movl old_value+8, %eax
  testl %eax, %eax
  jg disarm_has_old_value
  cmpl $0, %eax
  jne fail_disarm
  cmpl $0, old_value+12
  jle fail_disarm
disarm_has_old_value:

  movl $263, %eax                    # __NR_timer_delete
  movl timer_id, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_delete

  # A NULL sigevent selects Linux's default SIGALRM notification. Delete this
  # timer immediately so the fixture never delivers a signal.
  movl $259, %eax
  movl $1, %ebx
  xorl %ecx, %ecx
  movl $default_timer_id, %edx
  int $0x80
  testl %eax, %eax
  jne fail_default_create
  movl $263, %eax
  movl default_timer_id, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_default_delete

  movl $4, %eax                      # __NR_write
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne fail
  movl $1, %eax                      # __NR_exit
  movl $7, %ebx
  int $0x80

fail_create:         movl $21, %ebx; jmp fail_exit
fail_settime:        movl $22, %ebx; jmp fail_exit
fail_old_value:      movl $23, %ebx; jmp fail_exit
fail_gettime:        movl $24, %ebx; jmp fail_exit
fail_getoverrun:     movl $25, %ebx; jmp fail_exit
fail_disarm:         movl $26, %ebx; jmp fail_exit
fail_delete:         movl $27, %ebx; jmp fail_exit
fail_default_create: movl $28, %ebx; jmp fail_exit
fail_default_delete: movl $29, %ebx; jmp fail_exit
fail:
  movl $1, %ebx
fail_exit:
  movl $1, %eax                      # __NR_exit
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
.balign 4
sigevent_none:
  .long 0                            # opaque sigval32
  .long 0                            # sigev_signo
  .long 1                            # SIGEV_NONE
  .zero 52                           # sigev_notify union/padding
setting:
  .long 0, 0                         # it_interval: sec, nsec
  .long 5, 0                         # it_value: sec, nsec
disarmed:
  .zero 16
success:
  .ascii "POSIX_TIMER32_OK\n"
.set success_len, .-success

.section .bss
.balign 4
timer_id:
  .long 0
default_timer_id:
  .long 0
old_value:
  .zero 16
current_value:
  .zero 16

.section .note.GNU-stack,"",@progbits
