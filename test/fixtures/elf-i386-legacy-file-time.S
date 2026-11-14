# SPDX-License-Identifier: MIT
# Exercise the i386 utime/utimes/futimesat time32 input layouts.

.section .text
.globl _start
.type _start,@function
_start:
  # Make a per-process pathname so concurrent runs do not share a file.
  movl $20, %eax                    # getpid
  int $0x80
  movl %eax, %ecx
  leal file_pid+7, %edi
  movl $8, %edx
.Lmake_file_pid:
  movl %ecx, %eax
  andl $15, %eax
  cmpl $10, %eax
  jb .Lfile_digit
  addl $('a'-10), %eax
  jmp .Lstore_file_digit
.Lfile_digit:
  addl $'0', %eax
.Lstore_file_digit:
  movb %al, (%edi)
  shrl $4, %ecx
  decl %edi
  decl %edx
  jnz .Lmake_file_pid

  # Open our file with O_CREAT|O_EXCL|O_RDWR.
  movl $295, %eax                   # openat
  movl $-100, %ebx                  # AT_FDCWD
  movl $file_path, %ecx
  movl $0xc2, %edx
  movl $0600, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_open
  movl %eax, file_fd

  # utime(path, {actime, modtime}); both are signed 32-bit seconds.
  movl $30, %eax                    # utime
  movl $file_path, %ebx
  movl $utimbuf_value, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_utime
  movl $12345, expected_atime_sec
  movl $0, expected_atime_nsec
  movl $12346, expected_mtime_sec
  movl $0, expected_mtime_nsec
  call check_times
  testl %eax, %eax
  jnz .Lfail_utime_stat

  # utimes(path, timeval32[2]).
  movl $271, %eax                   # utimes
  movl $file_path, %ebx
  movl $timeval_utimes, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_utimes
  movl $23456, expected_atime_sec
  movl $500000000, expected_atime_nsec
  movl $34567, expected_mtime_sec
  movl $999000, expected_mtime_nsec
  call check_times
  testl %eax, %eax
  jnz .Lfail_utimes_stat

  # futimesat(AT_FDCWD, path, timeval32[2]).
  movl $299, %eax                   # futimesat
  movl $-100, %ebx
  movl $file_path, %ecx
  movl $timeval_futimesat, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_futimesat
  movl $45678, expected_atime_sec
  movl $1000, expected_atime_nsec
  movl $56789, expected_mtime_sec
  movl $999999000, expected_mtime_nsec
  call check_times
  testl %eax, %eax
  jnz .Lfail_futimesat_stat

  # A NULL pathname with an fd is the historical futimesat fd form.
  movl $299, %eax
  movl file_fd, %ebx
  xorl %ecx, %ecx
  movl $timeval_null_path, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_null_path
  movl $67890, expected_atime_sec
  movl $100000000, expected_atime_nsec
  movl $78901, expected_mtime_sec
  movl $1000, expected_mtime_nsec
  call check_times
  testl %eax, %eax
  jnz .Lfail_null_path_stat

  # NULL times means set both timestamps to the current time.
  movl $13, %eax                    # time(NULL)
  xorl %ebx, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_time
  movl %eax, time_before
  movl $271, %eax
  movl $file_path, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_null_times
  movl $195, %eax                   # stat64
  movl $file_path, %ebx
  movl $stat_buffer, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_null_times_stat
  movl stat_buffer+64, %eax         # st_atime seconds
  cmpl time_before, %eax
  jl .Lfail_null_times_stat
  movl stat_buffer+72, %edx         # st_mtime seconds
  cmpl %eax, %edx
  jne .Lfail_null_times_stat
  cmpl $1000000000, stat_buffer+68  # atime nsec
  jae .Lfail_null_times_stat
  cmpl $1000000000, stat_buffer+76  # mtime nsec
  jae .Lfail_null_times_stat

  # Bad time pointers return EFAULT, and invalid usec is rejected before FD lookup.
  movl $30, %eax                    # utime(path, (void*)1)
  movl $file_path, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_bad_utime

  movl $271, %eax                   # utimes(path, (void*)1)
  movl $file_path, %ebx
  movl $1, %ecx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_bad_utimes

  movl $299, %eax                   # invalid usec wins before bad dirfd lookup
  movl $-999, %ebx
  movl $file_path, %ecx
  movl $invalid_timeval, %edx
  int $0x80
  cmpl $-22, %eax
  jne .Lfail_invalid_usec

  movl $299, %eax                   # NULL pathname with AT_FDCWD is EFAULT
  movl $-100, %ebx
  xorl %ecx, %ecx
  xorl %edx, %edx
  int $0x80
  cmpl $-14, %eax
  jne .Lfail_null_at_fdcwd

  movl $6, %eax                     # close(fd)
  movl file_fd, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_close
  movl $10, %eax                    # unlink(path)
  movl $file_path, %ebx
  int $0x80
  testl %eax, %eax
  js .Lfail_unlink

  movl $4, %eax                     # write success token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write
  movl $1, %eax                     # exit(7)
  movl $7, %ebx
  int $0x80

