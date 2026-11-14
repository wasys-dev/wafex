# SPDX-License-Identifier: MIT
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-epoll-pwait.S -o /tmp/elf-epoll-pwait && /tmp/elf-epoll-pwait
.global _start
.type _start,@function

.set GUEST_BASE, 0x400000000000

.section .text
_start:
  # Event output, epoll_ctl input, timespec, and mask reside in a guest mapping
  # above the linear-memory range.
  mov $9, %eax
  movabs $GUEST_BASE, %rdi
  mov $4096, %esi
  mov $3, %edx
  mov $0x100022, %r10d          # MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS
  mov $-1, %r8d
  xor %r9d, %r9d
  syscall
  movabs $GUEST_BASE, %r12
  cmp %r12, %rax
  jne fail_mapping

  mov $291, %eax                 # __NR_epoll_create1
  xor %edi, %edi
  syscall
  test %rax, %rax
  js fail_epoll_create
  mov %eax, %r13d

  mov $22, %eax                  # __NR_pipe
  lea pipe_fds(%rip), %rdi
  syscall
  test %rax, %rax
  jne fail_pipe
  mov pipe_fds(%rip), %r14d      # read fd

  movl $1, 16(%r12)             # EPOLLIN
  movabs $0x1122334455667788, %rax
  mov %rax, 20(%r12)            # packed x86-64 event data at offset 4
  mov $233, %eax                 # __NR_epoll_ctl
  mov %r13d, %edi
  mov $1, %esi                   # EPOLL_CTL_ADD
  mov %r14d, %edx
  lea 16(%r12), %r10
  syscall
  test %rax, %rax
  jne fail_epoll_ctl

  mov pipe_fds+4(%rip), %edi
  lea pipe_byte(%rip), %rsi
  mov $1, %edx
  mov $1, %eax                   # __NR_write
  syscall
  cmp $1, %rax
  jne fail_pipe_write

  movq $0x200, 128(%r12)        # temporary SIGUSR1 block mask
  mov $281, %eax                 # __NR_epoll_pwait
  mov %r13d, %edi
  lea 64(%r12), %rsi             # packed 12-byte result
  mov $1, %edx                   # maxevents
  xor %r10d, %r10d               # timeout = 0
  lea 128(%r12), %r8             # sigmask
  mov $8, %r9d                   # x86-64 kernel sigset size
  syscall
  cmp $1, %rax
  jne fail_pwait_result
  movl 64(%r12), %eax
  test $1, %eax                  # EPOLLIN
  jz fail_pwait_event_mask
  mov 68(%r12), %rax
  movabs $0x1122334455667788, %r15
  cmp %r15, %rax
  jne fail_pwait_data

  # The kernel must restore the caller's signal mask after the wait.
  mov $14, %eax                  # __NR_rt_sigprocmask
  mov $2, %edi                   # SIG_SETMASK with set=NULL queries old mask
  xor %esi, %esi
  lea old_sigmask(%rip), %rdx
  mov $8, %r10d
  syscall
  test %rax, %rax
  jne fail_sigmask_query
  testq $0x200, old_sigmask(%rip)
  jnz fail_sigmask_not_restored

  # A null mask ignores sigsetsize. Leave the pipe readable for the first call,
  # then verify pwait2's raw timeout remains unchanged after a timeout.
  movq $0, 96(%r12)
  movq $0, 104(%r12)
  mov $441, %eax                 # __NR_epoll_pwait2
  mov %r13d, %edi
  lea 80(%r12), %rsi
  mov $1, %edx
  lea 96(%r12), %r10
  xor %r8d, %r8d                 # mask=NULL
  mov $123, %r9d                 # ignored when mask is NULL
  syscall
  cmp $1, %rax
  jne fail_pwait2_ready
  mov 84(%r12), %rax
  movabs $0x1122334455667788, %r15
  cmp %r15, %rax
  jne fail_pwait2_data

  mov pipe_fds(%rip), %edi
  lea drain_byte(%rip), %rsi
  mov $1, %edx
  xor %eax, %eax                 # __NR_read
  syscall
  cmp $1, %rax
  jne fail_pipe_read

  movq $0, 96(%r12)
  movq $2000000, 104(%r12)
  mov $441, %eax
  mov %r13d, %edi
  lea 80(%r12), %rsi
  mov $1, %edx
  lea 96(%r12), %r10
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  test %rax, %rax
  jne fail_pwait2_timeout
  cmpq $0, 96(%r12)
  jne fail_timeout_modified
  cmpq $2000000, 104(%r12)
  jne fail_timeout_modified

  # A malformed mask is rejected before an invalid epoll descriptor.
  mov $281, %eax
  mov $-1, %edi
  lea 64(%r12), %rsi
  mov $1, %edx
  xor %r10d, %r10d
  lea 128(%r12), %r8
  mov $16, %r9d
  syscall
  cmp $-22, %rax                 # -EINVAL from set_user_sigmask
  jne fail_mask_size_order

  # pwait2 reads its timespec before validating the signal mask.
  mov $441, %eax
  mov %r13d, %edi
  lea 80(%r12), %rsi
  mov $1, %edx
  movabs $0xdeadbeef, %r10      # invalid timespec
  lea 128(%r12), %r8
  mov $16, %r9d
  syscall
  cmp $-14, %rax                 # -EFAULT from get_timespec64
  jne fail_timeout_order

  # Make two registrations ready, then put the output array at the mapped
  # page's final 12-byte slot. Linux writes the first event and returns the
  # successful prefix when the second event crosses into the unmapped page.
  mov $22, %eax                  # __NR_pipe
  lea pipe_fds2(%rip), %rdi
  syscall
  test %rax, %rax
  jne fail_prefix_pipe
  mov pipe_fds2(%rip), %r15d

  movl $1, 32(%r12)
  movabs $0x8877665544332211, %rax
  mov %rax, 36(%r12)
  mov $233, %eax
  mov %r13d, %edi
  mov $1, %esi
  mov %r15d, %edx
  lea 32(%r12), %r10
  syscall
  test %rax, %rax
  jne fail_prefix_epoll_ctl

  mov $1, %eax                   # __NR_write
  mov pipe_fds+4(%rip), %edi
  lea pipe_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne fail_prefix_write
  mov $1, %eax
  mov pipe_fds2+4(%rip), %edi
  lea pipe_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne fail_prefix_write

  mov $281, %eax                 # __NR_epoll_pwait
  mov %r13d, %edi
  lea 4084(%r12), %rsi           # exactly one packed event fits
  mov $2, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $1, %rax
  jne fail_prefix_result
  movl 4084(%r12), %eax
  test $1, %eax
  jz fail_prefix_event_mask
  mov 4088(%r12), %rax
  movabs $0x1122334455667788, %r15
  cmp %r15, %rax
  je .Lprefix_data_ok
  movabs $0x8877665544332211, %r15
  cmp %r15, %rax
  jne fail_prefix_event_data
