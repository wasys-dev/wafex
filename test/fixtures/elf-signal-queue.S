// SPDX-License-Identifier: MIT
// Build with: clang --target=x86_64-unknown-linux-gnu -nostdlib -static-pie \
//   -Wl,--build-id=none test/fixtures/elf-signal-queue.S -o /tmp/elf-signal-queue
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
sender_pid:
  .long 0
sender_uid:
  .long 0
sender_tid:
  .long 0
  .long 0
siginfo_queue:
  .long 10                     // si_signo: SIGUSR1
  .long 0                      // si_errno
  .long -1                     // si_code: SI_QUEUE
  .long 0                      // alignment padding
  .long 0                      // si_pid, filled before queueing
  .long 0                      // si_uid, filled before queueing
  .quad 0x1122334455667788      // si_value.sival_ptr as an opaque payload
  .fill 96, 1, 0
siginfo_tqueue:
  .long 10
  .long 0
  .long -1
  .long 0
  .long 0
  .long 0
  .quad 0x8877665544332211
  .fill 96, 1, 0
info_buffer:
  .fill 128, 1, 0xa5

.section .rodata
pass_token:
  .ascii "RT_SIGNAL_QUEUEINFO_OK\n"
.set pass_token_len, .-pass_token

.section .text
_start:
  mov $39, %eax                // __NR_getpid
  syscall
  mov %eax, sender_pid(%rip)
  mov $186, %eax               // __NR_gettid
  syscall
  mov %eax, sender_tid(%rip)
  mov $102, %eax               // __NR_getuid
  syscall
  mov %eax, sender_uid(%rip)

  // Block SIGUSR1 so both queued signals can be consumed synchronously.
  xor %edi, %edi               // SIG_BLOCK
  lea wait_set(%rip), %rsi
  lea old_mask(%rip), %rdx
  mov $8, %r10d
  mov $14, %eax                // __NR_rt_sigprocmask
  syscall
  test %rax, %rax
  jne .Lfail_block

  // An invalid guest siginfo must fail during the copy-in.
  mov sender_pid(%rip), %edi
  mov $10, %esi
  movabs $-1, %rdx
  mov $129, %eax               // __NR_rt_sigqueueinfo
  syscall
  cmp $-14, %rax
  jne .Lfail_bad_info

  // Queue one SI_QUEUE signal through rt_sigqueueinfo.
  mov sender_pid(%rip), %eax
  mov %eax, siginfo_queue+16(%rip)
  mov sender_uid(%rip), %eax
  mov %eax, siginfo_queue+20(%rip)
  mov sender_pid(%rip), %edi
  mov $10, %esi
  lea siginfo_queue(%rip), %rdx
  mov $129, %eax
  syscall
  test %rax, %rax
  jne .Lfail_queue

  lea wait_set(%rip), %rdi
  lea info_buffer(%rip), %rsi
  lea zero_timeout(%rip), %rdx
  mov $8, %r10d
  mov $128, %eax               // __NR_rt_sigtimedwait
  syscall
  cmp $10, %rax
  jne .Lfail_wait
  call .Lcheck_siginfo_one
  test %eax, %eax
  jne .Lfail_info_one

  // Queue a second signal through rt_tgsigqueueinfo to the current thread.
  mov sender_pid(%rip), %eax
  mov %eax, siginfo_tqueue+16(%rip)
  mov sender_uid(%rip), %eax
  mov %eax, siginfo_tqueue+20(%rip)
  mov sender_pid(%rip), %edi
  mov sender_tid(%rip), %esi
  mov $10, %edx
  lea siginfo_tqueue(%rip), %r10
  mov $297, %eax               // __NR_rt_tgsigqueueinfo
  syscall
  test %rax, %rax
  jne .Lfail_tqueue

  lea wait_set(%rip), %rdi
  lea info_buffer(%rip), %rsi
  lea zero_timeout(%rip), %rdx
  mov $8, %r10d
  mov $128, %eax
  syscall
  cmp $10, %rax
  jne .Lfail_twait
  call .Lcheck_siginfo_two
  test %eax, %eax
  jne .Lfail_info_two

  mov $2, %edi                 // SIG_SETMASK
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

.Lcheck_siginfo_one:
  cmpl $10, info_buffer(%rip)
  jne .Lcheck_fail
  cmpl $0, info_buffer+4(%rip)
  jne .Lcheck_fail
  cmpl $-1, info_buffer+8(%rip)
  jne .Lcheck_fail
  mov sender_pid(%rip), %eax
  cmpl %eax, info_buffer+16(%rip)
  jne .Lcheck_fail
  mov sender_uid(%rip), %eax
  cmpl %eax, info_buffer+20(%rip)
  jne .Lcheck_fail
  movabs $0x1122334455667788, %rax
  cmp %rax, info_buffer+24(%rip)
  jne .Lcheck_fail
  xor %eax, %eax
  ret

.Lcheck_siginfo_two:
  cmpl $10, info_buffer(%rip)
  jne .Lcheck_fail
  cmpl $0, info_buffer+4(%rip)
  jne .Lcheck_fail
  cmpl $-1, info_buffer+8(%rip)
  jne .Lcheck_fail
  mov sender_pid(%rip), %eax
  cmpl %eax, info_buffer+16(%rip)
  jne .Lcheck_fail
  mov sender_uid(%rip), %eax
  cmpl %eax, info_buffer+20(%rip)
  jne .Lcheck_fail
  movabs $0x8877665544332211, %rax
  cmp %rax, info_buffer+24(%rip)
  jne .Lcheck_fail
  xor %eax, %eax
  ret

.Lcheck_fail:
  mov $1, %eax
  ret
.Lfail_block:
  mov $1, %edi
  jmp .Lexit_failure
.Lfail_bad_info:
  mov $2, %edi
  jmp .Lexit_failure
.Lfail_queue:
  mov $3, %edi
  jmp .Lexit_failure
.Lfail_wait:
  mov $4, %edi
  jmp .Lexit_failure
.Lfail_info_one:
  mov $5, %edi
  jmp .Lexit_failure
.Lfail_tqueue:
  mov $6, %edi
  jmp .Lexit_failure
.Lfail_twait:
  mov $7, %edi
  jmp .Lexit_failure
.Lfail_info_two:
  mov $8, %edi
  jmp .Lexit_failure
.Lfail_restore:
  mov $9, %edi
  jmp .Lexit_failure
.Lfail_write:
  mov $10, %edi
.Lexit_failure:
  mov $60, %eax
  syscall
.size _start, .-_start

.section .note.GNU-stack,"",@progbits
