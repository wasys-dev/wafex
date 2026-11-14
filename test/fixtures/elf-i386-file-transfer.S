# SPDX-License-Identifier: MIT
# Build with: clang --target=i386-linux-gnu -nostdlib -static \
#   -Wl,--build-id=none -Wl,-e,_start test/fixtures/elf-i386-file-transfer.S \
#   -o /tmp/elf-i386-file-transfer
# Exercises the 32-bit sendfile offset, 64-bit sendfile offset, splice, and
# copy_file_range pointer ABIs using real anonymous files and a pipe.

.equ SYS_read, 3
.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS_lseek, 19
.equ SYS_pipe, 42
.equ SYS_sendfile, 187
.equ SYS_sendfile64, 239
.equ SYS_splice, 313
.equ SYS_memfd_create, 356
.equ SYS_copy_file_range, 377
.equ SYS_exit, 1

.section .text
.globl _start
.type _start,@function
_start:
  movl $2, send32_offset
  movl $5, send64_offset
  movl $8, copy_in_offset
  movl $0, copy_in_offset+4
  movl $7, copy_out_offset
  movl $0, copy_out_offset+4
  movl $3, splice_in_offset
  movl $0, splice_in_offset+4

  # Create a real input file and populate it with ten bytes.
  mov $SYS_memfd_create, %eax
  lea input_name, %ebx
  mov $1, %ecx                    # MFD_CLOEXEC
  int $0x80
  test %eax, %eax
  js .Lfail_input_create
  mov %eax, input_fd

  mov $SYS_write, %eax
  mov input_fd, %ebx
  lea input_bytes, %ecx
  mov $10, %edx
  int $0x80
  cmp $10, %eax
  jne .Lfail_input_write

  mov $SYS_memfd_create, %eax
  lea output_name, %ebx
  mov $1, %ecx
  int $0x80
  test %eax, %eax
  js .Lfail_output_create
  mov %eax, output_fd

  # Legacy sendfile uses a 4-byte signed compat_off_t pointer.
  mov $SYS_sendfile, %eax
  mov output_fd, %ebx
  mov input_fd, %ecx
  lea send32_offset, %edx
  mov $3, %esi
  int $0x80
  cmp $3, %eax
  jne .Lfail_sendfile32
  cmpl $5, send32_offset
  jne .Lfail_sendfile32_offset

  # The sendfile64 ABI preserves offsets above the signed 32-bit range.
  movl $0x80000005, send64_offset
  movl $0, send64_offset+4
  mov $SYS_sendfile64, %eax
  mov output_fd, %ebx
  mov input_fd, %ecx
  lea send64_offset, %edx
  mov $1, %esi
  int $0x80
  test %eax, %eax
  jne .Lfail_sendfile64_wide
  cmpl $0x80000005, send64_offset
  jne .Lfail_sendfile64_wide_offset
  cmpl $0, send64_offset+4
  jne .Lfail_sendfile64_wide_offset

  # A normal in-range sendfile64 offset is copied back as an 8-byte value.
  movl $5, send64_offset
  movl $0, send64_offset+4
  mov $SYS_sendfile64, %eax
  mov output_fd, %ebx
  mov input_fd, %ecx
  lea send64_offset, %edx
  mov $2, %esi
  int $0x80
  cmp $2, %eax
  jne .Lfail_sendfile64
  cmpl $7, send64_offset
  jne .Lfail_sendfile64_offset
  cmpl $0, send64_offset+4
  jne .Lfail_sendfile64_offset

  # The 32-bit sendfile limit fails before transferring and still copies out
  # the caller's offset, as the compat syscall does.
  movl $0x7fffffff, send32_offset
  mov $SYS_sendfile, %eax
  mov output_fd, %ebx
  mov input_fd, %ecx
  lea send32_offset, %edx
  mov $1, %esi
  int $0x80
  cmp $-75, %eax                  # EOVERFLOW
  jne .Lfail_sendfile32_overflow
  cmpl $0x7fffffff, send32_offset
  jne .Lfail_sendfile32_overflow_offset

  # A NULL legacy offset uses and advances the input file position.
  mov $SYS_lseek, %eax
  mov input_fd, %ebx
  xor %ecx, %ecx
  xor %edx, %edx                  # SEEK_SET
  int $0x80
  test %eax, %eax
  jne .Lfail_seek_input
  mov $SYS_sendfile, %eax
  mov output_fd, %ebx
  mov input_fd, %ecx
  xor %edx, %edx                  # NULL offset
  mov $2, %esi
  int $0x80
  cmp $2, %eax
  jne .Lfail_sendfile_null
  mov $SYS_lseek, %eax
  mov input_fd, %ebx
  xor %ecx, %ecx
  mov $1, %edx                    # SEEK_CUR
  int $0x80
  cmp $2, %eax
  jne .Lfail_sendfile_null_position

  # File-to-pipe splice uses a 4-byte guest pointer to a 64-bit loff_t.
  mov $SYS_pipe, %eax
  lea pipe_fds, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_pipe
  mov $SYS_splice, %eax
  mov input_fd, %ebx
  lea splice_in_offset, %ecx
  mov pipe_fds+4, %edx
  xor %esi, %esi                  # NULL output offset
  mov $2, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $2, %eax
  jne .Lfail_splice
  cmpl $5, splice_in_offset
  jne .Lfail_splice_offset
  mov $SYS_read, %eax
  mov pipe_fds, %ebx
  lea pipe_bytes, %ecx
  mov $2, %edx
  int $0x80
  cmp $2, %eax
  jne .Lfail_pipe_read
  cmpb $'3', pipe_bytes
  jne .Lfail_pipe_contents
  cmpb $'4', pipe_bytes+1
  jne .Lfail_pipe_contents

  # copy_file_range uses two 64-bit offsets behind 32-bit guest pointers.
  mov $SYS_copy_file_range, %eax
  mov input_fd, %ebx
  lea copy_in_offset, %ecx
  mov output_fd, %edx
  lea copy_out_offset, %esi
  mov $2, %edi
  xor %ebp, %ebp
  int $0x80
  cmp $2, %eax
  jne .Lfail_copy_range
  cmpl $10, copy_in_offset
  jne .Lfail_copy_offsets
  cmpl $0, copy_in_offset+4
  jne .Lfail_copy_offsets
  cmpl $9, copy_out_offset
  jne .Lfail_copy_offsets
  cmpl $0, copy_out_offset+4
  jne .Lfail_copy_offsets

  # Verify the resulting bytes, including explicit-offset writes.
  mov $SYS_lseek, %eax
  mov output_fd, %ebx
  xor %ecx, %ecx
  xor %edx, %edx
  int $0x80
  test %eax, %eax
  jne .Lfail_seek_output
  mov $SYS_read, %eax
  mov output_fd, %ebx
  lea output_bytes, %ecx
  mov $9, %edx
  int $0x80
  cmp $9, %eax
  jne .Lfail_output_read
  lea expected_bytes, %esi
  lea output_bytes, %edi
  mov $9, %ecx
  repe cmpsb
  jne .Lfail_output_contents

  mov $SYS_close, %eax
  mov pipe_fds, %ebx
  int $0x80
  mov $SYS_close, %eax
  mov pipe_fds+4, %ebx
  int $0x80
  mov $SYS_close, %eax
  mov output_fd, %ebx
  int $0x80
  mov $SYS_close, %eax
  mov input_fd, %ebx
  int $0x80

  mov $SYS_write, %eax
  mov $1, %ebx
  lea success_message, %ecx
  mov $22, %edx
  int $0x80
  cmp $22, %eax
  jne .Lfail_success_write
  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80
  ud2

