# SPDX-License-Identifier: MIT
# Build with:
#   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
#     -Wl,-e,_start test/fixtures/elf-i386-llseek.S -o /tmp/elf-i386-llseek
# Exercises the 32-bit _llseek result-pointer ABI with a sparse memfd.

.equ SYS_write, 4
.equ SYS_close, 6
.equ SYS__llseek, 140
.equ SYS_memfd_create, 356
.equ SYS_exit, 1

.equ SEEK_SET, 0
.equ SEEK_CUR, 1
.equ SEEK_END, 2

.section .rodata
.Lsuccess:
  .ascii "I386_LLSEEK_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess
.Lmemfd_name:
  .asciz "i386-llseek-sparse"
.Lbyte:
  .byte 'X'

.macro LLS_SEEK high, low, output, whence
  mov $SYS__llseek, %eax
  mov file_fd, %ebx
  mov \high, %ecx
  mov \low, %edx
  lea \output, %esi
  mov $\whence, %edi
  int $0x80
.endm

.section .text
.globl _start
.type _start,@function
_start:
  # Create a sparse file without allocating its multi-gigabyte range.
  mov $SYS_memfd_create, %eax
  lea .Lmemfd_name, %ebx
  mov $1, %ecx                    # MFD_CLOEXEC
  int $0x80
  test %eax, %eax
  js .Lfail_memfd
  mov %eax, file_fd

  # _llseek can address offsets above the signed 32-bit range.
  LLS_SEEK $1, $0x1234, result, SEEK_SET
  test %eax, %eax
  jne .Lfail_seek_wide
  cmpl $0x1234, result
  jne .Lfail_seek_wide_result
  cmpl $1, result+4
  jne .Lfail_seek_wide_result

  # A one-byte write creates a sparse file whose end is also above 4 GiB.
  mov $SYS_write, %eax
  mov file_fd, %ebx
  lea .Lbyte, %ecx
  mov $1, %edx
  int $0x80
  cmp $1, %eax
  jne .Lfail_write_sparse

  # Negative SEEK_CUR offsets remain signed 64-bit values.
  LLS_SEEK $-1, $-0x234, result, SEEK_CUR
  test %eax, %eax
  jne .Lfail_seek_cur
  cmpl $0x1001, result
  jne .Lfail_seek_cur_result
  cmpl $1, result+4
  jne .Lfail_seek_cur_result

  # Negative SEEK_END offsets are relative to the sparse file's true EOF.
  LLS_SEEK $-1, $-5, result, SEEK_END
  test %eax, %eax
  jne .Lfail_seek_end
  cmpl $0x1230, result
  jne .Lfail_seek_end_result
  cmpl $1, result+4
  jne .Lfail_seek_end_result

  # A bad result pointer is checked after lseek; the OFD position remains
  # advanced even though the syscall reports EFAULT.
  mov $SYS__llseek, %eax
  mov file_fd, %ebx
  mov $2, %ecx
  mov $0x42, %edx
  mov $-1, %esi
  mov $SEEK_SET, %edi
  int $0x80
  cmp $-14, %eax                  # EFAULT
  jne .Lfail_bad_result
  LLS_SEEK $0, $0, result, SEEK_CUR
  test %eax, %eax
  jne .Lfail_query_position
  cmpl $0x42, result
  jne .Lfail_position_changed
  cmpl $2, result+4
  jne .Lfail_position_changed

  # Invalid whence and fd errors must take precedence over the result pointer.
  mov $SYS__llseek, %eax
  mov file_fd, %ebx
  xor %ecx, %ecx
  xor %edx, %edx
  mov $-1, %esi
  mov $0x7fffffff, %edi
  int $0x80
  cmp $-22, %eax                  # EINVAL
  jne .Lfail_bad_whence

  mov $SYS__llseek, %eax
  mov $-1, %ebx
  xor %ecx, %ecx
  xor %edx, %edx
  mov $-1, %esi
  mov $SEEK_SET, %edi
  int $0x80
  cmp $-9, %eax                   # EBADF
  jne .Lfail_bad_fd

  mov $SYS_close, %eax
  mov file_fd, %ebx
  int $0x80

  mov $SYS_write, %eax
  mov $1, %ebx
  lea .Lsuccess, %ecx
  mov $SUCCESS_LENGTH, %edx
  int $0x80
  cmp $SUCCESS_LENGTH, %eax
  jne .Lfail_write_marker
  mov $SYS_exit, %eax
  mov $7, %ebx
  int $0x80
  ud2

.Lfail_memfd:               mov $1, %ebx; jmp .Lexit
.Lfail_seek_wide:           mov $2, %ebx; jmp .Lexit
.Lfail_seek_wide_result:    mov $3, %ebx; jmp .Lexit
.Lfail_write_sparse:        mov $4, %ebx; jmp .Lexit
.Lfail_seek_cur:            mov $5, %ebx; jmp .Lexit
.Lfail_seek_cur_result:     mov $6, %ebx; jmp .Lexit
.Lfail_seek_end:            mov $7, %ebx; jmp .Lexit
.Lfail_seek_end_result:     mov $8, %ebx; jmp .Lexit
.Lfail_bad_result:          mov $9, %ebx; jmp .Lexit
.Lfail_query_position:      mov $10, %ebx; jmp .Lexit
.Lfail_position_changed:    mov $11, %ebx; jmp .Lexit
.Lfail_bad_whence:          mov $12, %ebx; jmp .Lexit
.Lfail_bad_fd:              mov $13, %ebx; jmp .Lexit
.Lfail_write_marker:        mov $14, %ebx
.Lexit:
  mov $SYS_close, %eax
  mov file_fd, %ecx
  cmp $-1, %ecx
  je 1f
  mov %ecx, %ebx
  int $0x80
1:
  mov $SYS_exit, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .bss
.balign 8
result:
  .quad 0

.section .data
.balign 4
file_fd:
  .long -1

.section .note.GNU-stack,"",@progbits
