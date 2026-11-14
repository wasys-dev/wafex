# SPDX-License-Identifier: MIT
# Build with:
#   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
#     -Wl,-e,_start test/fixtures/elf-i386-tty-ioctl.S -o /tmp/elf-i386-tty-ioctl
# Exercises the fixed i386 termios, winsize, and scalar TTY ioctl payloads.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_ioctl, 54
.equ SYS_openat, 295

.equ TCGETS, 0x5401
.equ TCSETS, 0x5402
.equ TCSETSW, 0x5403
.equ TCSETSF, 0x5404
.equ TIOCGWINSZ, 0x5413
.equ TIOCSWINSZ, 0x5414
.equ FIONREAD, 0x541b
.equ FIONBIO, 0x5421
.equ FIOASYNC, 0x5452
.equ FIONCLEX, 0x5450
.equ FIOCLEX, 0x5451

.section .rodata
.Lpty_path:
  .asciz "/dev/ptmx"
.Lsuccess:
  .ascii "I386_TTY_IOCTL_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .text
.globl _start
.type _start,@function
_start:
  # Open a real PTY master through the ordinary x86 openat syscall.
  mov $SYS_openat, %eax
  mov $-100, %ebx                 # AT_FDCWD
  lea .Lpty_path, %ecx
  mov $0x80102, %edx              # O_CLOEXEC|O_NOCTTY|O_RDWR
  xor %esi, %esi
  int $0x80
  test %eax, %eax
  js .Lfail_open
  mov %eax, pty_fd

  # TCGETS returns the 36-byte Linux kernel termios wire record.
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TCGETS, %ecx
  lea termios_state, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_tcgets

  # Setting the unchanged record succeeds through each legacy mode.
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TCSETS, %ecx
  lea termios_state, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_tcsets

  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TCSETSW, %ecx
  lea termios_state, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_tcsetsw

  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TCSETSF, %ecx
  lea termios_state, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_tcsetsf

  # Read, change, verify, and restore the fixed 8-byte winsize record.
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TIOCGWINSZ, %ecx
  lea winsize_original, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_winsize_get

  movw $24, winsize_new
  movw $80, winsize_new+2
  movw $800, winsize_new+4
  movw $600, winsize_new+6
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TIOCSWINSZ, %ecx
  lea winsize_new, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_winsize_set

  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TIOCGWINSZ, %ecx
  lea winsize_new, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_winsize_verify
  cmpw $24, winsize_new
  jne .Lfail_winsize_verify
  cmpw $80, winsize_new+2
  jne .Lfail_winsize_verify
  cmpw $800, winsize_new+4
  jne .Lfail_winsize_verify
  cmpw $600, winsize_new+6
  jne .Lfail_winsize_verify

  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TIOCSWINSZ, %ecx
  lea winsize_original, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_winsize_restore

  # Common integer TTY commands use an int32 or no argument.
  movl $-1, available
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $FIONREAD, %ecx
  lea available, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_fionread
  testl $0x80000000, available
  jne .Lfail_fionread

  movl $1, scalar_value
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $FIONBIO, %ecx
  lea scalar_value, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_fionbio_on
  movl $0, scalar_value
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $FIONBIO, %ecx
  lea scalar_value, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_fionbio_off

  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $FIOASYNC, %ecx
  lea scalar_value, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_fioasync

  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $FIOCLEX, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_fioclex
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $FIONCLEX, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_fionclex

  # On the input ioctl, invalid guest memory is presented as a bad host
  # pointer so Linux still decides fd/device errors before EFAULT.
  mov $SYS_ioctl, %eax
  mov pty_fd, %ebx
  mov $TIOCSWINSZ, %ecx
  mov $-1, %edx
  int $0x80
  cmp $-14, %eax                  # EFAULT
  jne .Lfail_winsize_bad_pointer

  mov $SYS_ioctl, %eax
  mov $-1, %ebx
  mov $TIOCSWINSZ, %ecx
  mov $-1, %edx
  int $0x80
  cmp $-9, %eax                   # EBADF precedes bad-pointer EFAULT
  jne .Lfail_winsize_fd_precedence

  mov $SYS_ioctl, %eax
  mov $-1, %ebx
  mov $TCGETS, %ecx
  mov $-1, %edx
  int $0x80
  cmp $-9, %eax                   # output ioctl reaches fd before copyout
  jne .Lfail_tcgets_fd_precedence

  mov $SYS_close, %eax
  mov pty_fd, %ebx
  int $0x80
  movl $-1, pty_fd

  mov $SYS_write, %eax
  mov $1, %ebx
  lea .Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail_write
  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80
  ud2

.Lfail_open:                       mov $1, %esi; jmp .Lexit
.Lfail_tcgets:                     mov $2, %esi; jmp .Lexit
.Lfail_tcsets:                     mov $3, %esi; jmp .Lexit
.Lfail_tcsetsw:                    mov $4, %esi; jmp .Lexit
.Lfail_tcsetsf:                    mov $5, %esi; jmp .Lexit
.Lfail_winsize_get:                mov $6, %esi; jmp .Lexit
.Lfail_winsize_set:                mov $7, %esi; jmp .Lexit
.Lfail_winsize_verify:             mov $8, %esi; jmp .Lexit
.Lfail_winsize_restore:            mov $9, %esi; jmp .Lexit
.Lfail_fionread:                   mov $10, %esi; jmp .Lexit
.Lfail_fionbio_on:                 mov $11, %esi; jmp .Lexit
.Lfail_fionbio_off:                mov $12, %esi; jmp .Lexit
.Lfail_fioasync:                   mov $13, %esi; jmp .Lexit
.Lfail_fioclex:                    mov $14, %esi; jmp .Lexit
.Lfail_fionclex:                   mov $15, %esi; jmp .Lexit
.Lfail_winsize_bad_pointer:        mov $16, %esi; jmp .Lexit
.Lfail_winsize_fd_precedence:      mov $17, %esi; jmp .Lexit
.Lfail_tcgets_fd_precedence:       mov $18, %esi; jmp .Lexit
.Lfail_write:                      mov $19, %esi
.Lexit:
  mov $SYS_close, %eax
  mov pty_fd, %ecx
  cmp $-1, %ecx
  je 1f
  mov %ecx, %ebx
  int $0x80
1:
  mov $SYS_exit, %eax
  mov %esi, %ebx
  int $0x80
  ud2
.size _start, .-_start

.section .data
.balign 4
pty_fd:
  .long -1

.section .bss
.balign 4
termios_state:
  .space 36
winsize_original:
  .space 8
winsize_new:
  .space 8
available:
  .long 0
scalar_value:
  .long 0

.section .note.GNU-stack,"",@progbits
