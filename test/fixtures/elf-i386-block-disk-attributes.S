# SPDX-License-Identifier: MIT
# Build with GNU as --32 and ld -m elf_i386 -static -e _start.
# Run with a block device exposed as /dev/vda. The device is opened read-only.

.equ BLKGETDISKSEQ, 0x80081280
.equ BLKROTATIONAL, 0x127e

.macro ioctl_query command, address
  movl $54, %eax
  movl $\command, %ecx
  movl $\address, %edx
  int $0x80
.endm

.section .text
.globl _start
.type _start,@function
_start:
  movl $-1, %ebx
  ioctl_query BLKGETDISKSEQ, -1
  cmpl $-9, %eax                # EBADF
  jne .Lfail_bad_fd
  ioctl_query BLKROTATIONAL, -1
  cmpl $-9, %eax
  jne .Lfail_bad_fd

  movl $5, %eax                 # open
  movl $null_path, %ebx
  xorl %ecx, %ecx               # O_RDONLY
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail_non_block
  movl %eax, %ebx
  ioctl_query BLKGETDISKSEQ, -1
  cmpl $-25, %eax               # ENOTTY
  jne .Lfail_non_block
  ioctl_query BLKROTATIONAL, -1
  cmpl $-25, %eax
  jne .Lfail_non_block
  movl $6, %eax                 # close
  int $0x80
  testl %eax, %eax
  jne .Lfail_non_block

  movl $5, %eax
  movl $device_path, %ebx
  xorl %ecx, %ecx               # O_RDONLY
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail_open
  movl %eax, %ebx

  ioctl_query BLKGETDISKSEQ, sequence
  testl %eax, %eax
  jne .Lfail_sequence
  ioctl_query BLKGETDISKSEQ, repeated
  testl %eax, %eax
  jne .Lfail_sequence
  movl sequence, %esi
  movl sequence+4, %edi
  cmpl repeated, %esi
  jne .Lfail_sequence
  cmpl repeated+4, %edi
  jne .Lfail_sequence
  orl %esi, %edi
  je .Lfail_sequence
  cmpl $0x11223344, sequence_guard
  jne .Lfail_sequence
  cmpl $0x55667788, repeated_guard
  jne .Lfail_sequence

  ioctl_query BLKROTATIONAL, rotational
  testl %eax, %eax
  jne .Lfail_rotational
  cmpw $1, rotational
  ja .Lfail_rotational
  cmpw $0xa5b6, rotational_guard
  jne .Lfail_rotational

  ioctl_query BLKGETDISKSEQ, -1
  cmpl $-14, %eax               # EFAULT
  jne .Lfail_bad_output
  ioctl_query BLKROTATIONAL, -1
  cmpl $-14, %eax
  jne .Lfail_bad_output

  movl $6, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail_close

  movl $4, %eax                 # write(stdout, ...)
  movl $1, %ebx
  movl $success_message, %ecx
  movl $success_message_end-success_message, %edx
  int $0x80
  cmpl $success_message_end-success_message, %eax
  jne .Lfail_write
  xorl %ebx, %ebx
  jmp .Lexit

.Lfail_bad_fd:
  movl $30, %ebx
  jmp .Lexit
.Lfail_non_block:
  movl $31, %ebx
  jmp .Lexit
.Lfail_open:
  movl $32, %ebx
  jmp .Lexit
.Lfail_sequence:
  movl $33, %ebx
  jmp .Lexit
.Lfail_rotational:
  movl $34, %ebx
  jmp .Lexit
.Lfail_bad_output:
  movl $35, %ebx
  jmp .Lexit
.Lfail_close:
  movl $36, %ebx
  jmp .Lexit
.Lfail_write:
  movl $37, %ebx
.Lexit:
  movl $1, %eax
  int $0x80
.size _start, .-_start

.section .rodata
device_path:
  .asciz "/dev/vda"
null_path:
  .asciz "/dev/null"
success_message:
  .ascii "BLOCK_DISK_ATTRIBUTES32_OK\n"
success_message_end:

.section .data
.balign 8
sequence:
  .quad 0xcccccccccccccccc
sequence_guard:
  .long 0x11223344
.balign 8
repeated:
  .quad 0xdddddddddddddddd
repeated_guard:
  .long 0x55667788
rotational:
  .word 0xffff
rotational_guard:
  .word 0xa5b6

.section .note.GNU-stack,"",@progbits