check_times:
  movl $195, %eax                   # stat64
  movl $file_path, %ebx
  movl $stat_buffer, %ecx
  int $0x80
  testl %eax, %eax
  js .Lcheck_bad
  movl expected_atime_sec, %eax
  cmpl %eax, stat_buffer+64
  jne .Lcheck_bad
  movl expected_atime_nsec, %eax
  cmpl %eax, stat_buffer+68
  jne .Lcheck_bad
  movl expected_mtime_sec, %eax
  cmpl %eax, stat_buffer+72
  jne .Lcheck_bad
  movl expected_mtime_nsec, %eax
  cmpl %eax, stat_buffer+76
  jne .Lcheck_bad
  xorl %eax, %eax
  ret
.Lcheck_bad:
  movl $1, %eax
  ret

.Lfail_open:             movl $31, %ebx; jmp .Lfail
.Lfail_utime:            movl $32, %ebx; jmp .Lfail
.Lfail_utime_stat:       movl $33, %ebx; jmp .Lfail
.Lfail_utimes:           movl $34, %ebx; jmp .Lfail
.Lfail_utimes_stat:      movl $35, %ebx; jmp .Lfail
.Lfail_futimesat:         movl $36, %ebx; jmp .Lfail
.Lfail_futimesat_stat:    movl $37, %ebx; jmp .Lfail
.Lfail_null_path:        movl $38, %ebx; jmp .Lfail
.Lfail_null_path_stat:   movl $39, %ebx; jmp .Lfail
.Lfail_time:             movl $40, %ebx; jmp .Lfail
.Lfail_null_times:       movl $41, %ebx; jmp .Lfail
.Lfail_null_times_stat:  movl $42, %ebx; jmp .Lfail
.Lfail_bad_utime:        movl $43, %ebx; jmp .Lfail
.Lfail_bad_utimes:       movl $44, %ebx; jmp .Lfail
.Lfail_invalid_usec:     movl $45, %ebx; jmp .Lfail
.Lfail_null_at_fdcwd:    movl $46, %ebx; jmp .Lfail
.Lfail_close:            movl $47, %ebx; jmp .Lfail
.Lfail_unlink:           movl $48, %ebx; jmp .Lfail
.Lfail_write:            movl $49, %ebx
.Lfail:
  movl $1, %eax
  int $0x80
  ud2
.size _start, .-_start

.section .rodata
.align 4
success:
  .ascii "I386_FILE_TIME_OK\n"
.set success_len, .-success

.section .data
.align 4
file_path:
  .ascii "/tmp/fex-i386-file-time-"
file_pid:
  .ascii "00000000"
  .byte 0
file_fd:
  .long -1
utimbuf_value:
  .long 12345, 12346
timeval_utimes:
  .long 23456, 500000
  .long 34567, 999
timeval_futimesat:
  .long 45678, 1
  .long 56789, 999999
timeval_null_path:
  .long 67890, 100000
  .long 78901, 1
invalid_timeval:
  .long 1, 1000000
  .long 2, 0
time_before:
  .long 0
expected_atime_sec:
  .long 0
expected_atime_nsec:
  .long 0
expected_mtime_sec:
  .long 0
expected_mtime_nsec:
  .long 0

.section .bss
.align 8
stat_buffer:
  .zero 96

.section .note.GNU-stack,"",@progbits