.Lprefix_data_ok:

  # Both level-triggered registrations remain ready. A second call with a
  # fully mapped two-event array proves the first result was a copyout prefix,
  # rather than a one-event raw wait.
  mov $281, %eax
  mov %r13d, %edi
  lea 64(%r12), %rsi
  mov $2, %edx
  xor %r10d, %r10d
  xor %r8d, %r8d
  xor %r9d, %r9d
  syscall
  cmp $2, %rax
  jne fail_prefix_followup_count
  movl 64(%r12), %eax
  test $1, %eax
  jz fail_prefix_followup_mask
  movl 76(%r12), %eax
  test $1, %eax
  jz fail_prefix_followup_mask
  mov 68(%r12), %rbx
  mov 80(%r12), %rax
  movabs $0x1122334455667788, %r15
  cmp %r15, %rbx
  jne .Lprefix_first_is_second
  movabs $0x8877665544332211, %r15
  cmp %r15, %rax
  jne fail_prefix_followup_data
  jmp .Lprefix_followup_data_ok
.Lprefix_first_is_second:
  movabs $0x8877665544332211, %r15
  cmp %r15, %rbx
  jne fail_prefix_followup_data
  movabs $0x1122334455667788, %r15
  cmp %r15, %rax
  jne fail_prefix_followup_data
