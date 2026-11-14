// SPDX-License-Identifier: MIT
// Build with:
//   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
//     -Wl,-e,_start test/fixtures/elf-i386-interval-timer32.S \
//     -o /tmp/elf-i386-interval-timer32
// Exercises the 16-byte i386 itimerval layout through getitimer/setitimer.

.section .text
.global _start
.type _start,@function
_start:
  # Read the initial ITIMER_VIRTUAL state.
  movl $105, %eax                    # __NR_getitimer
  movl $1, %ebx                      # ITIMER_VIRTUAL
  movl $timer_state, %ecx
  int $0x80
  testl %eax, %eax
  jne fail

  # A fresh process has no virtual timer armed.
  cmpl $0, timer_state
  jne fail
  cmpl $0, timer_state+4
  jne fail
  cmpl $0, timer_state+8
  jne fail
  cmpl $0, timer_state+12
  jne fail

  # Arm a short virtual timer and capture its old state.
  movl $104, %eax                    # __NR_setitimer
  movl $1, %ebx                      # ITIMER_VIRTUAL
  movl $timer_new, %ecx
  movl $timer_old, %edx
  int $0x80
  testl %eax, %eax
  jne fail
  cmpl $0, timer_old
  jne fail
  cmpl $0, timer_old+4
  jne fail
  cmpl $0, timer_old+8
  jne fail
  cmpl $0, timer_old+12
  jne fail

  # Query the armed timer. The guest record uses 32-bit seconds/useconds.
  movl $105, %eax
  movl $1, %ebx
  movl $timer_state, %ecx
  int $0x80
  testl %eax, %eax
  jne fail
  movl timer_state+8, %eax
  testl %eax, %eax
  jg value_is_positive
  cmpl $0, %eax
  jne fail
  cmpl $0, timer_state+12
  jle fail
value_is_positive:
  cmpl $5, timer_state+8
  jg fail

  # Disarm it and verify the old-value copyout contains a live timer.
  movl $104, %eax
  movl $1, %ebx
  movl $timer_zero, %ecx
  movl $timer_old, %edx
  int $0x80
  testl %eax, %eax
  jne fail
  movl timer_old+8, %eax
  testl %eax, %eax
  jg disarm_ok
  cmpl $0, %eax
  jne fail
  cmpl $0, timer_old+12
  jle fail
disarm_ok:

  # Confirm the timer is disabled.
  movl $105, %eax
  movl $1, %ebx
  movl $timer_state, %ecx
  int $0x80
  testl %eax, %eax
  jne fail
  cmpl $0, timer_state+8
  jne fail
  cmpl $0, timer_state+12
  jne fail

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

fail:
  movl $1, %eax
  movl $1, %ebx
  int $0x80

.section .rodata
success:
  .ascii "ITIMER32_OK\n"
.set success_len, .-success

.section .bss
.balign 4
timer_state:
  .zero 16
timer_old:
  .zero 16
timer_zero:
  .zero 16

.section .data
.balign 4
timer_new:
  .long 0, 0                         # it_interval: sec, usec
  .long 5, 250000                    # it_value: sec, usec
