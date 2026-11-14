# SPDX-License-Identifier: MIT
# Build with:
#   as --32 -o /tmp/elf-i386-block-roset.o test/fixtures/elf-i386-block-roset.S
#   ld -m elf_i386 -static -e _start -o /tmp/elf-i386-block-roset /tmp/elf-i386-block-roset.o
# Run with a fresh writable raw block image attached as the first disk.

.section .text
.globl _start
.type _start,@function
_start:
  movl $5, %eax                  # open("/dev/vda", O_RDWR)
  movl $device_path, %ebx
  movl $2, %ecx
  int $0x80
  cmpl $-4095, %eax
  jae .Lfail_open
  movl %eax, device_fd

  movl $4, %eax                  # write before changing the disk state
  movl device_fd, %ebx
  movl $before_byte, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne .Lfail_initial_write

  movl device_fd, %ebx
  movl $0x125D, %ecx             # i386 BLKROSET: int32_t *
  movl $set_read_only, %edx
  movl $54, %eax                  # ioctl
  int $0x80
  testl %eax, %eax
  jne .Lfail_set_read_only

  movl device_fd, %ebx
  movl $0x125E, %ecx             # BLKROGET confirms the state change
  movl $read_only_state, %edx
  movl $54, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail_get_read_only
  cmpl $1, read_only_state
  jne .Lfail_read_only_value

  movl $4, %eax                  # writes must fail while read-only
  movl device_fd, %ebx
  movl $during_read_only_byte, %ecx
  movl $1, %edx
  int $0x80
  cmpl $-1, %eax                 # -EPERM
  je .Lreadonly_write_rejected
  cmpl $-30, %eax                # -EROFS
  jne .Lfail_read_only_write
.Lreadonly_write_rejected:

  movl device_fd, %ebx
  movl $0x125D, %ecx             # BLKROSET back to writable
  movl $set_writable, %edx
  movl $54, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail_set_writable

  movl device_fd, %ebx
  movl $0x125E, %ecx
  movl $read_only_state, %edx
  movl $54, %eax
  int $0x80
  testl %eax, %eax
  jne .Lfail_get_writable
  cmpl $0, read_only_state
  jne .Lfail_writable_value

  movl $4, %eax                  # writes work again after clearing the flag
  movl device_fd, %ebx
  movl $after_read_only_byte, %ecx
  movl $1, %edx
  int $0x80
  cmpl $1, %eax
  jne .Lfail_final_write

  movl device_fd, %ebx
  movl $6, %eax                  # close
  int $0x80
  testl %eax, %eax
  jne .Lfail_close

  movl $4, %eax                  # write success token
  movl $1, %ebx
  movl $success_message, %ecx
  movl $success_message_end-success_message, %edx
  int $0x80
  cmpl $success_message_end-success_message, %eax
  jne .Lfail_write

  movl $1, %eax                  # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_open: movl $60, %ebx; jmp .Lexit_failure
.Lfail_initial_write: movl $61, %ebx; jmp .Lexit_failure
.Lfail_set_read_only: movl $62, %ebx; jmp .Lexit_failure
.Lfail_get_read_only: movl $63, %ebx; jmp .Lexit_failure
.Lfail_read_only_value: movl $64, %ebx; jmp .Lexit_failure
.Lfail_read_only_write: movl $65, %ebx; jmp .Lexit_failure
.Lfail_set_writable: movl $66, %ebx; jmp .Lexit_failure
.Lfail_get_writable: movl $67, %ebx; jmp .Lexit_failure
.Lfail_writable_value: movl $68, %ebx; jmp .Lexit_failure
.Lfail_final_write: movl $69, %ebx; jmp .Lexit_failure
.Lfail_close: movl $70, %ebx; jmp .Lexit_failure
.Lfail_write: movl $71, %ebx; jmp .Lexit_failure
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .rodata
device_path:
  .asciz "/dev/vda"
before_byte:
  .byte 0x11
during_read_only_byte:
  .byte 0x22
after_read_only_byte:
  .byte 0x33
success_message:
  .ascii "BLOCK_READONLY_TOGGLE_OK\n"
success_message_end:

.section .data
.align 4
device_fd:
  .long -1
read_only_state:
  .long -1
set_read_only:
  .long 1
set_writable:
  .long 0
