// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-signal-wait.S -o /tmp/elf-signal-wait
.global _start
.type _start,@function

.section .data
.balign 8
wait_set:
  .quad 1 << 9                 // SIGUSR1
old_mask:
  .quad 0
zero_timeout:
  .quad 0
  .quad 0
expected_pid:
  .quad 0
info_buffer:
  .fill 128, 1, 0xa5

.section .rodata
pass_token:
  .ascii "RT_SIGTIMEDWAIT_COPY_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  // No SIGUSR1 is pending; a relative zero timeout returns -EAGAIN and must
  // not modify the optional siginfo output.
  lea wait_set(%rip), %rdi
  lea info_buffer(%rip), %rsi
  lea zero_timeout(%rip), %rdx
  mov $8, %r10d
  mov $128, %eax               // __NR_rt_sigtimedwait
  syscall
  cmp $-11, %rax
  jne .Lfail_eagain
  cmpb $0xa5, info_buffer(%rip)
  jne .Lfail_info
  cmpb $0xa5, info_buffer+127(%rip)
  jne .Lfail_info

  // The x86-64 ABI requires an eight-byte sigset.
  lea wait_set(%rip), %rdi
  xor %esi, %esi
  lea zero_timeout(%rip), %rdx
  mov $4, %r10d
  mov $128, %eax
  syscall
  cmp $-22, %rax
  jne .Lfail_size

  // An invalid high guest sigset address must return -EFAULT.
  movabs $-1, %rdi
  xor %esi, %esi
  xor %edx, %edx
  mov $8, %r10d
  mov $128, %eax
  syscall
  cmp $-14, %rax
  jne .Lfail_pointer

  // Block SIGUSR1, queue it to this process, then consume it through the
  // production sigtimedwait helper and verify the returned x86 siginfo data.
  xor %edi, %edi              // SIG_BLOCK
  lea wait_set(%rip), %rsi
  lea old_mask(%rip), %rdx
  mov $8, %r10d
  mov $14, %eax               // __NR_rt_sigprocmask
  syscall
  test %rax, %rax
  jne .Lfail_block

  mov $39, %eax               // __NR_getpid
  syscall
  mov %rax, %rbx
  mov %rax, expected_pid(%rip)
  mov %ebx, %edi
  mov $10, %esi                // SIGUSR1
  mov $62, %eax               // __NR_kill
  syscall
  test %rax, %rax
  jne .Lfail_kill

  lea wait_set(%rip), %rdi
  lea info_buffer(%rip), %rsi
  lea zero_timeout(%rip), %rdx
  mov $8, %r10d
  mov $128, %eax
  syscall
  cmp $10, %rax
  jne .Lfail_wait
  cmpl $10, info_buffer(%rip) // si_signo
  jne .Lfail_siginfo_signo
  cmpl $0, info_buffer+4(%rip) // si_errno
  jne .Lfail_siginfo_errno
  cmpl $0, info_buffer+8(%rip) // SI_USER
  jne .Lfail_siginfo_code
  cmp %ebx, info_buffer+16(%rip) // si_pid
  jne .Lfail_siginfo_pid

  mov $2, %edi                // SIG_SETMASK
  lea old_mask(%rip), %rsi
  xor %edx, %edx
  mov $8, %r10d
  mov $14, %eax
  syscall
  test %rax, %rax
  jne .Lfail_restore

  mov $1, %eax
  mov $1, %edi
  lea pass_token(%rip), %rsi
  mov $pass_token_len, %edx
  syscall
  cmp $pass_token_len, %rax
  jne .Lfail_write

  mov $60, %eax
  mov $7, %edi
  syscall

.Lfail_eagain:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_info:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_size:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_pointer:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $5, %edi
  jmp .Lexit_failure
.Lfail_block:
  mov $6, %edi
  jmp .Lexit_failure
.Lfail_kill:
  mov $7, %edi
  jmp .Lexit_failure
.Lfail_wait:
  mov $8, %edi
  jmp .Lexit_failure
.Lfail_siginfo_signo:
  mov $9, %edi
  jmp .Lexit_failure
.Lfail_siginfo_errno:
  mov $10, %edi
  jmp .Lexit_failure
.Lfail_siginfo_code:
  mov $11, %edi
  jmp .Lexit_failure
.Lfail_siginfo_pid:
  mov $12, %edi
  jmp .Lexit_failure
.Lfail_restore:
  mov $13, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
