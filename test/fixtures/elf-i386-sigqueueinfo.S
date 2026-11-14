# SPDX-License-Identifier: MIT
# i386 rt_sigqueueinfo/rt_tgsigqueueinfo compat siginfo input conversion.

.section .text
.globl _start
.type _start,@function
_start:
  movl $20, %eax                 # getpid
  int $0x80
  movl %eax, sender_pid
  movl $24, %eax                 # getuid
  int $0x80
  movl %eax, sender_uid
  movl $224, %eax                # gettid
  int $0x80
  movl %eax, sender_tid

  # Block SIGUSR1 so queued payloads can be read synchronously.
  movl $175, %eax                # rt_sigprocmask
  xorl %ebx, %ebx                # SIG_BLOCK
  movl $wait_set, %ecx
  movl $old_mask, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_mask

  # An invalid pointer must fault during the helper's copyin.
  movl $178, %eax                # rt_sigqueueinfo
  movl sender_pid, %ebx
  movl $10, %ecx                 # SIGUSR1
  movl $1, %edx
  int $0x80
  cmpl $-14, %eax                # EFAULT
  jne .Lfail_bad_pointer

  # Positive/kernel-origin codes may target only the current task. Keep this
  # permission decision in the real kernel syscall.
  movl $64, %eax                 # getppid
  int $0x80
  movl %eax, parent_pid
  movl $10, queue_info           # the syscall signal overrides this field
  movl $0, queue_info+4
  movl $128, queue_info+8        # SI_KERNEL
  movl sender_pid, %eax
  movl %eax, queue_info+12
  movl sender_uid, %eax
  movl %eax, queue_info+16
  movl $178, %eax
  movl parent_pid, %ebx
  movl $10, %ecx
  movl $queue_info, %edx
  int $0x80
  cmpl $-1, %eax                 # -EPERM
  jne .Lfail_positive_code

  # The i386 union begins at byte 12: pid, uid, and opaque 32-bit sigval.
  movl $12, queue_info           # verify kernel replaces guest si_signo
  movl $-1, queue_info+8         # SI_QUEUE
  movl sender_pid, %eax
  movl %eax, queue_info+12
  movl sender_uid, %eax
  movl %eax, queue_info+16
  movl $0x89abcdef, queue_info+20
  movl $0x89abcdef, expected_value
  movl $178, %eax                # rt_sigqueueinfo(pid, SIGUSR1, info)
  movl sender_pid, %ebx
  movl $10, %ecx
  movl $queue_info, %edx
  int $0x80
  testl %eax, %eax
  jne .Lfail_queue
  call .Lwait_siginfo
  testl %eax, %eax
  jne .Lfail_wait_one

  movl $10, tqueue_info
  movl $0, tqueue_info+4
  movl $-1, tqueue_info+8
  movl sender_pid, %eax
  movl %eax, tqueue_info+12
  movl sender_uid, %eax
  movl %eax, tqueue_info+16
  movl $0x76543210, tqueue_info+20
  movl $0x76543210, expected_value
  movl $335, %eax                # rt_tgsigqueueinfo(tgid, tid, sig, info)
  movl sender_pid, %ebx
  movl sender_tid, %ecx
  movl $10, %edx
  movl $tqueue_info, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_tqueue
  call .Lwait_siginfo
  testl %eax, %eax
  jne .Lfail_wait_two

  movl $175, %eax                # restore old signal mask
  movl $2, %ebx                  # SIG_SETMASK
  movl $old_mask, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_restore

  movl $4, %eax                  # write success token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write
  movl $1, %eax                  # exit(7)
  movl $7, %ebx
  int $0x80

.Lwait_siginfo:
  movl $177, %eax                # rt_sigtimedwait
  movl $wait_set, %ebx
  movl $info_buffer, %ecx
  movl $zero_timeout, %edx
  movl $8, %esi
  int $0x80
  cmpl $10, %eax
  jne .Lwait_fail
  cmpl $10, info_buffer          # signo from syscall argument
  jne .Lwait_fail
  cmpl $0, info_buffer+4
  jne .Lwait_fail
  cmpl $-1, info_buffer+8       # SI_QUEUE
  jne .Lwait_fail
  movl sender_pid, %eax
  cmpl %eax, info_buffer+12
  jne .Lwait_fail
  movl sender_uid, %eax
  cmpl %eax, info_buffer+16
  jne .Lwait_fail
  movl expected_value, %eax
  cmpl %eax, info_buffer+20
  jne .Lwait_fail
  xorl %eax, %eax
  ret
.Lwait_fail:
  movl $1, %eax
  ret

.Lfail_mask:          movl $11, %ebx; jmp .Lexit_failure
.Lfail_bad_pointer:   movl $12, %ebx; jmp .Lexit_failure
.Lfail_positive_code: movl $13, %ebx; jmp .Lexit_failure
.Lfail_queue:         movl $14, %ebx; jmp .Lexit_failure
.Lfail_wait_one:      movl $15, %ebx; jmp .Lexit_failure
.Lfail_tqueue:        movl $16, %ebx; jmp .Lexit_failure
.Lfail_wait_two:      movl $17, %ebx; jmp .Lexit_failure
.Lfail_restore:       movl $18, %ebx; jmp .Lexit_failure
.Lfail_write:         movl $19, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .data
.align 8
sender_pid: .long 0
sender_uid: .long 0
sender_tid: .long 0
parent_pid: .long 0
expected_value: .long 0
wait_set: .long 1 << 9, 0
old_mask: .quad 0
zero_timeout: .long 0, 0
# Wire layout: signo/errno/code, then i386 union at offset 12.
queue_info:
  .long 12, 0, -1
  .long 0, 0, 0
  .fill 26, 4, 0
tqueue_info:
  .long 10, 0, -1
  .long 0, 0, 0
  .fill 26, 4, 0
info_buffer: .fill 128, 1, 0xa5

.section .rodata
success:
  .ascii "RT_SIGQUEUEINFO32_OK\n"
.set success_len, .-success

.section .note.GNU-stack,"",@progbits
