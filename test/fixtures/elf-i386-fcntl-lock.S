// SPDX-License-Identifier: MIT
// Build with: clang --target=i386-linux-gnu -nostdlib -static \
//   -Wl,--build-id=none test/fixtures/elf-i386-fcntl-lock.S -o /tmp/elf-i386-fcntl-lock

.section .text
.globl _start
.type _start,@function
_start:
  // Create an anonymous file and reopen its procfs descriptor to get a
  // distinct open file description for OFD lock conflict checks.
  movl $356, %eax               // __NR_memfd_create
  movl $memfd_name, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_memfd
  movl %eax, fd_a

  // Format /proc/self/fd/<fd> as a fixed-width decimal string.
  leal fd_path+24, %edi
  movl $10, %ecx
.Lformat_fd:
  xorl %edx, %edx
  movl $10, %ebx
  divl %ebx
  addb $'0', %dl
  decl %edi
  movb %dl, (%edi)
  loop .Lformat_fd
  movl %edi, %esi
  leal fd_path+23, %ecx
.Ltrim_fd_zeros:
  cmpb $'0', (%esi)
  jne .Lcompact_fd
  cmpl %ecx, %esi
  je .Lcompact_fd
  incl %esi
  jmp .Ltrim_fd_zeros
.Lcompact_fd:
  leal fd_path+14, %edi
.Lcopy_fd_digits:
  movb (%esi), %dl
  movb %dl, (%edi)
  incl %esi
  incl %edi
  testb %dl, %dl
  jne .Lcopy_fd_digits

  movl $295, %eax               // __NR_openat
  movl $-100, %ebx              // AT_FDCWD
  movl $fd_path, %ecx
  movl $2, %edx                 // O_RDWR
  xorl %esi, %esi
  int $0x80
  testl %eax, %eax
  js .Lfail_open
  movl %eax, fd_b

  // fcntl64 F_OFD_SETLK takes the packed 24-byte flock64 layout.
  movl $221, %eax               // __NR_fcntl64
  movl fd_a, %ebx
  movl $37, %ecx                // F_OFD_SETLK
  movl $wide_lock, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_ofd_set

  // A second open description sees the conflicting OFD lock and its full
  // 64-bit byte offset through F_OFD_GETLK.
  movl $221, %eax
  movl fd_b, %ebx
  movl $36, %ecx                // F_OFD_GETLK
  movl $wide_query, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_ofd_get
  cmpl $1, wide_query
  jne .Lfail_ofd_type
  cmpl $0x80000000, wide_query+4
  jne .Lfail_ofd_whence
  cmpl $1, wide_query+12
  jne .Lfail_ofd_len
  cmpl $-1, wide_query+20
  jne .Lfail_ofd_pid

  // fcntl64's historical F_GETLK64 command (12) uses the same 24-byte
  // layout, but maps to the host F_GETLK command.
  movl $221, %eax
  movl fd_b, %ebx
  movl $12, %ecx                // F_GETLK64
  movl $wide_query_legacy64, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_fcntl64_get
  cmpl $0x80000000, wide_query_legacy64+4
  jne .Lfail_fcntl64_get_offset

  // The legacy 16-byte F_GETLK query overlaps the same lock, but its result
  // start cannot fit in signed 32-bit off_t and must return EOVERFLOW.
  movl $55, %eax                // __NR_fcntl
  movl fd_b, %ebx
  movl $5, %ecx                 // F_GETLK
  movl $old_query, %edx
  int $0x80
  cmpl $-75, %eax               // -EOVERFLOW
  jne .Lfail_old_overflow

  // Release the high-offset lock, then create a wide lock whose length must
  // be clamped when returned through the legacy structure.
  movw $2, wide_lock            // F_UNLCK
  movl $221, %eax
  movl fd_a, %ebx
  movl $37, %ecx
  movl $wide_lock, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_ofd_unlock

  movw $1, wide_lock            // F_WRLCK
  movl $0, wide_lock+4
  movl $0, wide_lock+8
  movl $0x80000000, wide_lock+12 // l_len = INT32_MAX + 1
  movl $221, %eax
  movl fd_a, %ebx
  movl $37, %ecx
  movl $wide_lock, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_long_set

  movl $55, %eax                // __NR_fcntl, old flock layout
  movl fd_b, %ebx
  movl $5, %ecx
  movl $old_length_query, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_old_length
  cmpl $1, old_length_query
  jne .Lfail_old_length_type
  cmpl $0x7fffffff, old_length_query+8
  jne .Lfail_old_length_clamp

  movw $2, wide_lock            // Release the wide OFD range lock
  movl $221, %eax
  movl fd_a, %ebx
  movl $37, %ecx
  movl $wide_lock, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_final_unlock

  // fcntl64's F_SETLK64/F_SETLKW64 command values map to the host lock
  // operations while retaining the 24-byte compat_flock64 wire record.
  movw $1, wide_lock
  movl $0, wide_lock+4
  movl $0, wide_lock+8
  movl $4, wide_lock+12
  movl $221, %eax
  movl fd_a, %ebx
  movl $13, %ecx                // F_SETLK64
  movl $wide_lock, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_fcntl64_set
  movw $2, wide_lock            // F_UNLCK
  movl $221, %eax
  movl fd_a, %ebx
  movl $14, %ecx                // F_SETLKW64
  movl $wide_lock, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_fcntl64_unlock

  // Exercise the old 16-byte SETLK/SETLKW encoding with a short local lock,
  // then unlock it. The wide OFD lock is on a separate range.
  movw $1, old_lock
  movw $0, old_lock+2
  movl $0, old_lock+4
  movl $4, old_lock+8
  movl $0, old_lock+12
  movl $55, %eax                // __NR_fcntl
  movl fd_a, %ebx
  movl $6, %ecx                 // F_SETLK
  movl $old_lock, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_old_set

  movw $2, old_lock             // F_UNLCK
  movl $55, %eax
  movl fd_a, %ebx
  movl $7, %ecx                 // F_SETLKW
  movl $old_lock, %edx
  int $0x80
  testl %eax, %eax
  js .Lfail_old_unlock

  movl fd_b, %ebx
  movl $6, %eax                 // close(fd_b)
  int $0x80
  movl $-1, fd_b
  movl fd_a, %ebx
  movl $6, %eax                 // close(fd_a)
  int $0x80
  movl $-1, fd_a

  movl $4, %eax                 // write(1, success, success_len)
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write

  movl $1, %eax                 // exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_memfd:
  movl $11, %ebx
  jmp .Lexit_failure
