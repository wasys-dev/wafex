# SPDX-License-Identifier: MIT
# Build with:
#   clang --target=i386-linux-gnu -nostdlib -static -Wl,--build-id=none \
#     -Wl,-e,_start test/fixtures/elf-i386-truncate64.S -o /tmp/elf-i386-truncate64
# Exercises x86 truncate64/ftruncate64 with a sparse file larger than 4 GiB.

.equ SYS_exit, 1
.equ SYS_getpid, 20
.equ SYS_unlink, 10
.equ SYS_openat, 295
.equ SYS_close, 6
.equ SYS_ftruncate64, 194
.equ SYS_truncate64, 193
.equ SYS_fstat64, 197
.equ SYS_write, 4

.section .rodata
.Lsuccess:
  .ascii "I386_TRUNCATE64_OK\n"
.set SUCCESS_LENGTH, .-.Lsuccess

.macro TRUNCATE64 low, high
  mov $SYS_truncate64, %eax
  mov $file_path, %ebx
  mov $\low, %ecx
  mov $\high, %edx
  int $0x80
.endm

.macro FTRUNCATE64 low, high
  mov $SYS_ftruncate64, %eax
  mov file_fd, %ebx
  mov $\low, %ecx
  mov $\high, %edx
  int $0x80
.endm

.macro CHECK_SIZE low, high, failure
  mov $SYS_fstat64, %eax
  mov file_fd, %ebx
  lea stat_result, %ecx
  int $0x80
  test %eax, %eax
  jne \failure
  cmpl $\low, stat_result+44
  jne \failure
  cmpl $\high, stat_result+48
  jne \failure
.endm

.section .text
.globl _start
.type _start,@function
_start:
  # Use a process-specific path so concurrent runs do not share a file.
  mov $SYS_getpid, %eax
  int $0x80
  mov %eax, %ecx
  lea path_pid+7, %edi
  mov $8, %edx
.Lpid_hex:
  mov %ecx, %eax
  and $15, %eax
  cmp $10, %eax
  jb .Lpid_digit
  add $('a'-10), %eax
  jmp .Lpid_store
.Lpid_digit:
  add $'0', %eax
.Lpid_store:
  mov %al, (%edi)
  shr $4, %ecx
  dec %edi
  dec %edx
  jnz .Lpid_hex

  # Open a new temporary file (O_LARGEFILE|O_CREAT|O_EXCL|O_RDWR, mode 0600).
  mov $SYS_openat, %eax
  mov $-100, %ebx                 # AT_FDCWD
  mov $file_path, %ecx
  mov $0x80c2, %edx
  mov $0600, %esi
  int $0x80
  test %eax, %eax
  js .Lfail_open
  mov %eax, file_fd

  # ftruncate64 creates a sparse extent above 4 GiB.
  FTRUNCATE64 0x1234, 1
  test %eax, %eax
  jne .Lfail_ftruncate_large
  CHECK_SIZE 0x1234, 1, .Lfail_fstat_large

  # truncate64 uses the owned guest pathname and updates the same file.
  TRUNCATE64 0x2000, 1
  test %eax, %eax
  jne .Lfail_truncate_large
  CHECK_SIZE 0x2000, 1, .Lfail_fstat_truncate

  # Negative lengths are rejected before pathname or descriptor validation.
  mov $SYS_truncate64, %eax
  mov $-1, %ebx
  mov $-1, %ecx
  mov $-1, %edx
  int $0x80
  cmp $-22, %eax                  # EINVAL, before bad pathname EFAULT
  jne .Lfail_truncate_negative

  mov $SYS_truncate64, %eax
  mov $-1, %ebx
  mov $1, %ecx
  xor %edx, %edx
  int $0x80
  cmp $-14, %eax                  # EFAULT for the invalid guest pathname
  jne .Lfail_bad_path

  mov $SYS_ftruncate64, %eax
  mov $-1, %ebx
  mov $-1, %ecx
  mov $-1, %edx
  int $0x80
  cmp $-22, %eax                  # EINVAL before bad descriptor EBADF
  jne .Lfail_ftruncate_negative_badfd

  FTRUNCATE64 -1, -1
  # A negative length remains EINVAL and does not change the valid file.
  cmp $-22, %eax
  jne .Lfail_ftruncate_negative
  CHECK_SIZE 0x2000, 1, .Lfail_size_after_negative

  mov $SYS_ftruncate64, %eax
  mov $-1, %ebx
  mov $7, %ecx
  xor %edx, %edx
  int $0x80
  cmp $-9, %eax                   # EBADF for a nonnegative length
  jne .Lfail_ftruncate_badfd

  FTRUNCATE64 7, 0
  test %eax, %eax
  jne .Lfail_ftruncate_shrink
  CHECK_SIZE 7, 0, .Lfail_fstat_shrink

  mov $SYS_close, %eax
  mov file_fd, %ebx
  int $0x80
  movl $-1, file_fd
  mov $SYS_unlink, %eax
  mov $file_path, %ebx
  int $0x80
  test %eax, %eax
  jne .Lfail_unlink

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

.Lfail_open:                       mov $1, %esi; jmp .Lexit
.Lfail_ftruncate_large:            mov $2, %esi; jmp .Lexit
.Lfail_fstat_large:                mov $3, %esi; jmp .Lexit
.Lfail_truncate_large:             mov $4, %esi; jmp .Lexit
.Lfail_fstat_truncate:             mov $5, %esi; jmp .Lexit
.Lfail_truncate_negative:          mov $6, %esi; jmp .Lexit
.Lfail_bad_path:                   mov $7, %esi; jmp .Lexit
.Lfail_ftruncate_negative_badfd:   mov $8, %esi; jmp .Lexit
.Lfail_ftruncate_negative:         mov $9, %esi; jmp .Lexit
.Lfail_size_after_negative:        mov $10, %esi; jmp .Lexit
.Lfail_ftruncate_badfd:            mov $11, %esi; jmp .Lexit
.Lfail_ftruncate_shrink:           mov $12, %esi; jmp .Lexit
.Lfail_fstat_shrink:               mov $13, %esi; jmp .Lexit
.Lfail_unlink:                     mov $14, %esi; jmp .Lexit
.Lfail_write_marker:               mov $15, %esi
.Lexit:
  mov $SYS_close, %eax
  mov file_fd, %ecx
  cmp $-1, %ecx
  je 1f
  mov %ecx, %ebx
  int $0x80
1:
  mov $SYS_unlink, %eax
  mov $file_path, %ebx
  int $0x80
  mov $SYS_exit, %eax
  mov %esi, %ebx
  int $0x80
  ud2
.size _start, .-_start

.section .data
.balign 4
file_path:
  .ascii "/tmp/i386-truncate64-"
path_pid:
  .ascii "00000000\0"
file_fd:
  .long -1

.section .bss
.balign 8
stat_result:
  .space 96

.section .note.GNU-stack,"",@progbits
