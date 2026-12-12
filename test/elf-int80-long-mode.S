# SPDX-License-Identifier: MIT
# cc -static -nostdlib -no-pie test/elf-int80-long-mode.S -o int80-long-mode
# Exercise both entry instructions in a single x86-64 process. The first
# int80 straddles two code pages. Use low addresses for i386 user_desc.
.section .text
.globl _start
_start:
  mov $1, %r12d
  mov $243, %eax
  mov $descriptor, %ebx
  jmp .Lset
  .balign 4096
  .skip 4095, 0x90
.Lset:
  int $0x80
  test %eax, %eax
  jne .Lfail
  mov descriptor(%rip), %ecx
  mov %ecx, readback(%rip)

  mov $2, %r12d
  mov $110, %eax
  syscall
  test %rax, %rax
  js .Lfail

  mov $3, %r12d
  mov $244, %eax
  mov $readback, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail
  cmpl $0x7ffdf000, readback+4(%rip)
  jne .Lfail

  # i386 umask (60) must never take the long-mode exit shortcut.
  # A limited compat table can return -ENOSYS. If implemented, the
  # previous umask is in the range 0..0777.
  mov $4, %r12d
  mov $60, %eax
  mov $077, %ebx
  mov $91, %edi
  int $0x80
  cmp $-38, %eax
  je .Lwrite
  cmp $0777, %eax
  ja .Lfail
.Lwrite:
  mov $1, %eax
  mov $1, %edi
  lea message(%rip), %rsi
  mov $message_size, %edx
  syscall
  cmp $message_size, %rax
  jne .Lfail
  xor %r12d, %r12d
.Lfail:
  mov %r12d, %edi
  mov $60, %eax
  syscall
  ud2
.section .rodata
message: .ascii "mixed syscall entries ok\n"
.equ message_size, . - message
.section .data
.balign 16
descriptor: .long -1, 0x7ffdf000, 0xfffff, 0x51
readback: .zero 16
.section .note.GNU-stack,"",@progbits
