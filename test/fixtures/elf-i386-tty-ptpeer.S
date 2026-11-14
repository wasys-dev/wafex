# SPDX-License-Identifier: MIT
# Build with:
#   cc -m32 -nostdlib -static -Wl,--build-id=none -Wl,-e,_start \
#     test/fixtures/elf-i386-tty-ptpeer.S -o /tmp/elf-i386-tty-ptpeer
# Exercises the i386 ioctl32 route with scalar TIOCGPTPEER open flags.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_ioctl, 54
.equ SYS_fcntl, 55
.equ SYS_openat, 295
.equ AT_FDCWD, -100
.equ O_RDWR, 2
.equ O_NOCTTY, 0x100
.equ O_CLOEXEC, 0x80000
.equ F_GETFD, 1
.equ FD_CLOEXEC, 1
.equ TIOCSPTLCK, 0x40045431
.equ TIOCGPTPEER, 0x5441
.equ TCGETS, 0x5401

.section .rodata
.Lptmx:
  .asciz "/dev/ptmx"
.Lsuccess:
  .ascii "I386_TIOCGPTPEER_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .data
.balign 4
.Lunlock:
  .long 0
.Lpeer_termios:
  .space 36

.section .text
.globl _start
.type _start,@function
_start:
  mov $SYS_openat, %eax
  mov $AT_FDCWD, %ebx
  lea .Lptmx, %ecx
  mov $(O_RDWR|O_NOCTTY|O_CLOEXEC), %edx
  xor %esi, %esi
  int $0x80
  test %eax, %eax
  js .Lfail_open
  mov %eax, %edi

  mov $SYS_ioctl, %eax
  mov %edi, %ebx
  mov $TIOCSPTLCK, %ecx
  lea .Lunlock, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_unlock

  # The third argument is scalar open flags, not a guest pointer.
  mov $SYS_ioctl, %eax
  mov %edi, %ebx
  mov $TIOCGPTPEER, %ecx
  mov $(O_RDWR|O_NOCTTY|O_CLOEXEC), %edx
  int $0x80
  test %eax, %eax
  js .Lfail_peer
  mov %eax, %esi

  mov $SYS_fcntl, %eax
  mov %esi, %ebx
  mov $F_GETFD, %ecx
  int $0x80
  test $FD_CLOEXEC, %eax
  jz .Lfail_cloexec

  mov $SYS_ioctl, %eax
  mov %esi, %ebx
  mov $TCGETS, %ecx
  lea .Lpeer_termios, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_tcgets

  mov $SYS_close, %eax
  mov %esi, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_close_peer

  mov $SYS_close, %eax
  mov %edi, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_close_master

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

.Lfail_open:         mov $1, %ebx; jmp .Lexit_fail
.Lfail_unlock:       mov $2, %ebx; jmp .Lexit_fail
.Lfail_peer:         mov $3, %ebx; jmp .Lexit_fail
.Lfail_cloexec:      mov $4, %ebx; jmp .Lexit_fail
.Lfail_tcgets:       mov $5, %ebx; jmp .Lexit_fail
.Lfail_close_peer:   mov $6, %ebx; jmp .Lexit_fail
.Lfail_close_master: mov $7, %ebx; jmp .Lexit_fail
.Lfail_write:        mov $8, %ebx
.Lexit_fail:
  mov $SYS_exit, %eax
  int $0x80
  ud2
