# Minimal static x86-64 syscall consumer for utime, utimes, and futimesat.
.section .text
.global _start
.type _start,@function
_start:
  mov $257, %eax                     # openat(AT_FDCWD, path, O_CREAT|O_RDWR|O_TRUNC, 0600)
  mov $-100, %edi
  lea file_path(%rip), %rsi
  mov $0x242, %edx
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js fail_open
  mov %eax, %r12d

  mov $132, %eax                     # utime(path, {actime, modtime})
  lea file_path(%rip), %rdi
  lea utimbuf_value(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_utime
  mov $12345, %eax
  mov %eax, %edi
  mov %eax, %esi
  call check_times
  test %eax, %eax
  jnz fail_utime_stat

  mov $235, %eax                     # utimes(path, {timeval, timeval})
  lea file_path(%rip), %rdi
  lea timeval_utimes(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_utimes
  mov $23456, %eax
  mov %eax, %edi
  mov $500000000, %esi               # 500000 usec -> 500000000 nsec
  mov $34567, %edx
  mov $999000, %ecx                  # 999 usec -> 999000 nsec
  call check_times_pair
  test %eax, %eax
  jnz fail_utimes_stat

  mov $261, %eax                     # futimesat(AT_FDCWD, path, timeval[2])
  mov $-100, %edi
  lea file_path(%rip), %rsi
  lea timeval_futimesat(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_futimesat
  mov $45678, %eax
  mov %eax, %edi
  mov $1000, %esi                    # 1 usec -> 1000 nsec
  mov $56789, %edx
  mov $999999000, %ecx               # 999999 usec -> 999999000 nsec
  call check_times_pair
  test %eax, %eax
  jnz fail_futimesat_stat

  mov $261, %eax                     # futimesat(fd, NULL, timeval[2]) updates the open file
  mov %r12d, %edi
  xor %esi, %esi
  lea timeval_null_path(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_null_path
  mov $67890, %eax
  mov %eax, %edi
  mov $100000000, %esi               # 100000 usec -> 100000000 nsec
  mov $78901, %edx
  mov $1000, %ecx
  call check_times_pair
  test %eax, %eax
  jnz fail_null_path_stat

  mov $261, %eax                     # Invalid microseconds win before bad descriptor/path lookup.
  mov $-999, %edi
  lea file_path(%rip), %rsi
  lea invalid_timeval(%rip), %rdx
  syscall
  cmp $-22, %rax
  jne fail_invalid_usec

  mov $3, %eax                       # close(fd)
  mov %r12d, %edi
  syscall
  test %rax, %rax
  js fail_close
  mov $87, %eax                      # unlink(path)
  lea file_path(%rip), %rdi
  syscall
  test %rax, %rax
  js fail_unlink

  mov $1, %eax                       # write(1, token, token_len)
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $20, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall

# check_times(atime_seconds in EDI, mtime_seconds in ESI) for utime.
check_times:
  mov %edi, expected_atime_sec(%rip)
  mov %esi, expected_mtime_sec(%rip)
  mov $332, %eax                     # statx(AT_FDCWD, path, 0, STATX_ATIME|STATX_MTIME, &stx)
  mov $-100, %edi
  lea file_path(%rip), %rsi
  xor %edx, %edx
  mov $0x60, %r10d
  lea statx_buffer(%rip), %r8
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lcheck_times_bad
  mov expected_atime_sec(%rip), %rax
  cmpq %rax, statx_buffer+64(%rip)
  jne .Lcheck_times_bad
  cmpq $0, statx_buffer+72(%rip)
  jne .Lcheck_times_bad
  mov expected_mtime_sec(%rip), %rax
  cmpq %rax, statx_buffer+112(%rip)
  jne .Lcheck_times_bad
  cmpq $0, statx_buffer+120(%rip)
  jne .Lcheck_times_bad
  xor %eax, %eax
  ret
.Lcheck_times_bad:
  mov $1, %eax
  ret

# check_times_pair(atime_seconds in EDI, atime_nsec in ESI,
#                  mtime_seconds in EDX, mtime_nsec in ECX).
check_times_pair:
  mov %edi, expected_atime_sec(%rip)
  mov %esi, expected_atime_nsec(%rip)
  mov %edx, expected_mtime_sec(%rip)
  mov %ecx, expected_mtime_nsec(%rip)
  mov $332, %eax
  mov $-100, %edi
  lea file_path(%rip), %rsi
  xor %edx, %edx
  mov $0x60, %r10d
  lea statx_buffer(%rip), %r8
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  js .Lcheck_pair_bad
  mov expected_atime_sec(%rip), %rax
  cmpq %rax, statx_buffer+64(%rip)
  jne .Lcheck_pair_bad
  mov expected_atime_nsec(%rip), %rax
  cmpq %rax, statx_buffer+72(%rip)
  jne .Lcheck_pair_bad
  mov expected_mtime_sec(%rip), %rax
  cmpq %rax, statx_buffer+112(%rip)
  jne .Lcheck_pair_bad
  mov expected_mtime_nsec(%rip), %rax
  cmpq %rax, statx_buffer+120(%rip)
  jne .Lcheck_pair_bad
  xor %eax, %eax
  ret
.Lcheck_pair_bad:
  mov $1, %eax
  ret

fail_open:             mov $31, %edi; jmp fail
fail_utime:            mov $32, %edi; jmp fail
fail_utime_stat:       mov $33, %edi; jmp fail
fail_utimes:           mov $34, %edi; jmp fail
fail_utimes_stat:      mov $35, %edi; jmp fail
fail_futimesat:        mov $36, %edi; jmp fail
fail_futimesat_stat:   mov $37, %edi; jmp fail
fail_null_path:        mov $38, %edi; jmp fail
fail_null_path_stat:   mov $39, %edi; jmp fail
fail_invalid_usec:     mov $40, %edi; jmp fail
fail_close:            mov $41, %edi; jmp fail
fail_unlink:           mov $42, %edi; jmp fail
fail:
  mov $60, %eax
  syscall

.section .rodata
file_path:
  .asciz "legacy-file-time.tmp"
success_token:
  .ascii "LEGACY_FILE_TIME_OK\n"

.section .data
.align 8
utimbuf_value:
  .quad 12345
  .quad 12345
timeval_utimes:
  .quad 23456
  .quad 500000
  .quad 34567
  .quad 999
timeval_futimesat:
  .quad 45678
  .quad 1
  .quad 56789
  .quad 999999
timeval_null_path:
  .quad 67890
  .quad 100000
  .quad 78901
  .quad 1
invalid_timeval:
  .quad 1
invalid_tv_usec:
  .quad 1000000
  .quad 2
  .quad 0

.section .bss
.align 8
expected_atime_sec:
  .skip 8
expected_atime_nsec:
  .skip 8
expected_mtime_sec:
  .skip 8
expected_mtime_nsec:
  .skip 8
statx_buffer:
  .skip 256
