# SPDX-License-Identifier: MIT
# Build and run on x86-64:
# clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-clock-adjustment.S \
#   -o /tmp/elf-clock-adjustment && /tmp/elf-clock-adjustment

.equ SYS_write, 1
.equ SYS_adjtimex, 159
.equ SYS_exit, 60
.equ SYS_clock_adjtime, 305
.equ TIME_ERROR, 5
.equ TIMEX_SIZE, 208

.section .rodata
.Lsuccess:
  .ascii "CLOCK_ADJUSTMENT_QUERY_OK\n"
.Lsuccess_end:

.section .bss
.balign 8
.Ltimex:
  .zero TIMEX_SIZE

.section .text
.global _start
.type _start,@function
_start:
  # modes=0 is a read-only query: do not request any host clock adjustment.
  mov $SYS_adjtimex, %eax
  lea .Ltimex(%rip), %rdi
  syscall
  cmp $TIME_ERROR, %rax
  ja .Lfail_adjtimex
  cmpq $0, .Ltimex+72(%rip)       # timex.time.tv_sec
  jle .Lfail_adjtimex_output

  # CLOCK_REALTIME clock_adjtime uses the same x86-64 208-byte wire record.
  mov $SYS_clock_adjtime, %eax
  xor %edi, %edi                  # CLOCK_REALTIME
  lea .Ltimex(%rip), %rsi
  syscall
  cmp $TIME_ERROR, %rax
  ja .Lfail_clock_adjtime
  cmpq $0, .Ltimex+72(%rip)
  jle .Lfail_clock_output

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

.Lfail_adjtimex:        mov $1, %edi; jmp .Lexit_fail
.Lfail_adjtimex_output: mov $2, %edi; jmp .Lexit_fail
.Lfail_clock_adjtime:   mov $3, %edi; jmp .Lexit_fail
.Lfail_clock_output:    mov $4, %edi; jmp .Lexit_fail
.Lfail_write:           mov $5, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
