# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-fd-controls.S -o /tmp/elf-fd-controls && /tmp/elf-fd-controls
.global _start
.section .text
_start:
  # pipe2, write, and FIONREAD report the complete unread byte count.
  mov $293, %eax                # __NR_pipe2
  lea pipe_fds(%rip), %rdi
  xor %esi, %esi                 # flags = 0
  syscall
  test %rax, %rax
  js fail_pipe
  mov pipe_fds(%rip), %r12d
  mov pipe_fds+4(%rip), %r13d

  mov $1, %eax                   # __NR_write
  mov %r13d, %edi
  lea pipe_payload(%rip), %rsi
  mov $4, %edx
  syscall
  cmp $4, %rax
  jne fail_pipe_write

  mov $16, %eax                  # __NR_ioctl
  mov %r12d, %edi
  mov $0x541B, %esi              # FIONREAD
  lea unread_bytes(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_fionread
  cmpq $4, unread_bytes(%rip)
  jne fail_fionread_count

  mov $0, %eax                   # __NR_read: drain the pipe
  mov %r12d, %edi
  lea pipe_readback(%rip), %rsi
  mov $4, %edx
  syscall
  cmp $4, %rax
  jne fail_pipe_read
  mov pipe_readback(%rip), %eax
  cmp pipe_payload(%rip), %eax
  jne fail_pipe_contents

  movl $1, nonblock_value(%rip)
  mov $16, %eax                  # __NR_ioctl
  mov %r12d, %edi
  mov $0x5421, %esi              # FIONBIO
  lea nonblock_value(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_fionbio

  mov $0, %eax                   # empty nonblocking read -> -EAGAIN
  mov %r12d, %edi
  lea pipe_readback(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $-11, %rax
  jne fail_nonblocking_read

  mov $72, %eax                  # __NR_fcntl
  mov %r12d, %edi
  mov $3, %esi                   # F_GETFL
  xor %edx, %edx
  syscall
  test %rax, %rax
  js fail_getfl
  test $0x800, %eax              # O_NONBLOCK
  jz fail_getfl_nonblock

  # Use two independent opens so F_OFD_GETLK can observe the POSIX lock.
  mov $3, %eax                   # __NR_close
  mov %r12d, %edi
  syscall
  mov $3, %eax
  mov %r13d, %edi
  syscall

  mov $87, %eax                  # __NR_unlink; remove a stale prior run
  lea lock_path(%rip), %rdi
  syscall
  mov $2, %eax                   # __NR_open
  lea lock_path(%rip), %rdi
  mov $0x242, %esi               # O_CREAT | O_TRUNC | O_RDWR
  mov $0600, %edx
  syscall
  test %rax, %rax
  js fail_open
  mov %eax, %r14d

  mov $2, %eax                   # independent open description
  lea lock_path(%rip), %rdi
  mov $2, %esi                   # O_RDWR
  xor %edx, %edx
  syscall
  test %rax, %rax
  js fail_open_second
  mov %eax, %r15d

  # F_DUPFD_QUERY receives a scalar descriptor number, not a guest pointer.
  # A dup shares the same open file description; a separate open of the same
  # inode does not. F_CREATED_QUERY has no third argument.
  mov $32, %eax                  # __NR_dup
  mov %r14d, %edi
  syscall
  test %rax, %rax
  js fail_dup_query_setup
  mov %eax, %ebx

  mov $72, %eax                   # __NR_fcntl
  mov %r14d, %edi
  mov $1027, %esi                 # F_DUPFD_QUERY
  mov %ebx, %edx
  syscall
  cmp $1, %rax
  jne fail_dup_query_same

  mov $72, %eax
  mov %r14d, %edi
  mov $1027, %esi
  mov %r15d, %edx
  syscall
  test %rax, %rax                 # same inode, distinct open description
  jne fail_dup_query_independent

  mov $72, %eax
  mov %r14d, %edi
  mov $1027, %esi
  mov %r14d, %edx                 # self-query
  syscall
  cmp $1, %rax
  jne fail_dup_query_self

  mov $72, %eax
  mov %r14d, %edi
  mov $1027, %esi
  mov $1, %edx
  shl $32, %rdx
  or %rbx, %rdx                   # kernel int conversion keeps low fd bits
  syscall
  cmp $1, %rax
  jne fail_dup_query_high_bits

  mov $72, %eax
  mov %r14d, %edi
  mov $1027, %esi
  mov %rbx, %rdx
  bts $63, %rdx                   # signed machine-word bit still truncates to fd
  syscall
  cmp $1, %rax
  jne fail_dup_query_sign_bit

  mov $72, %eax
  mov %r14d, %edi
  mov $1027, %esi
  mov $-1, %edx
  syscall
  cmp $-9, %rax                   # invalid compared fd -> EBADF
  jne fail_dup_query_bad_target

  mov $72, %eax
  mov $-1, %edi                   # invalid primary descriptor -> EBADF
  mov $1027, %esi
  mov %r14d, %edx
  syscall
  cmp $-9, %rax
  jne fail_dup_query_bad_source

  mov $72, %eax
  mov %r14d, %edi
  mov $1028, %esi                 # F_CREATED_QUERY, no argument
  syscall
  cmp $1, %rax
  jne fail_created_query_created

  mov $72, %eax
  mov %r15d, %edi
  mov $1028, %esi
  syscall
  test %rax, %rax                 # opened existing path, not newly created
  jne fail_created_query_existing

  mov $72, %eax                  # __NR_fcntl
  mov %r14d, %edi
  mov $6, %esi                   # F_SETLK
  lea set_lock(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_setlk

  mov $39, %eax                  # __NR_getpid, expected lock owner
  syscall
  mov %eax, %ebp
  mov $72, %eax                  # __NR_fcntl
  mov %r15d, %edi
  mov $36, %esi                  # F_OFD_GETLK
  lea query_lock(%rip), %rdx
  syscall
  test %rax, %rax
  js fail_ofd_getlk
  cmpw $1, query_lock(%rip)      # conflicting F_WRLCK
  jne fail_lock_type
  cmpq $0, query_lock+8(%rip)    # l_start
  jne fail_lock_start
  cmpq $16, query_lock+16(%rip)  # l_len
  jne fail_lock_length
  cmpl %ebp, query_lock+24(%rip) # l_pid of the POSIX lock owner
  jne fail_lock_pid

  # Release and remove the file, then report the unique success token.
  movw $2, set_lock(%rip)        # F_UNLCK
  mov $72, %eax
  mov %r14d, %edi
  mov $6, %esi
  lea set_lock(%rip), %rdx
  syscall
  mov $3, %eax
  mov %r15d, %edi
  syscall
  mov $3, %eax
  mov %r14d, %edi
  syscall
  mov $87, %eax
  lea lock_path(%rip), %rdi
  syscall

  mov $1, %eax                   # __NR_write
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax                  # __NR_exit
  mov $7, %edi
  syscall
  ud2

fail_pipe:               mov $21, %edi; jmp .Lfail
fail_pipe_write:         mov $22, %edi; jmp .Lfail
fail_fionread:           mov $23, %edi; jmp .Lfail
fail_fionread_count:     mov $24, %edi; jmp .Lfail
fail_pipe_read:          mov $25, %edi; jmp .Lfail
fail_pipe_contents:      mov $26, %edi; jmp .Lfail
fail_fionbio:            mov $27, %edi; jmp .Lfail
fail_nonblocking_read:   mov $28, %edi; jmp .Lfail
fail_getfl:              mov $29, %edi; jmp .Lfail
fail_getfl_nonblock:     mov $30, %edi; jmp .Lfail
fail_open:               mov $31, %edi; jmp .Lfail
fail_open_second:        mov $32, %edi; jmp .Lfail
fail_setlk:              mov $33, %edi; jmp .Lfail
fail_ofd_getlk:          mov $34, %edi; jmp .Lfail
fail_lock_type:          mov $35, %edi; jmp .Lfail
fail_lock_start:         mov $36, %edi; jmp .Lfail
fail_lock_length:        mov $37, %edi; jmp .Lfail
fail_lock_pid:           mov $38, %edi; jmp .Lfail
fail_dup_query_setup:    mov $39, %edi; jmp .Lfail
fail_dup_query_same:     mov $40, %edi; jmp .Lfail
fail_dup_query_independent: mov $41, %edi; jmp .Lfail
fail_dup_query_self:     mov $42, %edi; jmp .Lfail
fail_dup_query_high_bits: mov $43, %edi; jmp .Lfail
fail_dup_query_bad_target: mov $44, %edi; jmp .Lfail
fail_dup_query_bad_source: mov $45, %edi; jmp .Lfail
fail_created_query_created: mov $46, %edi; jmp .Lfail
fail_created_query_existing: mov $47, %edi; jmp .Lfail
fail_dup_query_sign_bit:   mov $48, %edi
.Lfail:
  mov %edi, %r10d
  mov $60, %eax
  mov %r10d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
pipe_payload:
  .ascii "pipe"
success_message:
  .ascii "FD_CONTROLS_OK\n"
success_message_end:
lock_path:
  .asciz "/tmp/fex-fd-controls.lock"

.section .data
.balign 8
set_lock:
  .word 1                         # F_WRLCK (changed to F_UNLCK for cleanup)
  .word 0                         # SEEK_SET
  .long 0                         # padding
  .quad 0                         # l_start
  .quad 16                        # l_len
  .long 0                         # l_pid
  .long 0                         # padding
query_lock:
  .word 1                         # requested F_WRLCK
  .word 0                         # SEEK_SET
  .long 0
  .quad 0
  .quad 16
  .long 0
  .long 0

.section .bss
.balign 8
pipe_fds:       .zero 8
unread_bytes:   .zero 8
pipe_readback:  .zero 8
nonblock_value: .zero 4

.section .note.GNU-stack,"",@progbits
