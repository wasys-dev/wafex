# SPDX-License-Identifier: MIT
# Build with:
#   as --32 -o /tmp/elf-i386-block-ioctl.o test/fixtures/elf-i386-block-ioctl.S
#   ld -m elf_i386 -static -e _start -o /tmp/elf-i386-block-ioctl /tmp/elf-i386-block-ioctl.o
# This checks that block-query ioctls preserve the kernel's fd error before
# attempting to copy a result to an invalid guest pointer.

.section .text
.globl _start
.type _start,@function
_start:
  movl $5, %eax                  # open("/dev/null", O_RDONLY)
  movl $device_path, %ebx
  xorl %ecx, %ecx
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail_open
  movl %eax, device_fd

  # BLKGETSIZE has a 32-bit guest result. A non-block fd must fail before
  # the invalid pointer is inspected.
  movl device_fd, %ebx
  movl $0x1260, %ecx             # BLKGETSIZE
  movl $-1, %edx
  movl $54, %eax                 # ioctl
  int $0x80
  cmpl $-25, %eax                # -ENOTTY
  jne .Lfail_getsize

  # i386 BLKGETSIZE64 encodes sizeof(size_t)==4; it has an 8-byte result.
  movl device_fd, %ebx
  movl $0x80041272, %ecx
  movl $-1, %edx
  movl $54, %eax
  int $0x80
  cmpl $-25, %eax
  jne .Lfail_getsize64

  # An invalid descriptor wins over the same invalid output pointer.
  movl $-1, %ebx
  movl $0x80041272, %ecx
  movl $-1, %edx
  movl $54, %eax
  int $0x80
  cmpl $-9, %eax                 # -EBADF
  jne .Lfail_badfd

  movl device_fd, %ebx
  movl $6, %eax                  # close
  int $0x80
  testl %eax, %eax
  jne .Lfail_close

  movl $4, %eax                  # write
  movl $1, %ebx                  # stdout
  movl $success_message, %ecx
  movl $success_message_end-success_message, %edx
  int $0x80
  cmpl $success_message_end-success_message, %eax
  jne .Lfail_write

  movl $1, %eax                  # exit
  movl $7, %ebx
  int $0x80

.Lfail_open:
  movl $20, %ebx
  jmp .Lexit_failure
.Lfail_getsize:
  movl $21, %ebx
  jmp .Lexit_failure
.Lfail_getsize64:
  movl $22, %ebx
  jmp .Lexit_failure
.Lfail_badfd:
  movl $23, %ebx
  jmp .Lexit_failure
.Lfail_close:
  movl $24, %ebx
  jmp .Lexit_failure
.Lfail_write:
  movl $25, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .rodata
device_path:
  .asciz "/dev/null"
success_message:
  .ascii "BLOCK_IOCTL32_ERROR_ORDER_OK\n"
success_message_end:

.section .data
.align 4
device_fd:
  .long -1
