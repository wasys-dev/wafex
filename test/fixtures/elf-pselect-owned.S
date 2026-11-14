# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-pselect-owned.S -o /tmp/elf-pselect-owned && /tmp/elf-pselect-owned
.global _start
.type _start,@function

.set GUEST_BASE, 0x400000000000

.section .text
_start:
  # Ensure the high descriptor used below is available. Keep the dynamic-fd
  # coverage when the process soft limit is low; report a distinct reason if
  # the hard limit cannot accommodate this test.
  mov $302, %eax                 # __NR_prlimit64
  xor %edi, %edi                 # pid = current process
  mov $7, %esi                   # RLIMIT_NOFILE
  xor %edx, %edx                 # new_limit = NULL
  lea old_nofile_limit(%rip), %r10
  syscall
  test %rax, %rax
  jne fail_limit_query
  cmpq $2048, old_nofile_limit(%rip)
  jae .Llimit_ready
  cmpq $2048, old_nofile_limit+8(%rip)
  jb fail_fd_limit
  movq $2048, new_nofile_limit(%rip)
  mov old_nofile_limit+8(%rip), %rax
  mov %rax, new_nofile_limit+8(%rip)
  mov $302, %eax
  xor %edi, %edi
  mov $7, %esi
  lea new_nofile_limit(%rip), %rdx
  xor %r10d, %r10d               # old_limit = NULL
  syscall
  test %rax, %rax
  jne fail_limit_raise
.Llimit_ready:
  # Keep all pselect6 input and output pointers in a guest mapping well above
  # the Wasm linear-memory address range.
  mov $9, %eax
  movabs $GUEST_BASE, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d           # MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $GUEST_BASE, %r12
  cmp %r12, %rax
  jne fail_mapping

  # Create a readable pipe and leave one byte pending.
  mov $22, %eax                  # __NR_pipe
  lea pipe_fds(%rip), %rdi
  syscall
  test %rax, %rax
  jne fail_pipe
  mov pipe_fds(%rip), %eax
  mov %eax, %r13d                # read fd
  mov pipe_fds+4(%rip), %edi
  lea pipe_byte(%rip), %rsi
  mov $1, %edx
  mov $1, %eax                   # __NR_write
  syscall
  cmp $1, %rax
  jne fail_pipe_write

  # Force the selected descriptor above libc FD_SETSIZE so the fdset spans
  # multiple kernel words and must be sized dynamically from nfds.
  mov $72, %eax                  # __NR_fcntl
  mov pipe_fds(%rip), %edi
  xor %esi, %esi                 # F_DUPFD
  mov $1100, %edx
  syscall
  cmp $1100, %eax
  jl fail_duplicate_fd
  mov %eax, %r13d                # selected high read fd

  # FD set, one-second timespec, and sigset_argpack all live in guest memory.
  mov %r13, %rcx
  btsq %rcx, (%r12)
  movq $1, 256(%r12)             # timeout.tv_sec = 1
  movq $0, 264(%r12)             # timeout.tv_nsec = 0
  lea 288(%r12), %rax
  mov %rax, 272(%r12)            # sigset_argpack.sigset
  movq $8, 280(%r12)             # kernel x86-64 sigset size
  movq $0x200, 288(%r12)        # temporarily block SIGUSR1

  mov $270, %eax                 # __NR_pselect6
  lea 1(%r13), %edi              # nfds
  mov %r12, %rsi                 # readfds
  xor %edx, %edx                 # writefds = NULL
  xor %r10d, %r10d               # exceptfds = NULL
  lea 256(%r12), %r8              # timeout
  lea 272(%r12), %r9              # sigset_argpack
  syscall
  cmp $1, %rax
  jne fail_ready_result
  btq %r13, (%r12)
  jnc fail_readfd_not_set
  cmpq $0, 256(%r12)             # remaining timeout is below one second
  jne fail_timeout_seconds
  cmpq $1000000000, 264(%r12)
  jae fail_timeout_nanoseconds

  # The temporary signal mask must have been restored by pselect6.
  mov $14, %eax                  # __NR_rt_sigprocmask
  mov $2, %edi                   # SIG_SETMASK; null set only queries
  xor %esi, %esi
  lea old_sigmask(%rip), %rdx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne fail_sigmask_query
  testq $0x200, old_sigmask(%rip)
  jnz fail_sigmask_not_restored

  # A nonzero timeout with no fds waits to expiration and is written back as
  # zero by the Linux pselect6 syscall ABI.
  movq $0, 256(%r12)
  movq $2000000, 264(%r12)
  mov $270, %eax
  xor %edi, %edi
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  lea 256(%r12), %r8
  xor %r9d, %r9d                 # sigarg = NULL
  syscall
  test %rax, %rax
  jne fail_timeout_result
  cmpq $0, 256(%r12)
  jne fail_timeout_not_zero
  cmpq $0, 264(%r12)
  jne fail_timeout_not_zero

  # Invalid non-null sigset sizes are rejected before the timeout is copied
  # back. The mask address itself is intentionally invalid to test that order.
  movq $1, 256(%r12)
  movq $0, 264(%r12)
  movabs $0xdeadbeef, %rax
  mov %rax, 272(%r12)
  movq $16, 280(%r12)
  mov $270, %eax
  xor %edi, %edi
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  lea 256(%r12), %r8
  lea 272(%r12), %r9
  syscall
  cmp $-22, %rax                 # -EINVAL
  jne fail_bad_sigset_size
  cmpq $1, 256(%r12)
  jne fail_invalid_timeout_changed
  cmpq $0, 264(%r12)
  jne fail_invalid_timeout_changed

  # Linux reports an fdset input fault after the temporary mask has been
  # installed and still runs poll_select_finish for a nonzero timeout.
  movq $0, 256(%r12)
  movq $2000000, 264(%r12)
  mov $270, %eax
  mov $1, %edi
  movabs $0xdeadbeef, %rsi       # invalid readfds
  xor %edx, %edx
  xor %r10d, %r10d
  lea 256(%r12), %r8
  xor %r9d, %r9d
  syscall
  cmp $-14, %rax                 # -EFAULT
  jne fail_bad_fdset
  cmpq $0, 256(%r12)
  jne fail_bad_fdset_timeout
  cmpq $2000000, 264(%r12)
  ja fail_bad_fdset_timeout

  mov $3, %eax                   # __NR_close
  mov %r13d, %edi
  syscall
  test %rax, %rax
  jne fail_close_duplicate
  mov $3, %eax
  mov pipe_fds(%rip), %edi
  syscall
  test %rax, %rax
  jne fail_close_read
  mov $3, %eax
  mov pipe_fds+4(%rip), %edi
  syscall
  test %rax, %rax
  jne fail_close_write
  mov $11, %eax                  # __NR_munmap
  mov %r12, %rdi
  mov $4096, %esi
  syscall
  test %rax, %rax
  jne fail_unmap

  mov $1, %eax
  mov $1, %edi
  lea success_message(%rip), %rsi
  mov $success_message_end-success_message, %edx
  syscall
  mov $60, %eax
  mov $7, %edi
  syscall
  ud2

