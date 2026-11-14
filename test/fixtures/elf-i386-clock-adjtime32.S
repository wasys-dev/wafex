# SPDX-License-Identifier: MIT
# Build with: as --32 test/fixtures/elf-i386-clock-adjtime32.S -o /tmp/elf-i386-clock-adjtime32.o
#            ld -m elf_i386 -static --build-id=none -e _start -o /tmp/elf-i386-clock-adjtime32 /tmp/elf-i386-clock-adjtime32.o
# Exercises the old 128-byte i386 timex ABI without changing clock state.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_adjtimex, 124
.equ SYS_mprotect, 125
.equ SYS_clock_adjtime, 343
.equ CLOCK_REALTIME, 0
.equ TIME_ERROR, 5
.equ ADJ_ADJTIME, 0x8000
.equ PAGE_SIZE, 4096

.section .rodata
.Lsuccess:
  .ascii "I386_CLOCK_ADJUSTMENT32_OK\n"
.Lsuccess_end:

.section .bss
.balign 4
.Ltimex:
  .skip 128

.section .data
.balign PAGE_SIZE
.Lreadonly_timex_page:
.Lreadonly_timex:
  .long ADJ_ADJTIME              # invalid mode: ADJ_ADJTIME lacks SINGLESHOT
  .zero 124
  .zero PAGE_SIZE-128

.section .text
.globl _start
.type _start,@function
_start:
  # modes=0 queries clock state without requesting an adjustment.
  movl $0, .Ltimex
  movl $0xa5a5a5a5, .Ltimex+84
  movl $0xa5a5a5a5, .Ltimex+124
  movl $SYS_adjtimex, %eax
  movl $.Ltimex, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_adjtimex
  cmpl $TIME_ERROR, %eax
  ja .Lfail_adjtimex
  cmpl $0, .Ltimex+36             # returned timeval.tv_sec
  jle .Lfail_adjtimex_output
  # timex.tv_usec is nanoseconds when STA_NANO is active, so accept the full
  # range used by both Linux timex modes.
  cmpl $1000000000, .Ltimex+40
  jae .Lfail_adjtimex_output
  cmpl $0, .Ltimex+84             # put_old_timex32 clears reserved words
  jne .Lfail_reserved
  cmpl $0, .Ltimex+124
  jne .Lfail_reserved

  # CLOCK_REALTIME clock_adjtime32 uses the same old timex32 wire format.
  movl $0, .Ltimex
  movl $SYS_clock_adjtime, %eax
  movl $CLOCK_REALTIME, %ebx
  movl $.Ltimex, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_clock_adjtime
  cmpl $TIME_ERROR, %eax
  ja .Lfail_clock_adjtime
  cmpl $0, .Ltimex+36
  jle .Lfail_clock_output

  # copyin is performed before clock ID validation by clock_adjtime32.
  movl $SYS_clock_adjtime, %eax
  movl $0x7fffffff, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax                 # EFAULT wins over invalid clock ID
  jne .Lfail_error_order

  # With a readable input, invalid clock ID returns EINVAL without copyout.
  movl $0x5a5aa5a5, .Ltimex+124
  movl $SYS_clock_adjtime, %eax
  movl $0x7fffffff, %ebx
  movl $.Ltimex, %ecx
  int $0x80
  cmpl $-22, %eax
  jne .Lfail_invalid_clock
  cmpl $0x5a5aa5a5, .Ltimex+124
  jne .Lfail_unexpected_copyout

  # adjtimex_time32 copies the result out even when do_adjtimex returns an
  # error. With an invalid mode and a read-only guest page, EFAULT therefore
  # takes precedence over the operation's EINVAL; no clock state is changed.
  movl $SYS_mprotect, %eax
  movl $.Lreadonly_timex_page, %ebx
  movl $PAGE_SIZE, %ecx
  movl $1, %edx                 # PROT_READ
  int $0x80
  testl %eax, %eax
  jne .Lfail_mprotect
  movl $SYS_adjtimex, %eax
  movl $.Lreadonly_timex, %ebx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_adjtimex_copyout_order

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

.Lfail_adjtimex:             movl $11, %ebx; jmp .Lexit_fail
.Lfail_adjtimex_output:      movl $12, %ebx; jmp .Lexit_fail
.Lfail_reserved:             movl $13, %ebx; jmp .Lexit_fail
.Lfail_clock_adjtime:        movl $14, %ebx; jmp .Lexit_fail
.Lfail_clock_output:         movl $15, %ebx; jmp .Lexit_fail
.Lfail_error_order:          movl $16, %ebx; jmp .Lexit_fail
.Lfail_invalid_clock:        movl $17, %ebx; jmp .Lexit_fail
.Lfail_unexpected_copyout:   movl $18, %ebx; jmp .Lexit_fail
.Lfail_mprotect:             movl $19, %ebx; jmp .Lexit_fail
.Lfail_adjtimex_copyout_order: movl $20, %ebx; jmp .Lexit_fail
.Lfail_write:                movl $21, %ebx
.Lexit_fail:
  movl $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
