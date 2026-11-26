// SPDX-License-Identifier: MIT
// Run only in a fresh disposable Linux on Wasm machine with a writable /tmp.

.equ SYS_exit, 1
.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_open, 5
.equ SYS_close, 6
.equ SYS_unlink, 10
.equ SYS_chdir, 12
.equ SYS_mkdir, 39
.equ SYS_chroot, 61

.equ ENOENT, 2
.equ EFAULT, 14
.equ O_WRONLY, 1
.equ O_CREAT, 0x40
.equ O_EXCL, 0x80
.equ O_CLOEXEC, 0x80000

.macro syscall1 number, argument
  movl $\number, %eax
  movl \argument, %ebx
  int $0x80
.endm

.macro check expected
  cmpl $\expected, %eax
  jne .Lfail
  incl .Lstage
.endm

.macro open path, flags, mode=0
  movl $SYS_open, %eax
  movl $\path, %ebx
  movl $\flags, %ecx
  movl $\mode, %edx
  int $0x80
.endm

.macro keep_fd
  testl %eax, %eax
  js .Lfail
  movl %eax, %esi
  incl .Lstage
.endm

.section .text
.globl _start
.type _start,@function
_start:
  syscall1 SYS_chroot, $0
  check -EFAULT

  movl $SYS_mkdir, %eax
  movl $.Lroot, %ebx
  movl $0700, %ecx
  int $0x80
  check 0

  syscall1 SYS_chroot, $.Lmissing
  check -ENOENT

  open .Loriginal_marker, (O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC), 0600
  keep_fd
  movl $SYS_write, %eax
  movl %esi, %ebx
  movl $.Lmarker, %ecx
  movl $1, %edx
  int $0x80
  check 1
  syscall1 SYS_close, %esi
  check 0

  syscall1 SYS_chroot, $.Lroot
  check 0
  syscall1 SYS_chdir, $.Lslash
  check 0

  // The original absolute path was valid before chroot. The same marker
  // must now resolve from the new root, through both absolute and relative paths.
  open .Loriginal_marker, O_CLOEXEC
  check -ENOENT
  open .Labsolute_marker, O_CLOEXEC
  keep_fd
  movl $SYS_read, %eax
  movl %esi, %ebx
  movl $.Lreadback, %ecx
  movl $1, %edx
  int $0x80
  check 1
  cmpb $0x43, .Lreadback
  jne .Lfail
  incl .Lstage
  syscall1 SYS_close, %esi
  check 0

  syscall1 SYS_unlink, $.Lrelative_marker
  check 0
  open .Labsolute_marker, O_CLOEXEC
  check -ENOENT

  movl $SYS_write, %eax
  movl $1, %ebx
  movl $.Lsuccess, %ecx
  movl $SUCCESS_LENGTH, %edx
  int $0x80
  check SUCCESS_LENGTH
  movl $7, %ebx
  jmp .Lexit
.Lfail:
  movl .Lstage, %ebx
.Lexit:
  movl $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
.Lroot: .asciz "/tmp/fex-i386-chroot-path-83b19e50"
.Lmissing: .asciz "/tmp/fex-i386-chroot-path-83b19e50/missing"
.Loriginal_marker: .asciz "/tmp/fex-i386-chroot-path-83b19e50/inside-marker"
.Lslash: .asciz "/"
.Labsolute_marker: .asciz "/inside-marker"
.Lrelative_marker: .asciz "inside-marker"
.Lmarker: .byte 0x43
.Lsuccess: .ascii "I386_CHROOT_PATH_OK\n"
.equ SUCCESS_LENGTH, .-.Lsuccess

.section .data
.balign 4
.Lstage: .long 20

.section .bss
.Lreadback: .skip 1

.section .note.GNU-stack,"",@progbits
