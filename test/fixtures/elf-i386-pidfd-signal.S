# SPDX-License-Identifier: MIT
# i386 pidfd_send_signal: flag/FD/info validation order and compat siginfo.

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

  movl $175, %eax                # block SIGUSR1 for synchronous wait
  xorl %ebx, %ebx                # SIG_BLOCK
  movl $wait_set, %ecx
  movl $old_mask, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_mask

  movl $434, %eax                # pidfd_open(self, 0)
  movl sender_pid, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_pidfd_open
  movl %eax, pidfd

  # A null siginfo is legal; signal zero only performs the pidfd check.
  movl $424, %eax                # pidfd_send_signal
  movl pidfd, %ebx
  xorl %ecx, %ecx                # signal 0
  xorl %edx, %edx                # NULL siginfo
  xorl %esi, %esi                # flags
  int $0x80
  testl %eax, %eax
  jne .Lfail_null_info

  # Flags are checked before pidfd and siginfo; a bad info pointer must not
  # mask this EINVAL.
  movl $424, %eax
  movl pidfd, %ebx
  movl $10, %ecx
  movl $1, %edx
  movl $0x80000000, %esi
  int $0x80
  cmpl $-22, %eax
  jne .Lfail_flags_order

  # The kernel validates the descriptor before copying siginfo.
  movl $424, %eax
  movl $0x7fffffff, %ebx
  movl $10, %ecx
  movl $1, %edx
  xorl %esi, %esi
  int $0x80
  cmpl $-9, %eax                 # EBADF
  jne .Lfail_fd_order

  movl $424, %eax
  movl pidfd, %ebx
  movl $10, %ecx
  movl $1, %edx
  xorl %esi, %esi
  int $0x80
  cmpl $-14, %eax                # EFAULT
  jne .Lfail_bad_info

  # Compat siginfo is 128 bytes with the union at byte 12. pidfd_send_signal
  # must preserve this embedded signo so the kernel can validate it.
  movl sender_pid, %eax
  movl %eax, queue_info+12
  movl sender_uid, %eax
  movl %eax, queue_info+16
  movl $0x89abcdef, queue_info+20
  movl $424, %eax
  movl pidfd, %ebx
  movl $10, %ecx
  movl $queue_info, %edx
  xorl %esi, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_queue

  movl $177, %eax                # rt_sigtimedwait
  movl $wait_set, %ebx
  movl $info_buffer, %ecx
  movl $zero_timeout, %edx
  movl $8, %esi
  int $0x80
  cmpl $10, %eax
  jne .Lfail_wait
  cmpl $10, info_buffer
  jne .Lfail_info_signo
  cmpl $-1, info_buffer+8        # SI_QUEUE
  jne .Lfail_info_code
  movl sender_pid, %eax
  cmpl %eax, info_buffer+12
  jne .Lfail_info_pid
  movl sender_uid, %eax
  cmpl %eax, info_buffer+16
  jne .Lfail_info_uid
  cmpl $0x89abcdef, info_buffer+20
  jne .Lfail_info_value

  movl $6, %eax                  # close(pidfd)
  movl pidfd, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_close
  movl $175, %eax                # restore the old signal mask
  movl $2, %ebx
  movl $old_mask, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_restore

  movl $4, %eax                  # write pass token
  movl $1, %ebx
  movl $success, %ecx
  movl $success_len, %edx
  int $0x80
  cmpl $success_len, %eax
  jne .Lfail_write
  movl $1, %eax                  # exit(7)
  movl $7, %ebx
  int $0x80

.Lfail_mask:          movl $11, %ebx; jmp .Lexit_failure
.Lfail_pidfd_open:    movl $12, %ebx; jmp .Lexit_failure
.Lfail_null_info:     movl $13, %ebx; jmp .Lexit_failure
.Lfail_flags_order:   movl $14, %ebx; jmp .Lexit_failure
.Lfail_fd_order:      movl $15, %ebx; jmp .Lexit_failure
.Lfail_bad_info:      movl $16, %ebx; jmp .Lexit_failure
.Lfail_queue:         movl $17, %ebx; jmp .Lexit_failure
.Lfail_wait:          movl $18, %ebx; jmp .Lexit_failure
.Lfail_info_signo:    movl $19, %ebx; jmp .Lexit_failure
.Lfail_info_code:     movl $20, %ebx; jmp .Lexit_failure
.Lfail_info_pid:      movl $21, %ebx; jmp .Lexit_failure
.Lfail_info_uid:      movl $22, %ebx; jmp .Lexit_failure
.Lfail_info_value:    movl $23, %ebx; jmp .Lexit_failure
.Lfail_close:         movl $24, %ebx; jmp .Lexit_failure
.Lfail_restore:       movl $25, %ebx; jmp .Lexit_failure
.Lfail_write:         movl $26, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .data
.align 8
sender_pid: .long 0
sender_uid: .long 0
pidfd: .long -1
wait_set: .long 1 << 9, 0
old_mask: .quad 0
zero_timeout: .long 0, 0
queue_info:
  .long 10, 0, -1
  .long 0, 0, 0
  .fill 26, 4, 0
info_buffer: .fill 128, 1, 0xa5

.section .rodata
success:
  .ascii "PIDFD_SIGNAL32_OK\n"
.set success_len, .-success

.section .note.GNU-stack,"",@progbits