.Lfail_input_create:              mov $10, %esi; jmp .Lexit
.Lfail_input_write:               mov $11, %esi; jmp .Lexit
.Lfail_output_create:             mov $12, %esi; jmp .Lexit
.Lfail_sendfile32:                mov $13, %esi; jmp .Lexit
.Lfail_sendfile32_offset:         mov $14, %esi; jmp .Lexit
.Lfail_sendfile64_wide:           mov $15, %esi; jmp .Lexit
.Lfail_sendfile64_wide_offset:     mov $16, %esi; jmp .Lexit
.Lfail_sendfile64:                mov $17, %esi; jmp .Lexit
.Lfail_sendfile64_offset:         mov $18, %esi; jmp .Lexit
.Lfail_sendfile32_overflow:       mov $19, %esi; jmp .Lexit
.Lfail_sendfile32_overflow_offset: mov $20, %esi; jmp .Lexit
.Lfail_seek_input:                mov $21, %esi; jmp .Lexit
.Lfail_sendfile_null:             mov $22, %esi; jmp .Lexit
.Lfail_sendfile_null_position:    mov $23, %esi; jmp .Lexit
.Lfail_pipe:                      mov $24, %esi; jmp .Lexit
.Lfail_splice:                    mov $25, %esi; jmp .Lexit
.Lfail_splice_offset:             mov $26, %esi; jmp .Lexit
.Lfail_pipe_read:                 mov $27, %esi; jmp .Lexit
.Lfail_pipe_contents:             mov $28, %esi; jmp .Lexit
.Lfail_copy_range:                mov $29, %esi; jmp .Lexit
.Lfail_copy_offsets:              mov $30, %esi; jmp .Lexit
.Lfail_seek_output:               mov $31, %esi; jmp .Lexit
.Lfail_output_read:               mov $32, %esi; jmp .Lexit
.Lfail_output_contents:           mov $33, %esi; jmp .Lexit
.Lfail_success_write:             mov $34, %esi
.Lexit:
  mov $SYS_close, %eax
  mov input_fd, %ebx
  cmp $-1, %ebx
  je 1f
  int $0x80
1:
  mov $SYS_close, %eax
  mov output_fd, %ebx
  cmp $-1, %ebx
  je 2f
  int $0x80
2:
  mov $SYS_close, %eax
  mov pipe_fds, %ebx
  cmp $-1, %ebx
  je 3f
  int $0x80
3:
  mov $SYS_close, %eax
  mov pipe_fds+4, %ebx
  cmp $-1, %ebx
  je 4f
  int $0x80
4:
  mov %esi, %ebx
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .data
.align 8
input_name:       .asciz "i386-file-transfer-input"
output_name:      .asciz "i386-file-transfer-output"
input_bytes:      .ascii "0123456789"
expected_bytes:  .ascii "234560189"
success_message: .ascii "I386_FILE_TRANSFER_OK\n"
input_fd:         .long -1
output_fd:        .long -1
pipe_fds:         .long -1, -1
send32_offset:    .long 0
send64_offset:    .quad 0
copy_in_offset:   .quad 0
copy_out_offset:  .quad 0
splice_in_offset: .quad 0
pipe_bytes:       .space 2
output_bytes:     .space 9

.section .note.GNU-stack,"",@progbits
