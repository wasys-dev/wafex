// SPDX-License-Identifier: MIT
// Run in a fresh writable directory, or pass its path as argv[1].

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_open, 5
.equ SYS_close, 6
.equ SYS_unlink, 10
.equ SYS_chdir, 12
.equ SYS_symlink, 83
.equ SYS_lchown32, 198
.equ SYS_chown32, 212
.equ EFAULT, 14
.equ ENOENT, 2

.section .rodata
.Lfilename: .asciz "fex-chown32-file"
.Llink: .asciz "fex-chown32-symlink"
.Lsuccess: .ascii "I386_CHOWN_PATH_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .data
.balign 4
.Lstage: .long 1

.macro check result
  cmp $\result, %eax
  jne .Lfail
  incl .Lstage
.endm

.macro chown_no_change nr, path, result
  mov $\nr, %eax
  mov \path, %ebx
  mov $-1, %ecx
  mov $-1, %edx
  int $0x80
  check \result
.endm

.section .text
.globl _start
.type _start,@function
_start:
  cmpl $2, (%esp)
  jb .Lopen
  mov $SYS_chdir, %eax
  mov 8(%esp), %ebx
  int $0x80
  check 0
.Lopen:
  mov $SYS_open, %eax
  mov $.Lfilename, %ebx
  mov $0xc1, %ecx  // O_WRONLY | O_EXCL | O_CREAT
  mov $0600, %edx
  int $0x80
  test %eax, %eax
  js .Lfail
  mov %eax, %ebx
  mov $SYS_close, %eax
  int $0x80
  check 0

  mov $SYS_symlink, %eax
  mov $.Lfilename, %ebx
  mov $.Llink, %ecx
  int $0x80
  check 0
  chown_no_change SYS_chown32, $.Lfilename, 0
  chown_no_change SYS_lchown32, $.Lfilename, 0
  chown_no_change SYS_chown32, $.Llink, 0
  chown_no_change SYS_lchown32, $.Llink, 0

  mov $SYS_unlink, %eax
  mov $.Lfilename, %ebx
  int $0x80
  check 0
  chown_no_change SYS_chown32, $.Llink, -ENOENT
  chown_no_change SYS_lchown32, $.Llink, 0
  chown_no_change SYS_chown32, $0, -EFAULT
  chown_no_change SYS_lchown32, $1, -EFAULT

  mov $SYS_unlink, %eax
  mov $.Llink, %ebx
  int $0x80
  check 0
  mov $SYS_write, %eax
  mov $1, %ebx
  mov $.Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  check SUCCESS_LENGTH
  xor %ebx, %ebx
  jmp .Lexit
.Lfail:
  mov .Lstage, %ebx
.Lexit:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start
