// SPDX-License-Identifier: MIT

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_nice, 34
.equ SYS_getpriority, 96
.equ EPERM, 1

.section .rodata
.Lsuccess: .ascii "I386_RAW_NICE_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .text
.globl _start
.type _start,@function
_start:
  // Even an unprivileged process can raise its own niceness to the limit.
  mov $SYS_nice, %eax
  mov $0x7fffffff, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail
  call .Lpriority
  cmp $1, %eax  // Linux getpriority reports 20 - niceness.
  jne .Lfail

  mov $SYS_nice, %eax
  xor %ebx, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail

  // Lowering niceness may be allowed by the caller's limits. Require the
  // true kernel result and corresponding priority in either environment.
  mov $SYS_nice, %eax
  mov $-1, %ebx
  int $0x80
  mov $2, %edi
  test %eax, %eax
  je .Lcheck_priority
  cmp $-EPERM, %eax
  jne .Lfail
  mov $1, %edi
.Lcheck_priority:
  call .Lpriority
  cmp %edi, %eax
  jne .Lfail

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail
  xor %ebx, %ebx
  jmp .Lexit
.Lfail:
  mov $1, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.Lpriority:
  mov $SYS_getpriority, %eax
  xor %ebx, %ebx  // PRIO_PROCESS
  xor %ecx, %ecx  // Current task
  int $0x80
  ret
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
