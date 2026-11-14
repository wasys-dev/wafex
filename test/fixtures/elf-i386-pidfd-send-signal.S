# SPDX-License-Identifier: MIT
# Exercise x32 pidfd_send_signal through a real SA_SIGINFO handler.

.section .text
.globl _start
.type _start,@function
_start:
  movl $20, %eax                 # getpid
  int $0x80
  movl %eax, self_pid

  movl $199, %eax                # getuid32
  int $0x80
  movl %eax, self_uid

  movl $434, %eax                # pidfd_open(self, 0)
  movl self_pid, %ebx
  xorl %ecx, %ecx
  int $0x80
  testl %eax, %eax
  js .Lfail_pidfd_open
  movl %eax, pidfd

  # Signal zero with no siginfo checks that the pidfd names a live process.
  movl $424, %eax                # pidfd_send_signal
  movl pidfd, %ebx
  xorl %ecx, %ecx
  xorl %edx, %edx                # NULL siginfo
  xorl %esi, %esi                # flags
  int $0x80
  testl %eax, %eax
  jne .Lfail_signal_zero

  # i386 rt_sigaction layout: handler, flags, restorer, 64-bit mask.
  movl $174, %eax                # rt_sigaction(SIGUSR1, &action, NULL, 8)
  movl $10, %ebx
  movl $signal_action, %ecx
  xorl %edx, %edx
  movl $8, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_sigaction

  # Compat siginfo is 128 bytes. Its 116-byte union starts at byte 12;
  # SI_QUEUE carries pid, uid, and sival_int at offsets 12, 16, and 20.
  movl $10, queue_info
  movl $0, queue_info+4
  movl $-1, queue_info+8         # SI_QUEUE
  movl self_pid, %eax
  movl %eax, queue_info+12
  movl self_uid, %eax
  movl %eax, queue_info+16
  movl $0x6a31c5e7, queue_info+20

  movl $424, %eax                # pidfd_send_signal(self, SIGUSR1, info, 0)
  movl pidfd, %ebx
  movl $10, %ecx
  movl $queue_info, %edx
  xorl %esi, %esi
  int $0x80
  testl %eax, %eax
  jne .Lfail_send

  # The unblocked process-directed signal is delivered before execution
  # proceeds here. The handler checks the converted guest siginfo payload.
  cmpl $1, handler_calls
  jne .Lfail_handler
  cmpl $0, handler_error
  jne .Lfail_handler_info

  movl $6, %eax                  # close(pidfd)
  movl pidfd, %ebx
  int $0x80
  testl %eax, %eax
  jne .Lfail_close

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

.Lhandler:
  cmpl $10, 4(%esp)              # signo
  jne .Lhandler_bad
  movl 8(%esp), %eax             # siginfo_t*
  testl %eax, %eax
  jz .Lhandler_bad
  cmpl $10, 0(%eax)              # si_signo
  jne .Lhandler_bad
  cmpl $-1, 8(%eax)              # si_code == SI_QUEUE
  jne .Lhandler_bad
  movl self_pid, %edx
  cmpl %edx, 12(%eax)            # si_pid
  jne .Lhandler_bad
  movl self_uid, %edx
  cmpl %edx, 16(%eax)            # si_uid
  jne .Lhandler_bad
  cmpl $0x6a31c5e7, 20(%eax)     # si_value.sival_int
  jne .Lhandler_bad
  incl handler_calls
  ret
.Lhandler_bad:
  movl $1, handler_error
  incl handler_calls
  ret

.Lsigreturn:
  movl $173, %eax                # rt_sigreturn
  int $0x80

.Lfail_pidfd_open:  movl $11, %ebx; jmp .Lexit_failure
.Lfail_signal_zero: movl $12, %ebx; jmp .Lexit_failure
.Lfail_sigaction:   movl $13, %ebx; jmp .Lexit_failure
.Lfail_send:        movl $14, %ebx; jmp .Lexit_failure
.Lfail_handler:     movl $15, %ebx; jmp .Lexit_failure
.Lfail_handler_info:movl $16, %ebx; jmp .Lexit_failure
.Lfail_close:       movl $17, %ebx; jmp .Lexit_failure
.Lfail_write:       movl $18, %ebx
.Lexit_failure:
  movl $1, %eax
  int $0x80

.section .data
.align 8
self_pid: .long 0
self_uid: .long 0
pidfd: .long -1
handler_calls: .long 0
handler_error: .long 0
signal_action:
  .long .Lhandler
  .long 0x04000004              # SA_RESTORER | SA_SIGINFO
  .long .Lsigreturn
  .quad 0
queue_info:
  .long 10, 0, -1
  .long 0, 0, 0
  .fill 26, 4, 0

.section .rodata
success:
  .ascii "PIDFD_SEND_SIGNAL32_OK\n"
.set success_len, .-success

.section .note.GNU-stack,"",@progbits
