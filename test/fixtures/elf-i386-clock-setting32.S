# SPDX-License-Identifier: MIT
# Build with: as --32 test/fixtures/elf-i386-clock-setting32.S -o /tmp/elf-i386-clock-setting32.o
#            ld -m elf_i386 -static --build-id=none -e _start -o /tmp/elf-i386-clock-setting32 /tmp/elf-i386-clock-setting32.o
# Error-only checks for the old i386 clock-setting ABI. This fixture never
# invokes a successful clock_settime/settimeofday operation.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_settimeofday, 79
.equ SYS_clock_settime, 264
.equ CLOCK_REALTIME, 0

.section .rodata
.Lsuccess:
  .ascii "I386_CLOCK_SETTING32_ERRORS_OK\n"
.Lsuccess_end:

.section .data
.balign 4
.Lvalid_timeval:
  .long 0
  .long 0
.Linvalid_timeval:
  .long 0
  .long 1000000
.Ltimezone:
  .long 0
  .long 0

.section .text
.globl _start
.type _start,@function
_start:
  # clock_settime validates the clock ID before dereferencing timespec.
  movl $SYS_clock_settime, %eax
  movl $0x7fffffff, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-22, %eax                # -EINVAL, not -EFAULT
  jne .Lfail_clock_order

  # A valid clock with a null required timespec returns -EFAULT.
  movl $SYS_clock_settime, %eax
  movl $CLOCK_REALTIME, %ebx
  xorl %ecx, %ecx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_clock_null

  # An invalid tv_usec is rejected without attempting a privileged clock
  # update. Keep timezone null here because native host kernels can differ in
  # the relative ordering of these two checks.
  movl $SYS_settimeofday, %eax
  movl $.Linvalid_timeval, %ebx
  xorl %ecx, %ecx
  int $0x80
  cmpl $-22, %eax
  jne .Lfail_invalid_usec

  # A valid timeval proceeds to timezone copyin, which then faults.
  movl $SYS_settimeofday, %eax
  movl $.Lvalid_timeval, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_timezone_fault

  # The timeval pointer is checked before timezone; a bad timeval faults.
  movl $SYS_settimeofday, %eax
  movl $1, %ebx
  movl $.Ltimezone, %ecx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_timeval_fault

  # timeval is optional; with it null, an invalid non-null timezone still
  # yields -EFAULT.
  movl $SYS_settimeofday, %eax
  xorl %ebx, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_optional_timeval

  movl $SYS_write, %eax
  movl $1, %ebx
  movl $.Lsuccess, %ecx
  movl $(.Lsuccess_end-.Lsuccess), %edx
  int $0x80
  cmpl $(.Lsuccess_end-.Lsuccess), %eax
  jne .Lfail_write
  movl $SYS_exit, %eax
  movl $7, %ebx
  int $0x80
  ud2

.Lfail_clock_order:       movl $11, %ebx; jmp .Lexit_fail
.Lfail_clock_null:        movl $12, %ebx; jmp .Lexit_fail
.Lfail_invalid_usec:      movl $13, %ebx; jmp .Lexit_fail
.Lfail_timezone_fault:    movl $14, %ebx; jmp .Lexit_fail
.Lfail_timeval_fault:     movl $15, %ebx; jmp .Lexit_fail
.Lfail_optional_timeval:  movl $16, %ebx; jmp .Lexit_fail
.Lfail_write:             movl $17, %ebx
.Lexit_fail:
  movl $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