.Lfail_open:
  movl $12, %ebx
  jmp .Lexit_failure
.Lfail_ofd_set:
  movl $13, %ebx
  jmp .Lexit_failure
.Lfail_ofd_get:
  movl $14, %ebx
  jmp .Lexit_failure
.Lfail_ofd_type:
  movl $15, %ebx
  jmp .Lexit_failure
.Lfail_ofd_whence:
  movl $16, %ebx
  jmp .Lexit_failure
.Lfail_ofd_len:
  movl $17, %ebx
  jmp .Lexit_failure
.Lfail_ofd_pid:
  movl $18, %ebx
  jmp .Lexit_failure
.Lfail_fcntl64_get:
  movl $29, %ebx
  jmp .Lexit_failure
.Lfail_fcntl64_get_offset:
  movl $30, %ebx
  jmp .Lexit_failure
.Lfail_old_overflow:
  movl $19, %ebx
  jmp .Lexit_failure
.Lfail_ofd_unlock:
  movl $20, %ebx
  jmp .Lexit_failure
.Lfail_long_set:
  movl $21, %ebx
  jmp .Lexit_failure
.Lfail_old_length:
  movl $22, %ebx
  jmp .Lexit_failure
.Lfail_old_length_type:
  movl $23, %ebx
  jmp .Lexit_failure
.Lfail_old_length_clamp:
  movl $24, %ebx
  jmp .Lexit_failure
.Lfail_final_unlock:
  movl $25, %ebx
  jmp .Lexit_failure
.Lfail_old_set:
  movl $26, %ebx
  jmp .Lexit_failure
.Lfail_old_unlock:
  movl $27, %ebx
  jmp .Lexit_failure
.Lfail_fcntl64_set:
  movl $31, %ebx
  jmp .Lexit_failure
.Lfail_fcntl64_unlock:
  movl $32, %ebx
  jmp .Lexit_failure
.Lfail_write:
  movl $28, %ebx
.Lexit_failure:
  pushl %ebx
  // Closing either open file description releases its locks on failure.
  cmpl $0, fd_b
  jl .Lclose_a
  movl fd_b, %ebx
  movl $6, %eax
  int $0x80
.Lclose_a:
  cmpl $0, fd_a
  jl .Lexit
  movl fd_a, %ebx
  movl $6, %eax
  int $0x80
.Lexit:
  popl %ebx
  movl $1, %eax
  int $0x80

.size _start, .-_start

.section .rodata
memfd_name:
  .asciz "fcntl-lock-test"
success:
  .ascii "I386_FCNTL_LOCK_OK\n"
.set success_len, . - success

.section .data
.align 4
fd_a:
  .long -1
fd_b:
  .long -1
fd_path:
  .ascii "/proc/self/fd/"
  .zero 10
  .byte 0

// compat_flock64: short type/whence, packed s64 start/len, s32 pid.
.align 4
wide_lock:
  .short 1, 0
  .quad 0x80000000
  .quad 1
  .long 0
wide_query:
  .short 1, 0
  .quad 0x7fffffff
  .quad 2
  .long 0
wide_query_legacy64:
  .short 1, 0
  .quad 0x7fffffff
  .quad 2
  .long 0

// compat_flock: short type/whence, s32 start/len/pid.
old_query:
  .short 1, 0
  .long 0x7fffffff
  .long 2
  .long 0
old_length_query:
  .short 1, 0
  .long 0
  .long 1
  .long 0
old_lock:
  .short 0, 0
  .long 0
  .long 0
  .long 0

.section .note.GNU-stack,"",@progbits