fail_fd_limit:
  mov $1, %eax
  mov $1, %edi
  lea fd_limit_message(%rip), %rsi
  mov $fd_limit_message_end-fd_limit_message, %edx
  syscall
  mov $60, %eax
  mov $44, %edi
  syscall
  ud2

fail_mapping:                    mov $21, %edi; jmp .Lfail
fail_pipe:                       mov $22, %edi; jmp .Lfail
fail_pipe_write:                 mov $23, %edi; jmp .Lfail
fail_ready_result:               mov $24, %edi; jmp .Lfail
fail_readfd_not_set:             mov $25, %edi; jmp .Lfail
fail_timeout_seconds:            mov $26, %edi; jmp .Lfail
fail_timeout_nanoseconds:        mov $27, %edi; jmp .Lfail
fail_sigmask_query:              mov $28, %edi; jmp .Lfail
fail_sigmask_not_restored:        mov $29, %edi; jmp .Lfail
fail_timeout_result:             mov $30, %edi; jmp .Lfail
fail_timeout_not_zero:           mov $31, %edi; jmp .Lfail
fail_bad_sigset_size:            mov $32, %edi; jmp .Lfail
fail_invalid_timeout_changed:    mov $33, %edi; jmp .Lfail
fail_close_read:                 mov $34, %edi; jmp .Lfail
fail_close_write:                mov $35, %edi; jmp .Lfail
fail_duplicate_fd:               mov $37, %edi; jmp .Lfail
fail_close_duplicate:            mov $38, %edi; jmp .Lfail
fail_bad_fdset:                  mov $39, %edi; jmp .Lfail
fail_bad_fdset_timeout:          mov $40, %edi; jmp .Lfail
fail_limit_query:                mov $42, %edi; jmp .Lfail
fail_limit_raise:                mov $43, %edi; jmp .Lfail
fail_unmap:                      mov $36, %edi
.Lfail:
  mov %edi, %r15d
  mov $1, %eax
  mov $1, %edi
  lea failure_message(%rip), %rsi
  mov $failure_message_end-failure_message, %edx
  syscall
  mov $60, %eax
  mov %r15d, %edi
  syscall
  ud2
.size _start, .-_start

.section .rodata
success_message:
  .ascii "PSELECT_OWNED_OK\n"
success_message_end:
failure_message:
  .ascii "PSELECT_OWNED_FAIL\n"
failure_message_end:
fd_limit_message:
  .ascii "PSELECT_HIGHFD_LIMIT_UNAVAILABLE\n"
fd_limit_message_end:
pipe_byte:
  .byte 0x5a

.section .bss
.align 8
pipe_fds:
  .long 0, 0
old_sigmask:
  .quad 0
old_nofile_limit:
  .quad 0, 0
new_nofile_limit:
  .quad 0, 0

.section .note.GNU-stack,"",@progbits
