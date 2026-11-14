// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-terminal-control.S \
//   -o /tmp/elf-terminal-control

.equ SYS_write, 1
.equ SYS_open, 2
.equ SYS_close, 3
.equ SYS_ioctl, 16
.equ SYS_exit, 60
.equ O_RDWR, 2
.equ O_NOCTTY, 0x100
.equ EFAULT, 14
.equ ENOTTY, 25
.equ TIOCGPGRP, 0x540F
.equ TIOCSPGRP, 0x5410
.equ TIOCGSID, 0x5429
.equ TIOCSCTTY, 0x540E
.equ TIOCNOTTY, 0x5422
.equ TIOCGETD, 0x5424
.equ TIOCSETD, 0x5423

.section .rodata
.Lptmx:
  .asciz "/dev/ptmx"
.Lnull:
  .asciz "/dev/null"
.Lsuccess:
  .ascii "TERMINAL_CONTROL_OK\n"
.Lsuccess_end:

.section .data
.balign 4
.Ldiscipline:
  .long -1
.Lpgrp:
  .long -1

.section .text
.global _start
.type _start,@function
_start:
  // Use a newly opened PTY master; the fixture never touches the inherited
  // stdin/stdout terminal or changes the process session.
  mov $SYS_open, %eax
  lea .Lptmx(%rip), %rdi
  mov $(O_RDWR|O_NOCTTY), %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_open_pty
  mov %eax, %r12d

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGETD, %esi
  lea .Ldiscipline(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_getd
  cmpl $0, .Ldiscipline(%rip)
  jne .Lfail_ldisc_value

  // Setting the current discipline is a harmless successful input-pointer
  // path on this fresh PTY.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCSETD, %esi
  lea .Ldiscipline(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_setd

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGPGRP, %esi
  lea .Lpgrp(%rip), %rdx
  syscall
  test %rax, %rax
  jne .Lfail_getpgrp
  cmpl $0, .Lpgrp(%rip)
  jne .Lfail_pgrp_value

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGSID, %esi
  lea .Lpgrp(%rip), %rdx
  syscall
  cmp $-ENOTTY, %rax
  jne .Lfail_getsid

  // With no session associated with this PTY, a valid setpgrp word reaches
  // the kernel's later session check and returns ENOTTY.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCSPGRP, %esi
  lea .Lpgrp(%rip), %rdx
  syscall
  cmp $-ENOTTY, %rax
  jne .Lfail_setpgrp

  // Getter output faults occur after the kernel's tty validation.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGETD, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_getd_fault

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCGPGRP, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_getpgrp_fault

  // TIOCSETD reads its pointer only after tty_check_change. On this fresh
  // PTY, an invalid word therefore reaches the kernel's original EFAULT.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCSETD, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_setd_fault

  // The fresh PTY passes tty_check_change; its invalid input word is then
  // reported as EFAULT by the kernel's original get_user.
  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCSPGRP, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_setpgrp_order

  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_pty

  // These two requests use scalar/no-pointer arguments. A non-tty fd must
  // report ENOTTY even when the raw machine-word argument looks like a guest
  // pointer that could not be copied.
  mov $SYS_open, %eax
  lea .Lnull(%rip), %rdi
  xor %esi, %esi
  xor %edx, %edx
  syscall
  test %rax, %rax
  js .Lfail_open_null
  mov %eax, %r12d

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCSCTTY, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-ENOTTY, %rax
  jne .Lfail_sctty_shape

  mov $SYS_ioctl, %eax
  mov %r12d, %edi
  mov $TIOCNOTTY, %esi
  movabs $0xfffffffffffff000, %rdx
  syscall
  cmp $-ENOTTY, %rax
  jne .Lfail_notty_shape

  mov $SYS_close, %eax
  mov %r12d, %edi
  syscall
  test %rax, %rax
  jne .Lfail_close_null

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

.Lfail_open_pty:       mov $1, %edi; jmp .Lexit_fail
.Lfail_getd:           mov $2, %edi; jmp .Lexit_fail
.Lfail_ldisc_value:    mov $3, %edi; jmp .Lexit_fail
.Lfail_setd:           mov $4, %edi; jmp .Lexit_fail
.Lfail_getpgrp:        mov $5, %edi; jmp .Lexit_fail
.Lfail_pgrp_value:     mov $6, %edi; jmp .Lexit_fail
.Lfail_getd_fault:     mov $7, %edi; jmp .Lexit_fail
.Lfail_getpgrp_fault:  mov $8, %edi; jmp .Lexit_fail
.Lfail_setd_fault:     mov $9, %edi; jmp .Lexit_fail
.Lfail_setpgrp_order:  mov $10, %edi; jmp .Lexit_fail
.Lfail_close_pty:      mov $11, %edi; jmp .Lexit_fail
.Lfail_open_null:      mov $12, %edi; jmp .Lexit_fail
.Lfail_sctty_shape:    mov $13, %edi; jmp .Lexit_fail
.Lfail_notty_shape:    mov $14, %edi; jmp .Lexit_fail
.Lfail_close_null:     mov $15, %edi; jmp .Lexit_fail
.Lfail_getsid:         mov $17, %edi; jmp .Lexit_fail
.Lfail_setpgrp:        mov $18, %edi; jmp .Lexit_fail
.Lfail_write:          mov $16, %edi
.Lexit_fail:
  mov $SYS_exit, %eax
  syscall
  ud2
