# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-scheduler.S \
#   -o /tmp/elf-scheduler && /tmp/elf-scheduler

.equ SYS_write, 1
.equ SYS_sched_setparam, 142
.equ SYS_sched_getparam, 143
.equ SYS_sched_setscheduler, 144
.equ SYS_sched_getscheduler, 145
.equ SYS_sched_rr_get_interval, 148
.equ SYS_exit, 60
.equ SCHED_OTHER, 0

.section .rodata
.Lsuccess:
  .ascii "SCHEDULER_OK\n"
.Lsuccess_end:

.section .text
.global _start
.type _start,@function
_start:
  # Verify the process uses SCHED_OTHER and has its required zero priority.
  mov $SYS_sched_getscheduler, %eax
  xor %edi, %edi
  syscall
  cmp $SCHED_OTHER, %rax
  jne .Lfail_policy

  mov $SYS_sched_getparam, %eax
  xor %edi, %edi
  lea .Lparam(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_getparam
  cmpl $0, .Lparam(%rip)
  jne .Lfail_priority

  # Query the 16-byte x86-64 timespec output and check nsec normalization.
  mov $SYS_sched_rr_get_interval, %eax
  xor %edi, %edi
  lea .Linterval(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_interval
  cmpq $0, .Linterval(%rip)
  jl .Lfail_interval_values
  cmpq $0, .Linterval+8(%rip)
  jl .Lfail_interval_values
  cmpq $1000000000, .Linterval+8(%rip)
  jae .Lfail_interval_values

  # Reapply the current SCHED_OTHER/priority=0 state; this must not require
  # privilege escalation and exercises the guest input wire conversion.
  mov $SYS_sched_setparam, %eax
  xor %edi, %edi
  lea .Lpriority(%rip), %rsi
  syscall
  test %rax, %rax
  jne .Lfail_setparam

  mov $SYS_sched_setscheduler, %eax
  xor %edi, %edi
  mov $SCHED_OTHER, %esi
  lea .Lpriority(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_setscheduler

  mov $SYS_write, %eax
  mov $1, %edi
  lea .Lsuccess(%rip), %rsi
  mov $(.Lsuccess_end-.Lsuccess), %edx
  syscall
  cmp $(.Lsuccess_end-.Lsuccess), %rax
  jne .Lfail_write

  mov $SYS_exit, %eax
  mov $7, %edi
  syscall
  ud2

.Lfail_policy:             mov $1, %edi; jmp .Lexit_fail
.Lfail_getparam:           mov $2, %edi; jmp .Lexit_fail
.Lfail_priority:           mov $3, %edi; jmp .Lexit_fail
.Lfail_interval:           mov $4, %edi; jmp .Lexit_fail
.Lfail_interval_values:    mov $5, %edi; jmp .Lexit_fail
.Lfail_setparam:            mov $6, %edi; jmp .Lexit_fail
.Lfail_setscheduler:        mov $7, %edi; jmp .Lexit_fail
.Lfail_write:               mov $8, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .data
.balign 8
.Lparam:
  .long 0x12345678
.Lpriority:
  .long 0
.balign 8
.Linterval:
  .quad -1
  .quad -1

.section .note.GNU-stack,"",@progbits
