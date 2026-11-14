# SPDX-License-Identifier: MIT
.global _start
.section .text
_start:
  # Make a process-unique path under /tmp.
  mov $39, %eax                  # __NR_getpid
  syscall
  mov %eax, %r12d
  lea file_pid(%rip), %rdi
  lea hex_digits(%rip), %rsi
  mov $28, %ecx
  mov $8, %r8d
.Lformat_pid:
  mov %r12d, %edx
  shr %cl, %edx
  and $15, %edx
  mov (%rsi,%rdx), %dl
  mov %dl, (%rdi)
  inc %rdi
  sub $4, %ecx
  dec %r8d
  jnz .Lformat_pid

  # Remove a stale path from an earlier crashed run, then create this run's file.
  mov $87, %eax                 # __NR_unlink
  lea file_path(%rip), %rdi
  syscall
  mov $257, %eax                # __NR_openat
  mov $-100, %edi               # AT_FDCWD
  lea file_path(%rip), %rsi
  mov $0x800c2, %edx             # O_CLOEXEC|O_CREAT|O_EXCL|O_RDWR
  mov $0600, %r10d
  syscall
  test %rax, %rax
  js fail_open
  mov %eax, file_fd(%rip)

  # A null path uses the descriptor form; this is not the same as "".
  mov $280, %eax                 # __NR_utimensat
  mov file_fd(%rip), %edi
  xor %esi, %esi                 # pathname = NULL
  lea initial_times(%rip), %rdx
  xor %r10d, %r10d                # flags = 0
  syscall
  test %rax, %rax
  js fail_initial

  # The empty string remains a pathname and is expected to fail with ENOENT.
  mov $280, %eax
  mov file_fd(%rip), %edi
  lea empty_path(%rip), %rsi
  lea initial_times(%rip), %rdx
  xor %r10d, %r10d
  syscall
  cmp $-2, %rax
  jne fail_empty_path

  # A NULL times pointer requests both timestamps be set to the current time.
  mov $280, %eax
  mov file_fd(%rip), %edi
  xor %esi, %esi
  xor %edx, %edx                 # times = NULL
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js fail_null_times
  mov $5, %eax                   # __NR_fstat
  mov file_fd(%rip), %edi
  lea stat_buffer(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_fstat_now
  cmpq $946684801, stat_buffer+88(%rip)  # mtime seconds must be newer than 2000
  jbe fail_null_times_result

  # Restore known timestamps, then exercise UTIME_OMIT and UTIME_NOW.
  mov $280, %eax
  mov file_fd(%rip), %edi
  xor %esi, %esi
  lea initial_times(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js fail_restore
  mov $280, %eax
  mov file_fd(%rip), %edi
  xor %esi, %esi
  lea special_times(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js fail_special
  mov $5, %eax
  mov file_fd(%rip), %edi
  lea stat_buffer(%rip), %rsi
  syscall
  test %rax, %rax
  js fail_fstat_special
  cmpq $946684800, stat_buffer+72(%rip)  # omitted atime is unchanged
  jne fail_omit
  cmpq $123456789, stat_buffer+80(%rip)
  jne fail_omit
  cmpq $946684801, stat_buffer+88(%rip)  # mtime was updated to NOW
  jbe fail_now

  mov $3, %eax                   # __NR_close
  mov file_fd(%rip), %edi
  syscall
  movl $-1, file_fd(%rip)
  mov $87, %eax
  lea file_path(%rip), %rdi
  syscall

  mov $1, %eax
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

fail_open:            mov $21, %edi; jmp .Lfail
fail_initial:         mov $22, %edi; jmp .Lfail
fail_empty_path:      mov $23, %edi; jmp .Lfail
fail_null_times:      mov $24, %edi; jmp .Lfail
fail_fstat_now:       mov $25, %edi; jmp .Lfail
fail_null_times_result: mov $26, %edi; jmp .Lfail
fail_restore:         mov $27, %edi; jmp .Lfail
fail_special:         mov $28, %edi; jmp .Lfail
fail_fstat_special:   mov $29, %edi; jmp .Lfail
fail_omit:            mov $30, %edi; jmp .Lfail
fail_now:             mov $31, %edi
.Lfail:
  mov %edi, %r13d
  mov file_fd(%rip), %edi
  cmp $-1, %edi
  je .Lcleanup_unlink
  mov $3, %eax
  syscall
.Lcleanup_unlink:
  mov $87, %eax
  lea file_path(%rip), %rdi
  syscall
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r13d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
hex_digits:
  .ascii "0123456789abcdef"
empty_path:
  .byte 0
initial_times:
  .quad 946684800, 123456789, 946684801, 234567890
special_times:
  .quad 0, 1073741822, 0, 1073741823  # UTIME_OMIT, UTIME_NOW
success_message:
  .ascii "UTIMENS_OK\n"
success_message_end:
failure_message:
  .ascii "UTIMENS_FAIL\n"
failure_message_end:

.section .data
file_path:
  .ascii "/tmp/fex-utimens-"
file_pid:
  .ascii "00000000\0"
.balign 4
file_fd:
  .long -1

.section .bss
.balign 8
stat_buffer:
  .zero 144

.section .note.GNU-stack,"",@progbits
