# SPDX-License-Identifier: MIT
# Build with: clang --target=i386-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-sleep32-guest-output.S \
#   -o /tmp/elf-i386-sleep32-guest-output
# Checks time32 nanosleep and clock_nanosleep guest-pointer handling without
# relying on signal delivery: successful calls must not read or write rem, and
# invalid requests must leave it untouched.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_nanosleep, 162
.equ SYS_clock_nanosleep, 267
.equ TIMER_ABSTIME, 1

.section .rodata
.Lsuccess:
  .ascii "I386_SLEEP32_OK\n"

.section .bss
.align 4
.Lrequest:
  .skip 8
.Lremaining:
  .skip 8

.section .text
.globl _start
.type _start,@function
_start:
  # nanosleep 1 ms with an invalid rem pointer; success must not access rem.
  movl $0, .Lrequest
  movl $1000000, .Lrequest+4
  mov $SYS_nanosleep, %eax
  mov $.Lrequest, %ebx
  mov $0xdeadbeef, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_nanosleep_success

  # Invalid nanoseconds return -EINVAL without writing rem.
  movl $0, .Lrequest
  movl $1000000000, .Lrequest+4
  movl $0x12345678, .Lremaining
  movl $0x76543210, .Lremaining+4
  mov $SYS_nanosleep, %eax
  mov $.Lrequest, %ebx
  mov $.Lremaining, %ecx
  int $0x80
  cmp $-22, %eax
  jne .Lfail_nanosleep_invalid
  cmpl $0x12345678, .Lremaining
  jne .Lfail_nanosleep_rem
  cmpl $0x76543210, .Lremaining+4
  jne .Lfail_nanosleep_rem

  # clock_nanosleep relative 1 ms with an invalid rem pointer must also succeed.
  movl $0, .Lrequest
  movl $1000000, .Lrequest+4
  mov $SYS_clock_nanosleep, %eax
  mov $1, %ebx                    # CLOCK_MONOTONIC
  xor %ecx, %ecx                  # relative
  mov $.Lrequest, %edx
  mov $0xdeadbeef, %esi
  int $0x80
  test %eax, %eax
  jne .Lfail_clock_relative

  # A past absolute deadline succeeds and ignores the rem pointer.
  movl $0, .Lrequest
  movl $0, .Lrequest+4
  mov $SYS_clock_nanosleep, %eax
  mov $1, %ebx
  mov $TIMER_ABSTIME, %ecx
  mov $.Lrequest, %edx
  mov $0xdeadbeef, %esi
  int $0x80
  test %eax, %eax
  jne .Lfail_clock_absolute

  # Invalid relative request returns -EINVAL and preserves rem.
  movl $0, .Lrequest
  movl $1000000000, .Lrequest+4
  movl $0x89abcdef, .Lremaining
  movl $0x01234567, .Lremaining+4
  mov $SYS_clock_nanosleep, %eax
  mov $1, %ebx
  xor %ecx, %ecx
  mov $.Lrequest, %edx
  mov $.Lremaining, %esi
  int $0x80
  cmp $-22, %eax
  jne .Lfail_clock_invalid
  cmpl $0x89abcdef, .Lremaining
  jne .Lfail_clock_rem
  cmpl $0x01234567, .Lremaining+4
  jne .Lfail_clock_rem

  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $16, %edx
  int $0x80
  cmp $16, %eax
  jne .Lfail_write
  mov $7, %ebx
  jmp .Lexit

.Lfail_nanosleep_success: mov $11, %ebx; jmp .Lexit
.Lfail_nanosleep_invalid: mov $12, %ebx; jmp .Lexit
.Lfail_nanosleep_rem:     mov $13, %ebx; jmp .Lexit
.Lfail_clock_relative:    mov $14, %ebx; jmp .Lexit
.Lfail_clock_absolute:    mov $15, %ebx; jmp .Lexit
.Lfail_clock_invalid:     mov $16, %ebx; jmp .Lexit
.Lfail_clock_rem:         mov $17, %ebx; jmp .Lexit
.Lfail_write:             mov $18, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