.Lprefix_followup_data_ok:
  xor %eax, %eax                 # __NR_read
  mov pipe_fds(%rip), %edi
  lea drain_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne fail_prefix_drain
  xor %eax, %eax
  mov pipe_fds2(%rip), %edi
  lea drain_byte(%rip), %rsi
  mov $1, %edx
  syscall
  cmp $1, %rax
  jne fail_prefix_drain

  mov $3, %eax                   # __NR_close
  mov pipe_fds(%rip), %edi
  syscall
  test %rax, %rax
  jne fail_close_read
  mov $3, %eax
  mov pipe_fds+4(%rip), %edi
  syscall
  test %rax, %rax
  jne fail_close_write
  mov $3, %eax
  mov pipe_fds2(%rip), %edi
  syscall
  test %rax, %rax
  jne fail_close_second_read
  mov $3, %eax
  mov pipe_fds2+4(%rip), %edi
  syscall
  test %rax, %rax
  jne fail_close_second_write
  mov $3, %eax
  mov %r13d, %edi
  syscall
  test %rax, %rax
  jne fail_close_epoll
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

fail_mapping:                 mov $21, %edi; jmp .Lfail
fail_epoll_create:            mov $22, %edi; jmp .Lfail
fail_pipe:                    mov $23, %edi; jmp .Lfail
fail_epoll_ctl:               mov $24, %edi; jmp .Lfail
fail_pipe_write:              mov $25, %edi; jmp .Lfail
fail_pwait_result:            mov $26, %edi; jmp .Lfail
fail_pwait_event_mask:        mov $27, %edi; jmp .Lfail
fail_pwait_data:              mov $28, %edi; jmp .Lfail
fail_sigmask_query:           mov $29, %edi; jmp .Lfail
fail_sigmask_not_restored:     mov $30, %edi; jmp .Lfail
fail_pwait2_ready:            mov $31, %edi; jmp .Lfail
fail_pwait2_data:             mov $32, %edi; jmp .Lfail
fail_pipe_read:               mov $33, %edi; jmp .Lfail
fail_pwait2_timeout:          mov $34, %edi; jmp .Lfail
fail_timeout_modified:        mov $35, %edi; jmp .Lfail
fail_mask_size_order:         mov $36, %edi; jmp .Lfail
fail_timeout_order:           mov $37, %edi; jmp .Lfail
fail_close_read:              mov $38, %edi; jmp .Lfail
fail_close_write:             mov $39, %edi; jmp .Lfail
fail_close_epoll:             mov $40, %edi; jmp .Lfail
fail_unmap:                   mov $41, %edi; jmp .Lfail
fail_prefix_pipe:             mov $42, %edi; jmp .Lfail
fail_prefix_epoll_ctl:        mov $43, %edi; jmp .Lfail
fail_prefix_write:            mov $44, %edi; jmp .Lfail
fail_prefix_result:           mov $45, %edi; jmp .Lfail
fail_prefix_event_mask:       mov $46, %edi; jmp .Lfail
fail_prefix_event_data:       mov $47, %edi; jmp .Lfail
fail_close_second_read:       mov $48, %edi; jmp .Lfail
fail_close_second_write:      mov $49, %edi; jmp .Lfail
fail_prefix_followup_count:   mov $50, %edi; jmp .Lfail
fail_prefix_followup_mask:    mov $51, %edi; jmp .Lfail
fail_prefix_followup_data:    mov $52, %edi; jmp .Lfail
fail_prefix_drain:            mov $53, %edi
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
  .ascii "EPOLL_PWAIT_OK\n"
success_message_end:
failure_message:
  .ascii "EPOLL_PWAIT_FAIL\n"
failure_message_end:
pipe_byte:
  .byte 0x41

.section .bss
.align 8
pipe_fds:
  .long 0, 0
pipe_fds2:
  .long 0, 0
old_sigmask:
  .quad 0
drain_byte:
  .byte 0

.section .note.GNU-stack,"",@progbits
