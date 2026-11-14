# SPDX-License-Identifier: MIT
# Build with: clang --target=i386-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-time32-guest-output.S \
#   -o /tmp/elf-i386-time32-guest-output
# Exercises the time32 guest output layouts for time, gettimeofday,
# clock_gettime, and clock_getres, including optional null outputs.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_time, 13
.equ SYS_gettimeofday, 78
.equ SYS_clock_gettime, 265
.equ SYS_clock_getres, 266

.section .rodata
.Lsuccess:
  .ascii "I386_TIME32_OK\n"

.section .bss
.align 4
.Ltimespec:
  .skip 8
.Lresolution:
  .skip 8
.Ltimeval:
  .skip 8
.Ltimezone:
  .skip 8
.Ltime32:
  .skip 4

.section .text
.globl _start
.type _start,@function
_start:
  # clock_gettime(CLOCK_MONOTONIC, timespec32*).
  mov $SYS_clock_gettime, %eax
  mov $1, %ebx
  mov $.Ltimespec, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_clock_gettime
  cmpl $0, .Ltimespec
  jl .Lfail_clock_gettime_value
  cmpl $1000000000, .Ltimespec+4
  jae .Lfail_clock_gettime_value

  mov $SYS_clock_gettime, %eax
  mov $1, %ebx
  xor %ecx, %ecx
  int $0x80
  cmp $-14, %eax
  jne .Lfail_clock_gettime_null

  # clock_getres checks the clock even when the optional output is null.
  mov $SYS_clock_getres, %eax
  mov $1, %ebx
  mov $.Lresolution, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_clock_getres
  cmpl $0, .Lresolution
  jl .Lfail_clock_getres_value
  cmpl $1000000000, .Lresolution+4
  jae .Lfail_clock_getres_value

  mov $SYS_clock_getres, %eax
  mov $1, %ebx
  xor %ecx, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_clock_getres_null

  mov $SYS_clock_getres, %eax
  mov $0x7fffffff, %ebx
  xor %ecx, %ecx
  int $0x80
  cmp $-22, %eax
  jne .Lfail_clock_id_order

  movl $0x12345678, .Lresolution
  movl $0x76543210, .Lresolution+4
  mov $SYS_clock_getres, %eax
  mov $0x7fffffff, %ebx
  mov $.Lresolution, %ecx
  int $0x80
  cmp $-22, %eax
  jne .Lfail_clock_id_order
  cmpl $0x12345678, .Lresolution
  jne .Lfail_clock_error_written
  cmpl $0x76543210, .Lresolution+4
  jne .Lfail_clock_error_written

  # gettimeofday copies timeval32 and the 8-byte timezone independently.
  mov $SYS_gettimeofday, %eax
  mov $.Ltimeval, %ebx
  mov $.Ltimezone, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_gettimeofday
  cmpl $0, .Ltimeval
  jl .Lfail_gettimeofday_value
  cmpl $1000000, .Ltimeval+4
  jae .Lfail_gettimeofday_value

  mov $SYS_gettimeofday, %eax
  xor %ebx, %ebx
  mov $.Ltimezone, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_gettimeofday_null_tv

  mov $SYS_gettimeofday, %eax
  mov $.Ltimeval, %ebx
  xor %ecx, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_gettimeofday_null_tz

  # time() returns the same low 32-bit value that it optionally stores.
  mov $SYS_time, %eax
  mov $.Ltime32, %ebx
  int $0x80
  test %eax, %eax
  js .Lfail_time
  cmp .Ltime32, %eax
  jne .Lfail_time_output

  mov $SYS_time, %eax
  xor %ebx, %ebx
  int $0x80
  test %eax, %eax
  js .Lfail_time_null

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $15, %edx
  int $0x80
  cmp $15, %eax
  jne .Lfail_write
  mov $7, %ebx
  jmp .Lexit

.Lfail_clock_gettime:         mov $11, %ebx; jmp .Lexit
.Lfail_clock_gettime_value:   mov $12, %ebx; jmp .Lexit
.Lfail_clock_gettime_null:    mov $25, %ebx; jmp .Lexit
.Lfail_clock_getres:          mov $13, %ebx; jmp .Lexit
.Lfail_clock_getres_value:    mov $14, %ebx; jmp .Lexit
.Lfail_clock_getres_null:     mov $15, %ebx; jmp .Lexit
.Lfail_clock_id_order:        mov $16, %ebx; jmp .Lexit
.Lfail_clock_error_written:   mov $26, %ebx; jmp .Lexit
.Lfail_gettimeofday:          mov $17, %ebx; jmp .Lexit
.Lfail_gettimeofday_value:    mov $18, %ebx; jmp .Lexit
.Lfail_gettimeofday_null_tv:  mov $19, %ebx; jmp .Lexit
.Lfail_gettimeofday_null_tz:  mov $20, %ebx; jmp .Lexit
.Lfail_time:                  mov $21, %ebx; jmp .Lexit
.Lfail_time_output:           mov $22, %ebx; jmp .Lexit
.Lfail_time_null:             mov $23, %ebx; jmp .Lexit
.Lfail_write:                 mov $24, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
