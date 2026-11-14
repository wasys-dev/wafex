# SPDX-License-Identifier: MIT
# Self-only pidfd_send_signal consumer. It blocks SIGUSR1, queues it to a
# pidfd for this process, and consumes it synchronously before exiting.
# Build with: gcc -nostdlib -static -no-pie -Wl,--build-id=none -Wl,-e,_start \
#   test/fixtures/elf-pidfd-signal.S -o /tmp/elf-pidfd-signal && /tmp/elf-pidfd-signal
.section .text
.global _start
.type _start,@function
_start:
  # Flags are validated before fd and siginfo; unknown bits must be EINVAL.
  mov $424, %eax                     # pidfd_send_signal
  mov $-1, %edi
  mov $-1, %esi
  mov $-1, %rdx
  mov $0x80000000, %r10d
  syscall
  cmp $-22, %rax
  jne fail_flags

  # A bad pidfd wins over a bad siginfo pointer once flags are valid.
  mov $424, %eax
  mov $-1, %edi
  xor %esi, %esi
  mov $-1, %rdx
  xor %r10d, %r10d
  syscall
  cmp $-9, %rax
  jne fail_fd_order

  mov $39, %eax                      # getpid
  syscall
  mov %eax, %r12d

  mov $434, %eax                     # pidfd_open(getpid(), 0)
  mov %r12d, %edi
  xor %esi, %esi
  syscall
  test %rax, %rax
  js .Lpidfd_open_error
  mov %eax, %r13d

  mov $424, %eax                     # pidfd_send_signal(pidfd, 0, NULL, 0)
  mov %r13d, %edi
  xor %esi, %esi
  xor %edx, %edx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js fail_signal_zero

  movq $0x200, signal_mask(%rip)     # block SIGUSR1 (signal 10)
  mov $14, %eax                      # rt_sigprocmask(SIG_BLOCK, &mask, NULL, 8)
  xor %edi, %edi
  lea signal_mask(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js fail_block

  movl $10, siginfo(%rip)            # x86-64 siginfo_t header
  movl $0, siginfo+4(%rip)
  movl $-1, siginfo+8(%rip)           # SI_QUEUE
  mov %r12d, siginfo+16(%rip)        # si_pid
  mov $102, %eax                     # getuid
  syscall
  mov %eax, siginfo+20(%rip)         # si_uid
  movabs $0x1234567889abcdef, %rax
  mov %rax, siginfo+24(%rip)         # opaque 64-bit si_value payload

  mov $424, %eax                     # queue SIGUSR1 to self via pidfd
  mov %r13d, %edi
  mov $10, %esi
  lea siginfo(%rip), %rdx
  xor %r10d, %r10d
  syscall
  test %rax, %rax
  js fail_send

  mov $128, %eax                     # rt_sigtimedwait(&mask, &received, NULL, 8)
  lea signal_mask(%rip), %rdi
  lea received_info(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  cmp $10, %rax
  jne fail_wait
  cmpl $10, received_info(%rip)
  jne fail_received_signo
  cmpl $-1, received_info+8(%rip)
  jne fail_received_code
  cmpl %r12d, received_info+16(%rip)
  jne fail_received_pid
  mov siginfo+20(%rip), %eax
  cmpl %eax, received_info+20(%rip)
  jne fail_received_uid
  movabs $0x1234567889abcdef, %rax
  cmp %rax, received_info+24(%rip)
  jne fail_received_value

  mov $14, %eax                      # rt_sigprocmask(SIG_UNBLOCK, &mask, NULL, 8)
  mov $1, %edi
  lea signal_mask(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  syscall
  test %rax, %rax
  js fail_unblock

  mov $3, %eax                       # close(pidfd)
  mov %r13d, %edi
  syscall
  test %rax, %rax
  js fail_close
  mov $1, %eax                       # write success token
  mov $1, %edi
  lea success_token(%rip), %rsi
  mov $(success_token_end-success_token), %edx
  syscall
  cmp $(success_token_end-success_token), %rax
  jne fail_token
  mov $60, %eax
  mov $7, %edi
  syscall

.Lpidfd_open_error:
  cmp $-38, %rax                     # ENOSYS
  je .Lunavailable
  cmp $-22, %rax                     # EINVAL on kernels without pidfd support
  je .Lunavailable
  mov $31, %edi
  jmp fail
.Lunavailable:
  mov $1, %eax
  mov $1, %edi
  lea unavailable_token(%rip), %rsi
  mov $(unavailable_token_end-unavailable_token), %edx
  syscall
  mov $60, %eax
  mov $77, %edi
  syscall

fail_flags:             mov $32, %edi; jmp fail
fail_fd_order:          mov $33, %edi; jmp fail
fail_signal_zero:       mov $34, %edi; jmp fail
fail_block:             mov $35, %edi; jmp fail
fail_send:              mov $36, %edi; jmp fail
fail_wait:              mov $37, %edi; jmp fail
fail_received_signo:    mov $38, %edi; jmp fail
fail_received_code:     mov $39, %edi; jmp fail
fail_received_pid:      mov $40, %edi; jmp fail
fail_received_uid:      mov $41, %edi; jmp fail
fail_received_value:    mov $42, %edi; jmp fail
fail_unblock:           mov $43, %edi; jmp fail
fail_close:             mov $44, %edi; jmp fail
fail_token:             mov $45, %edi; jmp fail
fail:
  mov $60, %eax
  syscall

.section .rodata
success_token:
  .ascii "PIDFD_SIGNAL_OK\n"
success_token_end:
unavailable_token:
  .ascii "PIDFD_SIGNAL_UNAVAILABLE\n"
unavailable_token_end:

.section .bss
.align 8
signal_mask:
  .skip 8
siginfo:
  .skip 128
received_info:
  .skip 128
