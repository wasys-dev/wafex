// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-timerfd32.S \
//     -o /tmp/elf-i386-timerfd32
// Exercises x86 timerfd set/get with the 16-byte old_itimerspec32 ABI.

.section .text
.global _start
.type _start,@function
_start:
  # timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)
  movl $322, %eax                    # __NR_timerfd_create
  movl $1, %ebx                      # CLOCK_MONOTONIC
  movl $0x80800, %ecx                # O_NONBLOCK | O_CLOEXEC
  int $0x80
  testl %eax, %eax
  js fail_create
  movl %eax, timer_fd

  # Arm a long timer and check the first old-value copyout is disarmed.
  movl $325, %eax                    # __NR_timerfd_settime
  movl timer_fd, %ebx
  xorl %ecx, %ecx                    # relative time
  movl $long_timer, %edx
  movl $old_value, %esi
  int $0x80
  testl %eax, %eax
  jne fail_set_long
  cmpl $0, old_value
  jne fail_old_zero
  cmpl $0, old_value+4
  jne fail_old_zero
  cmpl $0, old_value+8
  jne fail_old_zero
  cmpl $0, old_value+12
  jne fail_old_zero

  # Read the active timer through the 16-byte guest ABI.
  movl $326, %eax                    # __NR_timerfd_gettime
  movl timer_fd, %ebx
  movl $current_value, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_get_active
  movl current_value+8, %eax         # it_value.tv_sec
  testl %eax, %eax
  jg active_positive
  cmpl $0, %eax
  jne fail_get_active
  cmpl $0, current_value+12          # it_value.tv_nsec
  jle fail_get_active
active_positive:
  cmpl $60, current_value+8
  jg fail_get_active

  # Replace it with a short one-shot timer and verify old-value output.
  movl $325, %eax
  movl timer_fd, %ebx
  xorl %ecx, %ecx
  movl $short_timer, %edx
  movl $old_value, %esi
  int $0x80
  testl %eax, %eax
  jne fail_set_short
  movl old_value+8, %eax
  testl %eax, %eax
  jg old_positive
  cmpl $0, %eax
  jne fail_old_active
  cmpl $0, old_value+12
  jle fail_old_active
old_positive:

  # Wait for expiration before reading the nonblocking timerfd.
  movl timer_fd, %eax
  movl %eax, poll_record
  movw $1, poll_record+4            # POLLIN
  movw $0, poll_record+6
  movl $168, %eax                    # __NR_poll
  movl $poll_record, %ebx
  movl $1, %ecx
  movl $5000, %edx
  int $0x80
  cmpl $1, %eax
  jne fail_poll
  testw $1, poll_record+6
  jz fail_poll_events

  movl $3, %eax                      # __NR_read
  movl timer_fd, %ebx
  movl $expiration_count, %ecx
  movl $8, %edx
  int $0x80
  cmpl $8, %eax
  jne fail_read
  movl expiration_count, %eax
  orl expiration_count+4, %eax
  jz fail_count

  # One-shot timer is disarmed after its expiration count is consumed.
  movl $326, %eax
  movl timer_fd, %ebx
  movl $current_value, %ecx
  int $0x80
  testl %eax, %eax
  jne fail_get_disarmed
  movl current_value+8, %eax
  orl current_value+12, %eax
  jnz fail_not_disarmed

  movl $6, %eax                      # __NR_close
  movl timer_fd, %ebx
  int $0x80
  testl %eax, %eax
  jne fail_close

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

fail_create:        movl $21, %ebx; jmp fail_exit
fail_set_long:      movl $22, %ebx; jmp fail_exit
fail_old_zero:      movl $23, %ebx; jmp fail_exit
fail_get_active:    movl $24, %ebx; jmp fail_exit
fail_set_short:     movl $25, %ebx; jmp fail_exit
fail_old_active:    movl $26, %ebx; jmp fail_exit
fail_poll:          movl $27, %ebx; jmp fail_exit
fail_poll_events:   movl $28, %ebx; jmp fail_exit
fail_read:          movl $29, %ebx; jmp fail_exit
fail_count:         movl $30, %ebx; jmp fail_exit
fail_get_disarmed:  movl $31, %ebx; jmp fail_exit
fail_not_disarmed:  movl $32, %ebx; jmp fail_exit
fail_close:         movl $33, %ebx; jmp fail_exit
fail:
  movl $1, %ebx
fail_exit:
  movl $1, %eax                      # __NR_exit
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
.balign 4
long_timer:
  .long 0, 0                         # it_interval: sec, nsec
  .long 60, 0                        # it_value: sec, nsec
short_timer:
  .long 0, 0
  .long 0, 50000000                  # 50ms
success:
  .ascii "TIMERFD32_OK\n"
.set success_len, .-success

.section .bss
.balign 4
timer_fd:
  .long 0
old_value:
  .zero 16
current_value:
  .zero 16
poll_record:
  .zero 8
expiration_count:
  .zero 8

.section .note.GNU-stack,"",@progbits
