# SPDX-License-Identifier: MIT
# Build with: clang --target=i386-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-legacy-mmap.S \
#   -o /tmp/elf-i386-legacy-mmap
# Exercise the i386 mmap syscall's pointer-to-six-u32 argument block.

.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_lseek, 19
.equ SYS_ftruncate, 93
.equ SYS_mmap, 90
.equ SYS_munmap, 91
.equ SYS_memfd_create, 356
.equ SYS_exit, 1
.equ PAGE_SIZE, 4096

.section .text
.globl _start
.type _start,@function
_start:
  mov $SYS_memfd_create, %eax
  lea file_name, %ebx
  mov $1, %ecx                    # MFD_CLOEXEC
  int $0x80
  test %eax, %eax
  js .Lfail_memfd
  mov %eax, file_fd

  mov $SYS_ftruncate, %eax
  mov file_fd, %ebx
  mov $(2 * PAGE_SIZE), %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_truncate

  mov $SYS_lseek, %eax
  mov file_fd, %ebx
  mov $PAGE_SIZE, %ecx
  xor %edx, %edx                  # SEEK_SET
  int $0x80
  cmp $PAGE_SIZE, %eax
  jne .Lfail_seek
  mov $SYS_write, %eax
  mov file_fd, %ebx
  lea file_byte, %ecx
  mov $1, %edx
  int $0x80
  cmp $1, %eax
  jne .Lfail_write_file

  # File-backed MAP_PRIVATE at byte offset PAGE_SIZE.
  mov file_fd, %eax
  mov %eax, file_arguments+16
  mov $SYS_mmap, %eax
  lea file_arguments, %ebx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_file_mmap
  mov %eax, mapped_address
  cmpb $'A', (%eax)
  jne .Lfail_file_contents
  movb $'X', (%eax)               # Private write must not change the file.

  mov $SYS_lseek, %eax
  mov file_fd, %ebx
  mov $PAGE_SIZE, %ecx
  xor %edx, %edx
  int $0x80
  cmp $PAGE_SIZE, %eax
  jne .Lfail_seek_verify
  mov $SYS_read, %eax
  mov file_fd, %ebx
  lea read_byte, %ecx
  mov $1, %edx
  int $0x80
  cmp $1, %eax
  jne .Lfail_read_file
  cmpb $'A', read_byte
  jne .Lfail_private_cow

  mov $SYS_munmap, %eax
  mov mapped_address, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_file_unmap
  movl $-1, mapped_address

  # Anonymous mapping exercises the same six-word snapshot ABI.
  mov $SYS_mmap, %eax
  lea anonymous_arguments, %ebx
  int $0x80
  cmp $-4095, %eax
  jae .Lfail_anon_mmap
  mov %eax, mapped_address
  movb $'B', (%eax)
  cmpb $'B', (%eax)
  jne .Lfail_anon_contents
  mov $SYS_munmap, %eax
  mov mapped_address, %ebx
  mov $PAGE_SIZE, %ecx
  int $0x80
  test %eax, %eax
  jne .Lfail_anon_unmap
  movl $-1, mapped_address

  # A 24-byte struct starting at the final guest byte must fail EFAULT.
  mov $SYS_mmap, %eax
  mov $-1, %ebx
  int $0x80
  cmp $-14, %eax                   # EFAULT
  jne .Lfail_bad_arguments

  mov $SYS_close, %eax
  mov file_fd, %ebx
  int $0x80
  movl $-1, file_fd
  mov $SYS_write, %eax
  mov $1, %ebx
  lea success_message, %ecx
  mov $20, %edx
  int $0x80
  cmp $20, %eax
  jne .Lfail_output
  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80
  ud2

.Lfail_memfd:          mov $10, %esi; jmp .Lexit
.Lfail_truncate:       mov $11, %esi; jmp .Lexit
.Lfail_seek:           mov $12, %esi; jmp .Lexit
.Lfail_write_file:     mov $13, %esi; jmp .Lexit
.Lfail_file_mmap:      mov $14, %esi; jmp .Lexit
.Lfail_file_contents:  mov $15, %esi; jmp .Lexit
.Lfail_seek_verify:    mov $16, %esi; jmp .Lexit
.Lfail_read_file:      mov $17, %esi; jmp .Lexit
.Lfail_private_cow:    mov $18, %esi; jmp .Lexit
.Lfail_file_unmap:     mov $19, %esi; jmp .Lexit
.Lfail_anon_mmap:      mov $20, %esi; jmp .Lexit
.Lfail_anon_contents:  mov $21, %esi; jmp .Lexit
.Lfail_anon_unmap:     mov $22, %esi; jmp .Lexit
.Lfail_bad_arguments:  mov $23, %esi; jmp .Lexit
.Lfail_output:         mov $24, %esi
.Lexit:
  mov mapped_address, %ebx
  cmp $-1, %ebx
  je 1f
  mov $SYS_munmap, %eax
  mov $PAGE_SIZE, %ecx
  int $0x80
1:
  mov file_fd, %ebx
  cmp $-1, %ebx
  je 2f
  mov $SYS_close, %eax
  int $0x80
2:
  mov %esi, %ebx
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .data
.align 4
file_name:          .asciz "i386-legacy-mmap"
file_byte:          .byte 'A'
read_byte:          .byte 0
success_message:    .ascii "I386_LEGACY_MMAP_OK\n"
file_fd:            .long -1
mapped_address:     .long -1
file_arguments:     .long 0, PAGE_SIZE, 3, 2, -1, PAGE_SIZE
anonymous_arguments:.long 0, PAGE_SIZE, 3, 0x22, -1, 0

.section .note.GNU-stack,"",@progbits
