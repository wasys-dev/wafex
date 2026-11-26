// SPDX-License-Identifier: MIT
// Exercise registration and query of the i386 syscall 48 ABI.

.equ SYS_exit, 1
.equ SYS_write, 4
.equ SYS_signal, 48
.equ SYS_rt_sigaction, 174
.equ SIGUSR1, 10
.equ SIGKILL, 9
.equ SIGSTOP, 19
.equ EINVAL, 22

.section .rodata
.Lsuccess: .ascii "I386_LEGACY_SIGNAL_REGISTRATION_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.section .data
.balign 4
.Lstage: .long 1

.section .bss
.balign 4
.Lquery: .skip 20

.macro check value
  cmp $\value, %eax
  jne .Lfail
  incl .Lstage
.endm

.macro set_handler signal, handler, previous
  mov $SYS_signal, %eax
  mov $\signal, %ebx
  mov $\handler, %ecx
  int $0x80
  check \previous
.endm

.section .text
.globl _start
.type _start,@function
_start:
  set_handler 0, .Lhandler, -EINVAL
  set_handler -1, .Lhandler, -EINVAL
  set_handler 65, .Lhandler, -EINVAL
  set_handler SIGKILL, .Lhandler, -EINVAL
  set_handler SIGSTOP, .Lhandler, -EINVAL
  set_handler SIGUSR1, .Lhandler, 0

  mov $SYS_rt_sigaction, %eax
  mov $SIGUSR1, %ebx
  xor %ecx, %ecx
  mov $.Lquery, %edx
  mov $8, %esi
  int $0x80
  check 0
  cmpl $.Lhandler, .Lquery
  jne .Lfail
  cmpl $0xc0000000, .Lquery + 4  // SA_RESETHAND | SA_NODEFER
  jne .Lfail
  mov .Lquery + 12, %eax
  or .Lquery + 16, %eax
  check 0

  set_handler SIGUSR1, 1, .Lhandler  // SIG_IGN, returns prior handler address
  set_handler SIGUSR1, 0, 1         // SIG_DFL, returns SIG_IGN
  set_handler SIGUSR1, 0, 0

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
.Lhandler:
  ret
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
