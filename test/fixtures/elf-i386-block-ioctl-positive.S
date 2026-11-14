# SPDX-License-Identifier: MIT
# Build with:
#   as --32 -o /tmp/elf-i386-block-ioctl-positive.o test/fixtures/elf-i386-block-ioctl-positive.S
#   ld -m elf_i386 -static -e _start -o /tmp/elf-i386-block-ioctl-positive /tmp/elf-i386-block-ioctl-positive.o
# Run with a 4 MiB image attached as the first disk. The launcher mounts
# devtmpfs, which exposes the virtio block device as /dev/vda.

.section .text
.globl _start
.type _start,@function
_start:
  movl $5, %eax                  # open("/dev/vda", O_RDONLY)
  movl $device_path, %ebx
  xorl %ecx, %ecx
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail_open
  movl %eax, device_fd

  movl device_fd, %ebx
  movl $0x1260, %ecx             # i386 BLKGETSIZE: unsigned long (4 bytes)
  movl $sector_count, %edx
  movl $54, %eax                  # ioctl
  int $0x80
  testl %eax, %eax
  jne .Lfail_getsize
  cmpl $8192, sector_count       # 4 MiB / 512 bytes per sector
  jne .Lfail_sector_count
  cmpl $0x11223344, sector_count_guard
  jne .Lfail_sector_guard

  movl device_fd, %ebx
  movl $0x80041272, %ecx         # i386 BLKGETSIZE64: 8-byte result
  movl $byte_size, %edx
  movl $54, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail_getsize64
  cmpl $4194304, byte_size
  jne .Lfail_byte_size
  cmpl $0, byte_size+4
  jne .Lfail_byte_size
  cmpl $0x55667788, byte_size_guard
  jne .Lfail_byte_guard

  movl device_fd, %ebx
  movl $0x1268, %ecx             # BLKSSZGET
  movl $sector_size, %edx
  movl $54, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail_sector_size_ioctl
  cmpl $512, sector_size
  jne .Lfail_sector_size
  cmpl $0x99AABBCC, sector_size_guard
  jne .Lfail_sector_size_guard

  movl device_fd, %ebx
  movl $0x125E, %ecx             # BLKROGET
  movl $read_only, %edx
  movl $54, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail_read_only_ioctl
  cmpl $0, read_only
  jl .Lfail_read_only_value
  cmpl $1, read_only
  jg .Lfail_read_only_value
  cmpl $0xDDEEFF00, read_only_guard
  jne .Lfail_read_only_guard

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
  movl $30, %ebx
  jmp .Lexit_failure
.Lfail_getsize:
  movl $31, %ebx
  jmp .Lexit_failure
.Lfail_sector_count:
  movl $32, %ebx
  jmp .Lexit_failure
.Lfail_sector_guard:
  movl $33, %ebx
  jmp .Lexit_failure
.Lfail_getsize64:
  movl $34, %ebx
  jmp .Lexit_failure
.Lfail_byte_size:
  movl $35, %ebx
  jmp .Lexit_failure
.Lfail_byte_guard:
  movl $36, %ebx
  jmp .Lexit_failure
.Lfail_sector_size_ioctl:
  movl $37, %ebx
  jmp .Lexit_failure
.Lfail_sector_size:
  movl $38, %ebx
  jmp .Lexit_failure
.Lfail_sector_size_guard:
  movl $39, %ebx
  jmp .Lexit_failure
.Lfail_read_only_ioctl:
  movl $40, %ebx
  jmp .Lexit_failure
.Lfail_read_only_value:
  movl $41, %ebx
  jmp .Lexit_failure
.Lfail_read_only_guard:
  movl $42, %ebx
  jmp .Lexit_failure
.Lfail_close:
  movl $43, %ebx
  jmp .Lexit_failure
.Lfail_write:
  movl $44, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .rodata
device_path:
  .asciz "/dev/vda"
success_message:
  .ascii "BLOCK_IOCTL32_GEOMETRY_OK\n"
success_message_end:

.section .data
.align 4
device_fd:
  .long -1
sector_count:
  .long 0
sector_count_guard:
  .long 0x11223344
.align 8
byte_size:
  .quad 0
byte_size_guard:
  .long 0x55667788
sector_size:
  .long 0
sector_size_guard:
  .long 0x99AABBCC
read_only:
  .long -1
read_only_guard:
  .long 0xDDEEFF00
