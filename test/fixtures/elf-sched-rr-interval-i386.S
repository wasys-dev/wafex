// SPDX-License-Identifier: MIT
// Exercise i386 time32 and time64 sched_rr_get_interval output records.
// Build with: clang --target=i386-unknown-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-sched-rr-interval-i386.S \
//   -o /tmp/elf-sched-rr-interval-i386
.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_getpid, 20
.equ SYS_sched_rr_get_interval, 161
.equ SYS_sched_rr_get_interval_time64, 423
.equ EFAULT, 14
.equ ESRCH, 3

.section .data
.balign 8
interval32:
  .long 0xaaaaaaaa
  .long 0xbbbbbbbb
.balign 8
interval64:
  .quad 0xaaaaaaaaaaaaaaaa
  .quad 0xbbbbbbbbbbbbbbbb

.section .rodata
success_token:
  .ascii "SCHED_RR_INTERVAL_I386_OK\n"
.set success_token_len, .-success_token

.section .text
.global _start
.type _start,@function
_start:
  mov $SYS_getpid, %eax
  int $0x80
  test %eax, %eax
  js .Lfail
  mov %eax, %ebx
  mov $SYS_sched_rr_get_interval, %eax
  mov $interval32, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail
  cmpl $0xbbbbbbbb, interval32+4
  je .Lfail
  cmpl $0xaaaaaaaa, interval32
  je .Lfail // a successful call must write the guest timespec
  cmpl $1000000000, interval32+4
  jae .Lfail

  mov $SYS_getpid, %eax
  int $0x80
  mov %eax, %ebx
  mov $SYS_sched_rr_get_interval_time64, %eax
  mov $interval64, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail
  cmpl $0xbbbbbbbb, interval64+8
  je .Lfail
  cmpl $0xaaaaaaaa, interval64
  je .Lfail

  // With a valid task, the scheduler query succeeds before copyout faults.
  mov $SYS_getpid, %eax
  int $0x80
  mov %eax, %ebx
  mov $SYS_sched_rr_get_interval, %eax
  mov $-1, %ecx
  int $0x80
  cmp $-EFAULT, %eax
  jne .Lfail

  // Task lookup/permission errors precede output-pointer faults.
  mov $0x7fffffff, %ebx
  mov $SYS_sched_rr_get_interval, %eax
  mov $-1, %ecx
  int $0x80
  cmp $-ESRCH, %eax
  jne .Lfail

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $success_token, %ecx
  mov $success_token_len, %edx
  int $0x80
  cmp $success_token_len, %eax
  jne .Lfail
  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80

.Lfail:
  mov $SYS_exit, %eax
  mov $1, %ebx
  int $0x80
.size _start, .-_start
