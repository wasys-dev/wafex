// SPDX-License-Identifier: MIT
// Build with: cc -nostdlib -static -no-pie -Wl,--build-id=none \
//   test/fixtures/elf-ppoll.S -o /tmp/elf-ppoll
.global _start
.type _start,@function

.equ SYS_write, 1
.equ SYS_close, 3
.equ SYS_rt_sigaction, 13
.equ SYS_ppoll, 271
.equ SYS_alarm, 37
.equ SYS_pipe2, 293
.equ SYS_exit, 60
.equ EINTR, 4
.equ EFAULT, 14
.equ EINVAL, 22
.equ SA_RESTORER, 0x04000000

.section .text
_start:
  # A readable pipe makes ppoll write POLLIN into only pollfd.revents.
  mov $SYS_pipe2, %eax
  lea pipe_fds(%rip), %rdi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js .Lfail_pipe

  mov $SYS_write, %eax
  mov pipe_fds+4(%rip), %edi
  lea pipe_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne .Lfail_write

  mov pipe_fds(%rip), %eax
  mov %eax, ready_pollfd(%rip)
  movw $1, ready_pollfd+4(%rip)        # POLLIN
  movw $0x7fff, ready_pollfd+6(%rip)
  mov $SYS_ppoll, %eax
  lea ready_pollfd(%rip), %rdi
  mov $1, %esi
  lea zero_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  cmp $1, %rax
  jne .Lfail_ready_result
  testw $1, ready_pollfd+6(%rip)
  jz .Lfail_revents

  # Negative descriptors are ignored and their revents are cleared.
  movl $-1, ignored_pollfd(%rip)
  movw $1, ignored_pollfd+4(%rip)
  movw $0x7fff, ignored_pollfd+6(%rip)
  mov $SYS_ppoll, %eax
  lea ignored_pollfd(%rip), %rdi
  mov $1, %esi
  lea zero_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_negative_fd
  cmpw $0, ignored_pollfd+6(%rip)
  jne .Lfail_negative_revents

  # A null fd array succeeds for nfds=0.
  mov $SYS_ppoll, %eax
  xor %edi, %edi
  xor %esi, %esi
  lea zero_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_zero_nfds

  # Linux still performs access_ok(ufds, 0) after waiting; an address above
  # TASK_SIZE therefore faults even though no pollfd bytes are accessed.
  mov $SYS_ppoll, %eax
  mov $-1, %rdi
  xor %esi, %esi
  lea zero_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_zero_nfds_bad_pointer

  # The syscall narrows nfds to its declared unsigned-int ABI, so a high word
  # alone becomes zero when the pointer is a valid null address.
  mov $SYS_ppoll, %eax
  xor %edi, %edi
  mov $0x100000000, %rsi
  lea zero_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  test %rax, %rax
  jne .Lfail_nfds_narrowing

  # The low 32-bit nfds value is checked against RLIMIT_NOFILE before ufds.
  mov $SYS_ppoll, %eax
  mov $-1, %rdi
  mov $0xffffffff, %esi
  lea zero_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_nfds_limit

  # Invalid timespecs are rejected before the fd array or signal mask is read.
  mov $SYS_ppoll, %eax
  mov $-1, %rdi
  mov $1, %esi
  lea invalid_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_invalid_timeout

  # A non-null mask requires the kernel sigset size (8 bytes on x86-64).
  mov $SYS_ppoll, %eax
  xor %edi, %edi
  xor %esi, %esi
  lea zero_timeout(%rip), %rdx
  lea signal_mask(%rip), %r10
  mov $7, %r8d
  syscall
  cmp $-EINVAL, %rax
  jne .Lfail_sigset_size

  # A bad guest pollfd pointer is EFAULT after timeout/sigmask validation.
  mov $SYS_ppoll, %eax
  mov $-1, %rdi
  mov $1, %esi
  lea zero_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  cmp $-EFAULT, %rax
  jne .Lfail_bad_fds

  # Confirm the raw syscall updates a nonzero timeout when interrupted.
  lea alarm_handler(%rip), %rax
  mov %rax, alarm_action(%rip)
  movq $SA_RESTORER, alarm_action+8(%rip)
  lea signal_restorer(%rip), %rax
  mov %rax, alarm_action+16(%rip)
  movq $0, alarm_action+24(%rip)
  mov $SYS_rt_sigaction, %eax
  mov $14, %edi                         # SIGALRM
  lea alarm_action(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js .Lfail_sigaction

  mov $SYS_alarm, %eax
  mov $1, %edi
  syscall
  mov $SYS_ppoll, %eax
  xor %edi, %edi
  xor %esi, %esi
  lea long_timeout(%rip), %rdx
  xor %r10d, %r10d
  mov $8, %r8d
  syscall
  cmp $-EINTR, %rax
  jne .Lfail_eintr
  cmpq $10, long_timeout(%rip)
  jae .Lfail_timeout_unchanged
  cmpq $0, long_timeout(%rip)
  jle .Lfail_timeout_empty

  mov $SYS_alarm, %eax
  xor %edi, %edi
  syscall

  # Close the pipe descriptors on the success path.
  mov $SYS_close, %eax
  mov pipe_fds(%rip), %edi
  syscall
  mov $SYS_close, %eax
  mov pipe_fds+4(%rip), %edi
  syscall

  mov $SYS_write, %eax
  mov $1, %edi
  lea success(%rip), %rsi
  mov $success_end-success, %edx
  syscall
  xor %edi, %edi
  jmp .Lexit

.Lfail_pipe:                mov $1, %edi; jmp .Lexit
.Lfail_write:               mov $2, %edi; jmp .Lexit
.Lfail_ready_result:        mov $3, %edi; jmp .Lexit
.Lfail_revents:             mov $4, %edi; jmp .Lexit
.Lfail_negative_fd:         mov $5, %edi; jmp .Lexit
.Lfail_negative_revents:    mov $6, %edi; jmp .Lexit
.Lfail_zero_nfds:           mov $7, %edi; jmp .Lexit
.Lfail_zero_nfds_bad_pointer: mov $8, %edi; jmp .Lexit
.Lfail_nfds_narrowing:       mov $9, %edi; jmp .Lexit
.Lfail_nfds_limit:           mov $10, %edi; jmp .Lexit
.Lfail_invalid_timeout:      mov $11, %edi; jmp .Lexit
.Lfail_sigset_size:          mov $12, %edi; jmp .Lexit
.Lfail_bad_fds:              mov $13, %edi; jmp .Lexit
.Lfail_sigaction:            mov $14, %edi; jmp .Lexit
.Lfail_eintr:                mov $15, %edi; jmp .Lexit
.Lfail_timeout_unchanged:    mov $16, %edi; jmp .Lexit
.Lfail_timeout_empty:        mov $17, %edi
.Lexit:
  mov $SYS_exit, %eax
  syscall
.size _start, .-_start

signal_restorer:
  mov $15, %eax                         # SYS_rt_sigreturn
  syscall
  ud2

alarm_handler:
  ret

.section .rodata
pipe_byte:
  .byte 0x5a
success:
  .ascii "ppoll: fd results, errno ordering, timeout and EINTR pass\n"
success_end:

.section .data
.balign 8
alarm_action:
  .quad 0
  .quad 0
  .quad 0
  .quad 0

.section .data
.balign 8
pipe_fds:
  .long -1
  .long -1
ready_pollfd:
  .long -1
  .word 0
  .word 0
ignored_pollfd:
  .long -1
  .word 0
  .word 0
zero_timeout:
  .quad 0
  .quad 0
invalid_timeout:
  .quad 0
  .quad 1000000000
long_timeout:
  .quad 10
  .quad 0
signal_mask:
  .quad 0

.section .note.GNU-stack,"",@progbits
